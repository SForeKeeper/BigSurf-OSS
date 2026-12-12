// SPDX-License-Identifier: GPL-2.0-or-later
// Production PCI Command proof used by Bluetooth teardown, with config-space
// disappearance and a stuck bus-master bit injected at the hardware boundary.
#include "../TopResetSafety.hpp"
#include <cstdio>
#include <cstdlib>
using bigsurfbt::BusMasterDisableProof;
static unsigned checks;
static void check(bool ok,const char *why){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}
struct IO {
    uint16_t value=2;unsigned disables=0,reads=0;
    void disable(){++disables;}
    uint16_t command(){++reads;return value;}
};
int main(){
    BusMasterDisableProof inaccessible;IO gone;gone.value=UINT16_MAX;
    check(!inaccessible.verify(gone,true,true) && inaccessible.terminal(),"inaccessible readback makes prepare terminal");
    gone.value=2;
    check(!inaccessible.verify(gone,true,true) && gone.disables==1 && gone.reads==1,
          "a second prepare cannot infer safety or retry after failed verification");
    BusMasterDisableProof stuck;IO master;master.value=6;
    check(!stuck.verify(master,true,true) && stuck.terminal(),"setBusMasterEnable success with bit 2 still set is terminal");
    BusMasterDisableProof clear;IO disabled;
    check(clear.verify(disabled,true,true) && !clear.terminal() && disabled.disables==1 && disabled.reads==1,
          "accessible PCI Command bit 2 clear is the only successful proof");
    check(clear.verify(disabled,false,true) && disabled.disables==1 && disabled.reads==2,
          "product completion rechecks actual PCI Command without issuing another disable");
    std::printf("PASS TopResetSafetyTests checks=%u\n",checks);
}
