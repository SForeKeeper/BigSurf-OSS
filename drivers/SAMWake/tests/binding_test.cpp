#include "../BindingEpoch.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>
using BigSurfSAMWake::BindingEpoch;
// Portable admission/lifetime fixture, not an execution of IOKit notifications.
struct Provider { bool alive {true}; unsigned retained {0}; };
struct Fixture {
    BindingEpoch epoch;
    Provider *pending {nullptr}, *bound {nullptr};
    uint64_t token {0};
    void appear(Provider &provider) {
        if (pending && !pending->alive) { --pending->retained; pending = nullptr; }
        if (epoch.stopping || !provider.alive || bound || pending) return;
        pending = &provider; ++provider.retained; token = epoch.offer();
    }
    void lose(Provider &provider) {
        provider.alive = false;
        if (pending == &provider) epoch.invalidate();
        if (bound == &provider) { --provider.retained; bound = nullptr; }
    }
    void worker() {
        Provider *next = pending; pending = nullptr;
        if (!next) return;
        if (next->alive && epoch.accepts(token)) bound = next;
        else --next->retained;
    }
    void stop() {
        epoch.stop();
        if (pending) { --pending->retained; pending = nullptr; }
        if (bound) { --bound->retained; bound = nullptr; }
    }
};
int main() {
    // An already-present provider and a provider appearing after start both
    // reach the same admission worker; no start-time lookup owns the outcome.
    for (bool providerFirst : {false, true}) {
        Fixture consumer; Provider provider;
        if (providerFirst) consumer.appear(provider);
        consumer.worker();
        if (!providerFirst) consumer.appear(provider);
        consumer.worker();
        assert(consumer.bound == &provider && provider.retained == 1);
        consumer.stop(); assert(provider.retained == 0);
    }
    Fixture lost; Provider original, replacement;
    lost.appear(original); lost.lose(original); lost.worker();
    assert(!lost.bound && original.retained == 0);
    lost.appear(replacement); lost.worker();
    assert(lost.bound == &replacement);
    lost.lose(replacement); assert(replacement.retained == 0);
    Provider reappeared; lost.appear(reappeared); lost.worker();
    assert(lost.bound == &reappeared); lost.stop(); assert(reappeared.retained == 0);
    Fixture raced; Provider gone, arriving;
    raced.appear(gone); raced.lose(gone); raced.appear(arriving); raced.worker();
    assert(gone.retained == 0 && raced.bound == &arriving);
    raced.stop(); assert(arriving.retained == 0);
    Fixture stopped; Provider pending;
    stopped.appear(pending); uint64_t stale = stopped.token;
    stopped.stop(); stopped.worker(); stopped.appear(pending);
    assert(pending.retained == 0 && !stopped.epoch.accepts(stale));
    BindingEpoch configuring; uint64_t beforeLoss = configuring.offer();
    configuring.invalidate(); assert(!configuring.accepts(beforeLoss));
    uint64_t fresh = configuring.offer(); assert(configuring.accepts(fresh));
    configuring.stop(); assert(!configuring.accepts(fresh));
    std::puts("PASS: binding admission epochs/lifetimes for both arrival orders, loss-before-worker, replacement, stop-pending");
}
