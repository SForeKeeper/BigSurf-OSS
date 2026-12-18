#include <cassert>
#include <utility>
#include <vector>
#include "../plugin/nvmtl_submit_order.h"

// Double of nvmtlSubmitAhead: refuses a buffer not yet committed (#123 early submit: its early parts may already be
// submitted, `next` > 0), else submits its parts in order until the in-flight cap or a part that waits on an event
// nobody has promised yet, and reports whether the buffer is now fully submitted.
struct Buffer { std::vector<bool> waits; unsigned next = 0; bool committed = true; };
struct Queue {
    std::vector<Buffer> buffers;
    unsigned inflight = 0, cap = 16;
    std::vector<std::pair<unsigned, unsigned>> log;  // (buffer, part) in submission order
};
static int submit_ahead(void *ctx, unsigned index) {
    Queue *q = static_cast<Queue *>(ctx);
    Buffer &b = q->buffers[index];
    if (!b.committed) return 0;
    while (b.next < b.waits.size()) {
        if (q->inflight >= q->cap || b.waits[b.next]) return 0;
        q->log.emplace_back(index, b.next++);
        ++q->inflight;
    }
    return 1;
}
// Submission order equals commit order: no part of a later buffer before a part of an earlier one, parts in order.
static void assert_in_order(const Queue &q) {
    for (size_t i = 1; i < q.log.size(); ++i) assert(q.log[i - 1] < q.log[i]);
}
static unsigned walk(Queue &q, const std::vector<nvmtl_submit_order_entry> &e) {
    unsigned n = nvmtl_submit_order_walk(e.data(), (unsigned)e.size(), submit_ahead, &q);
    assert_in_order(q);
    return n;
}

int main() {
    {   // Empty queue: the new buffer is submitted on the committing thread.
        Queue q; q.buffers = {Buffer{{false, false}}};
        assert(walk(q, {{0, 0}}) == 1);
        assert(q.log.size() == 2 && q.log[0].first == 0);
    }
    {   // The worker's buffer is fully submitted ahead (it only waits for completion): the new one goes.
        Queue q; q.buffers = {Buffer{{false}, 1}, Buffer{{false}}};
        assert(walk(q, {{1, 1}, {0, 0}}) == 2);
        assert(q.log.size() == 1 && q.log[0].first == 1);
    }
    {   // The worker's buffer still has a part it submits itself: nothing is submitted here, not even the rest of it.
        Queue q; q.buffers = {Buffer{{false, false}, 1}, Buffer{{false}}};
        assert(walk(q, {{1, 0}, {0, 0}}) == 0);
        assert(q.log.empty() && q.buffers[0].next == 1);
    }
    {   // An earlier buffer waits on an unpromised event: its parts before the wait go, the walk stops there.
        Queue q; q.buffers = {Buffer{{false}}, Buffer{{false, true}}, Buffer{{false}}};
        assert(walk(q, {{0, 0}, {0, 0}, {0, 0}}) == 1);
        assert(q.log.size() == 2 && q.log[1] == std::make_pair(1u, 0u) && q.buffers[2].next == 0);
    }
    {   // In-flight cap reached: nothing is submitted.
        Queue q; q.cap = 2; q.inflight = 2; q.buffers = {Buffer{{false}}, Buffer{{false}}};
        assert(walk(q, {{0, 0}, {0, 0}}) == 0);
        assert(q.log.empty());
    }
    {   // The cap is reached inside an earlier buffer: the new buffer is not submitted past it.
        Queue q; q.cap = 2; q.buffers = {Buffer{{false, false, false}}, Buffer{{false}}};
        assert(walk(q, {{0, 0}, {0, 0}}) == 0);
        assert(q.log.size() == 2 && q.buffers[1].next == 0);
    }
    {   // Behind a complete advancing head, earlier committed buffers are submitted before the new one.
        Queue q; q.buffers = {Buffer{{false}, 1}, Buffer{{false, false}}, Buffer{{false}}};
        assert(walk(q, {{1, 1}, {0, 0}, {0, 0}}) == 3);
        assert(q.log.size() == 3 && q.log[2].first == 2);
    }
    {   // #123 early submit: an enqueued buffer with a part submitted before its commit is never complete, so no later
        // buffer of its queue goes ahead of its remaining parts; after its commit the order is kept.
        Queue q; q.buffers = {Buffer{{false, false, false}, 1, false}, Buffer{{false}}};
        q.log.emplace_back(0, 0); q.inflight = 1;   // its early part
        assert(walk(q, {{0, 0}, {0, 0}}) == 0);
        assert(q.log.size() == 1 && q.buffers[0].next == 1 && q.buffers[1].next == 0);
        q.buffers[0].committed = true;
        assert(walk(q, {{0, 0}, {0, 0}}) == 2);
        assert(q.log.size() == 4 && q.log[1] == std::make_pair(0u, 1u) && q.log[3] == std::make_pair(1u, 0u));
    }
    return 0;
}
