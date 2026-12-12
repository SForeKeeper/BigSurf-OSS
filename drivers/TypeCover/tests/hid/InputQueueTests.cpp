// Production TypeCover::InputQueue and drainInput (the SAM -> HID hand-off of
// SurfaceHIDDriver::eventReceived) against the run H deadlock: a HID client
// holds the device gate while its feature request waits for the SAM receive
// thread, and that thread receives input reports meanwhile.
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/InputQueue.hpp"
#include "../../VoodooSerial/VoodooSerial/VoodooUART/UARTTransport.hpp"
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/DeviceWorkLoop.hpp"
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

typedef TypeCover::InputQueue<8, 256> Queue;

struct Lock {
    std::mutex m;
    void lock() { m.lock(); }
    void unlock() { m.unlock(); }
};

static void deadlockCase() {
    Queue queue;
    Lock queueLock;
    Queue::Entry scratch;
    std::mutex deviceGate;         // IOHIDDevice's work loop gate
    std::mutex samMutex;           // SAM receive work loop
    std::condition_variable samCv; // response completion
    bool answered = false;
    std::vector<unsigned> delivered;
    std::condition_variable signal;
    bool pending = false, stop = false;

    // HID driver work loop: drains on signal; each delivery takes the device gate.
    std::thread consumer([&] {
        std::unique_lock<std::mutex> s(samMutex);
        for (;;) {
            signal.wait(s, [&] { return pending || stop; });
            if (stop && !pending) return;
            pending = false;
            s.unlock();
            TypeCover::drainInput(queue, queueLock, scratch,
                [&](Queue::Entry& e) {
                    std::lock_guard<std::mutex> gate(deviceGate);
                    delivered.push_back(e.bytes[1]);
                },
                [] {});
            s.lock();
        }
    });
    // HID client: holds the device gate across its request until SAM answers.
    std::unique_lock<std::mutex> clientGate(deviceGate);
    std::thread receiver([&] {
        // SAM receive thread: input reports arrive before the response.
        uint8_t report[3] = {1, 0, 0};
        for (unsigned i = 0; i < 5; ++i) {
            report[1] = uint8_t(i);
            queueLock.lock();
            assert(queue.push(0, report, sizeof(report)));
            queueLock.unlock();
            std::lock_guard<std::mutex> s(samMutex);
            pending = true;
            signal.notify_one();
        }
        std::lock_guard<std::mutex> s(samMutex);
        answered = true;
        samCv.notify_all();
    });
    {
        std::unique_lock<std::mutex> s(samMutex);
        bool ok = samCv.wait_for(s, std::chrono::seconds(5), [&] { return answered; });
        if (!ok) {
            fprintf(stderr, "FAIL: SAM receive thread blocked behind the held device gate\n");
            fflush(stderr);
            _Exit(1);
        }
    }
    clientGate.unlock(); // request done: the client releases the gate
    receiver.join();
    {
        std::lock_guard<std::mutex> s(samMutex);
        stop = true;
        signal.notify_one();
    }
    consumer.join();
    TypeCover::drainInput(queue, queueLock, scratch,
        [&](Queue::Entry& e) { delivered.push_back(e.bytes[1]); }, [] {});
    assert(delivered.size() == 5);
    for (unsigned i = 0; i < 5; ++i) assert(delivered[i] == i);
}

static void orderAndOverflow() {
    Queue queue;
    Lock lock;
    Queue::Entry scratch;
    uint8_t report[65] {};
    for (unsigned i = 0; i < 10; ++i) {
        report[1] = uint8_t(i);
        bool ok = queue.push(i & 3, report, sizeof(report));
        assert(ok == (i < 8));
    }
    assert(queue.droppedCount() == 2 && queue.highWater() == 8);
    std::vector<unsigned> got;
    TypeCover::drainInput(queue, lock, scratch, [&](Queue::Entry& e) {
        assert(e.length == 65 && e.device == (e.bytes[1] & 3u));
        got.push_back(e.bytes[1]);
    }, [] { assert(false); });
    assert(got.size() == 8);
    for (unsigned i = 0; i < 8; ++i) assert(got[i] == i);
    uint8_t big[257] {};
    assert(!queue.push(0, big, sizeof(big)) && !queue.push(0, report, 0) && queue.droppedCount() == 4);
    // The ring wraps and keeps order across 2000 reports.
    got.clear();
    for (unsigned i = 0; i < 2000; ++i) {
        report[1] = uint8_t(i);
        assert(queue.push(0, report, 2));
        if (i % 5 == 4)
            TypeCover::drainInput(queue, lock, scratch, [&](Queue::Entry& e) { got.push_back(e.bytes[1]); }, [] {});
    }
    assert(got.size() == 2000);
    for (unsigned i = 0; i < 2000; ++i) assert(got[i] == (i & 255));
}

