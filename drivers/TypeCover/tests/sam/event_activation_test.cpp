#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/EventActivation.hpp"
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/InputSession.hpp"
#include <cassert>
#include <vector>
using BigSurfSAM::activateEvent;
struct Fixture {
    bool childrenReady=true,callback=false,registered[2]{},held[2]{};
    unsigned retains=0,releases=0,delivered=0,neutral=0;
    TypeCover::InputSession session;
    std::vector<int> order;
    Fixture(){session.open();}
    void event(unsigned endpoint) {
        assert(childrenReady);
        if(callback&&registered[endpoint]&&session.isOpen()) {held[endpoint]=true;++delivered;order.push_back(10+endpoint);}
    }
    void revoke() {
        assert(callback&&retains==1);
        session.close([&]{for(bool &down:held)if(down){down=false;++neutral;}order.push_back(20);});
        callback=false;order.push_back(21);
        for(bool &r:registered)r=false;
        order.push_back(22);--retains;++releases;order.push_back(23);
    }
    int start(int failure) {
        return activateEvent(0,[&]{assert(childrenReady&&session.isOpen());++retains;callback=true;order.push_back(1);},[&]{
            for(unsigned i=0;i<2;i++) {
                int result=activateEvent(0,[&]{registered[i]=true;order.push_back(2+i);},[&]{
                    // Firmware emits input before its enable response, even if
                    // the response is an error or cancellation afterwards.
                    event(i);return failure==int(i)?-1:0;
                },[&]{registered[i]=false;});
                if(result)return result;
            }
            return 0;
        },[&]{revoke();});
    }
};
int main(){
    Fixture success;assert(success.start(-1)==0);assert(success.delivered==2&&success.retains==1);
    success.revoke();assert(success.neutral==2&&success.releases==1);
    for(int failure=0;failure<2;failure++) {
        Fixture f;assert(f.start(failure)==-1);
        assert(f.delivered==unsigned(failure+1)&&f.neutral==f.delivered);
        assert(!f.callback&&!f.retains&&f.releases==1&&!f.session.isOpen());
        auto before=f.delivered;f.event(0);f.event(1);assert(f.delivered==before);
        // Input release happens while retained callback still exists, before
        // revocation, endpoint disable and final owner release.
        auto n=f.order.size();assert(f.order[n-4]==20&&f.order[n-3]==21&&f.order[n-2]==22&&f.order[n-1]==23);
    }
}
