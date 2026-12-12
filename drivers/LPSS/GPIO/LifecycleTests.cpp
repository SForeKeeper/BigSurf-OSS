// SPDX-License-Identifier: BSD-3-Clause
// Host scheduling model, not execution of IOKit lifecycle methods.
#include <cassert>
#include <condition_variable>
#include <future>
#include <mutex>
#include <cstdio>
#include <thread>
struct Controller {
    // Lock lives with the retained object; stop only revokes mapping access.
    std::recursive_mutex lock;
    bool awake=true, mapped=true;
    unsigned accesses=0;
    bool enabled[2]={true,true};
    bool access() {
        std::lock_guard<std::recursive_mutex> guard(lock);
        if(!awake) return false;
        assert(mapped);accesses++;return true;
    }
    void stop() {
        std::lock_guard<std::recursive_mutex> guard(lock);
        awake=false;mapped=false;
    }
    void unregisterPin(unsigned pin) {
        std::lock_guard<std::recursive_mutex> guard(lock);
        enabled[pin]=false;
    }
};
int main() {
    Controller c;
    std::promise<void> paused,resume;
    auto ready=paused.get_future();auto proceed=resume.get_future();
    bool accepted=true;
    std::thread caller([&]{paused.set_value();proceed.wait();accepted=c.access();});
    ready.wait();c.stop();resume.set_value();caller.join();
    assert(!accepted&&c.accesses==0&&!c.access());
    Controller dispatch;
    unsigned calls=0;const unsigned pending=3;
    {
        std::lock_guard<std::recursive_mutex> guard(dispatch.lock);
        for(unsigned pin=0;pin<2;pin++) if((pending&(1u<<pin))&&dispatch.enabled[pin]) {
            calls++;
            if(pin==0) dispatch.unregisterPin(1); // Reentrant earlier callback masks later pending pin.
        }
    }
    assert(calls==1);
    // Unregister waits for an active callback that owns the recursive lock.
    std::promise<void> entered,leave;auto active=entered.get_future();auto finish=leave.get_future();
    std::thread callback([&]{std::lock_guard<std::recursive_mutex> guard(dispatch.lock);entered.set_value();finish.wait();});
    active.wait();
    std::promise<void> attempting;auto attempted=attempting.get_future();
    std::thread unregister([&]{attempting.set_value();dispatch.unregisterPin(0);});
    attempted.wait();leave.set_value();callback.join();unregister.join();
    assert(!dispatch.enabled[0]);
    puts("PASS lifecycle MODEL: delayed caller after stop, recursive pending-pin disable, callback/unregister serialization");
}
