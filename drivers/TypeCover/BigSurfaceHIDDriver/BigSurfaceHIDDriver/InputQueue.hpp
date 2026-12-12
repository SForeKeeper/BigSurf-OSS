#ifndef TYPECOVER_INPUT_QUEUE_HPP
#define TYPECOVER_INPUT_QUEUE_HPP

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace TypeCover {
// SAM's receive work loop both completes requests and delivers HID events. A
// report delivered synchronously from there reaches IOHIDDevice::handleReport,
// which takes the device's work loop gate; IOHIDLibUserClient holds that same
// gate across a feature get/set request, which waits on the SAM receive work
// loop for its answer. Each waits for the other forever (run H, Flex
// reattach). Linux copies every event and runs the handler from a workqueue,
// apart from response completion (aggregator/controller.c ssam_handle_event,
// ssam_cplt_submit_event), and hid_input_report drops a report it cannot take
// the input lock for (hid-core.c down_trylock). The producer here only copies
// under a short lock; the consumer delivers from the HID driver's work loop.
template <size_t Entries, size_t MaxBytes>
class InputQueue {
public:
    struct Entry {
        uint32_t device {0};
        uint16_t length {0};
        uint64_t queued_ns {0}; // producer's hand-off time, 0 when unstamped
        uint8_t bytes[MaxBytes] {};
    };
    enum class Item { None, Report, Close };

    // Producer, under the queue lock. Never waits for the consumer; a report
    // that does not fit is counted and dropped.
    bool push(uint32_t device, const uint8_t* bytes, size_t length, uint64_t queued_ns = 0) {
        if (!bytes || !length || length > MaxBytes || count == Entries) {
            ++dropped;
            return false;
        }
        Entry& e = ring[(head + count) % Entries];
        e.device = device;
        e.length = static_cast<uint16_t>(length);
        e.queued_ns = queued_ns;
        memcpy(e.bytes, bytes, length);
        if (++count > high) high = count;
        return true;
    }
    // Input closed: reports not yet delivered are discarded, and the consumer
    // sees one Close before any report queued after it (a reopen).
    void close() {
        discarded += count;
        head = (head + count) % Entries;
        count = 0;
        close_pending = true;
    }
    // Consumer, under the queue lock: copies the next item out.
    Item pop(Entry& out) {
        if (close_pending) {
            close_pending = false;
            return Item::Close;
        }
        if (!count) return Item::None;
        const Entry& e = ring[head];
        out.device = e.device;
        out.length = e.length;
        out.queued_ns = e.queued_ns;
        memcpy(out.bytes, e.bytes, e.length);
        head = (head + 1) % Entries;
        --count;
        return Item::Report;
    }
    size_t pending() const { return count; }
    uint64_t droppedCount() const { return dropped; }
    uint64_t discardedCount() const { return discarded; }
    size_t highWater() const { return high; }

private:
    Entry ring[Entries];
    size_t head {0}, count {0}, high {0};
    bool close_pending {false};
    uint64_t dropped {0}, discarded {0};
};

// The consumer loop. Lock has lock()/unlock(); deliver(entry) and close() run
// with the queue lock released, so a producer never waits behind a delivery.
template <typename Queue, typename Lock, typename Deliver, typename Close>
void drainInput(Queue& queue, Lock& lock, typename Queue::Entry& scratch, Deliver deliver, Close close) {
    for (;;) {
        lock.lock();
        typename Queue::Item item = queue.pop(scratch);
        lock.unlock();
        if (item == Queue::Item::None) return;
        if (item == Queue::Item::Close) close();
        else deliver(scratch);
    }
}
}
#endif
