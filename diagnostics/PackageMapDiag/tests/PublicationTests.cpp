// SPDX-License-Identifier: GPL-2.0-or-later
#include "../Publication.hpp"
#include <assert.h>
#include <atomic>
#include <stdio.h>
#include <thread>

int main() {
    pmd::Publication publication {};
    unsigned front, back;
    assert(publication.beginWrite(front, back) && front == 0 && back == 1);
    unsigned otherFront, otherBack;
    assert(!publication.beginWrite(otherFront, otherBack));
    assert(publication.freeze() == 0);
    publication.commit(back);
    assert(publication.freeze() == 0); // An interrupted writer cannot replace the frozen buffer.
    assert(!publication.beginWrite(front, back));
    assert(publication.enterPanic());
    assert(!publication.enterPanic());

    pmd::Publication committed {};
    assert(committed.beginWrite(front, back));
    committed.commit(back);
    assert(committed.freeze() == 1);

    // Freeze while a real writer is active. The captured immutable buffer must
    // remain complete and unchanged, without waiting for the writer to finish.
    for (unsigned trial = 0; trial < 100; ++trial) {
        pmd::Publication concurrent {};
        struct Payload { uint64_t value[32]; } buffers[2] {};
        std::atomic<unsigned> passes {0};
        std::thread writer([&] {
            unsigned current, next;
            uint64_t sequence = 0;
            while (concurrent.beginWrite(current, next)) {
                ++sequence;
                for (auto &value : buffers[next].value)
                    value = sequence;
                concurrent.commit(next);
                passes.fetch_add(1, std::memory_order_relaxed);
            }
        });
        while (passes.load(std::memory_order_relaxed) < 20)
            std::this_thread::yield();
        const unsigned captured = concurrent.freeze();
        const uint64_t first = buffers[captured].value[0];
        for (auto value : buffers[captured].value)
            assert(value == first);
        writer.join();
        for (auto value : buffers[captured].value)
            assert(value == first);
    }
    puts("PublicationTests: PASS");
}