static uint64_t nowNs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct Loop { std::timed_mutex gate; };

// Stamped reports delivered through device's gate (SurfaceHIDDevice::getWorkLoop,
// DeviceWorkLoop.hpp) while holder keeps `held` closed for 150 ms.
static void deliverWhileHeld(Loop& held, Loop* device, BigSurfUART::DelayStat& delay, BigSurfUART::DelayStat& call) {
    Queue queue;
    Lock lock;
    Queue::Entry scratch;
    std::vector<unsigned> delivered;
    std::atomic<bool> holding {false};
    std::thread holder([&] {
        std::lock_guard<std::timed_mutex> g(held.gate);
        holding = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    });
    while (!holding) std::this_thread::yield();
    uint8_t report[2] = {1, 0};
    for (unsigned i = 0; i < 4; ++i) {
        report[1] = uint8_t(i);
        assert(queue.push(0, report, 2, nowNs()));
    }
    TypeCover::drainInput(queue, lock, scratch, [&](Queue::Entry& e) {
        const uint64_t start = nowNs();
        std::lock_guard<std::timed_mutex> gate(device->gate); // IOHIDDevice::handleReport
        call.note(start, nowNs());
        delivered.push_back(e.bytes[1]);
        delay.note(e.queued_ns, nowNs());
    }, [] {});
    holder.join();
    assert(delivered.size() == 4);
    for (unsigned i = 0; i < 4; ++i) assert(delivered[i] == i);
}

// #863: a slow holder of the platform-wide loop (AppleUSBUserHCIUserClient,
// #790) no longer delays cover reports; a slow request on the device itself
// still does, and the readout counts it.
static void stalledGateReadout() {
    Loop platform, own;
    Loop* device = TypeCover::deviceWorkLoop(&own, &platform);
    BigSurfUART::DelayStat delay, call;
    deliverWhileHeld(platform, device, delay, call);
    assert(delay.late == 0 && call.late == 0 && delay.max_ns < BigSurfUART::DelayStat::lateNs);
    // #790: a platform command completes while the device's own gate is held.
    std::thread request([&] {
        std::lock_guard<std::timed_mutex> g(own.gate);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    assert(platform.gate.try_lock_for(std::chrono::milliseconds(50)));
    platform.gate.unlock();
    request.join();
    deliverWhileHeld(own, device, delay, call);
    assert(delay.late == 4 && call.late == 1 && delay.max_ns >= BigSurfUART::DelayStat::lateNs && delay.last_late_ns);
    // An unstamped entry is not counted; before attach the loop is inherited.
    assert(!delay.note(0, nowNs()) && delay.late == 4);
    assert(TypeCover::deviceWorkLoop<Loop>(nullptr, &platform) == &platform);
}

static void closeOrdering() {
    Queue queue;
    Lock lock;
    Queue::Entry scratch;
    uint8_t report[2] = {1, 0};
    for (unsigned i = 0; i < 3; ++i) { report[1] = uint8_t(i); queue.push(0, report, 2); }
    queue.close();              // detach: undelivered reports are discarded
    queue.close();              // a second close before the drain: one Close
    report[1] = 9;
    queue.push(0, report, 2);   // after a reopen
    assert(queue.discardedCount() == 3);
    std::vector<int> seen;
    TypeCover::drainInput(queue, lock, scratch, [&](Queue::Entry& e) { seen.push_back(e.bytes[1]); },
                          [&] { seen.push_back(-1); });
    assert(seen.size() == 2 && seen[0] == -1 && seen[1] == 9);
}

int main() {
    orderAndOverflow();
    closeOrdering();
    deadlockCase();
    stalledGateReadout();
    puts("InputQueueTests: 4 of 4 passed");
    return 0;
}
