#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/EventUpdate.hpp"
#include <cassert>
#include <condition_variable>
#include <mutex>
#include <thread>
struct Gate {
    std::mutex mutex;std::condition_variable changed;
    unsigned sleeps=0;bool waiting=false;
    void commandSleep(void *,int) {
        ++sleeps;waiting=true;changed.notify_all();
        std::unique_lock<std::mutex> held(mutex,std::adopt_lock);
        changed.wait(held);held.release();
    }
    void commandWakeup(void *){changed.notify_all();}
};
int main(){
    Gate gate;bool busy=false;unsigned callers=0;int drain=0;
    bool first=true,second=false;
    std::unique_lock<std::mutex> held(gate.mutex);
    auto lease=new BigSurfSAM::EventUpdate<Gate>(&gate,busy,callers,&drain,0);
    assert(busy&&callers==1);
    std::thread other([&]{
        std::lock_guard<std::mutex> lock(gate.mutex);
        BigSurfSAM::EventUpdate<Gate> update(&gate,busy,callers,&drain,0);
        assert(!first);second=true;
    });
    gate.changed.wait(held,[&]{return gate.waiting;});
    assert(callers==2&&!second);
    // Spurious wake cannot admit a second updater while the first firmware
    // transaction is asleep. This executes the same lease as the kernel.
    gate.commandWakeup(&busy);
    first=false;delete lease;
    held.unlock();other.join();held.lock();
    assert(!busy&&!callers&&second&&gate.sleeps);
    held.unlock();
    // Shutdown cancels the owning request, then sleeps on the same drain token.
    // Every already-admitted claimant must acquire, observe stopping, and leave.
    for(unsigned run=0;run<20;run++) {
        bool stopping=false;unsigned exited=0;
        held.lock();gate.waiting=false;
        lease=new BigSurfSAM::EventUpdate<Gate>(&gate,busy,callers,&drain,0);
        auto claimant=[&]{
            std::lock_guard<std::mutex> lock(gate.mutex);
            BigSurfSAM::EventUpdate<Gate> update(&gate,busy,callers,&drain,0);
            assert(stopping);++exited;
        };
        std::thread a(claimant),b(claimant);
        gate.changed.wait(held,[&]{return callers==3;});
        stopping=true;delete lease;
        gate.changed.wait(held,[&]{return callers==0;});
        assert(exited==2&&!busy);
        held.unlock();a.join();b.join();
    }
}
