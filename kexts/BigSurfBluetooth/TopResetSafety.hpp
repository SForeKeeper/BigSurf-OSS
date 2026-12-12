// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

// The Bluetooth transport may release firmware-visible mappings only after an
// accessible PCI Command read proves bus-master bit 2 clear. A failed proof is
// terminal for the controller load; later calls cannot infer safety from a
// remembered setBusMasterEnable request.
namespace bigsurfbt {
class BusMasterDisableProof {
    bool terminal_=false;
public:
    template<class IO> bool verify(IO &io,bool issueDisable,bool accessible) {
        if(terminal_)return false;
        if(!accessible){terminal_=true;return false;}
        if(issueDisable)io.disable();
        const uint16_t command=io.command();
        const bool disabled=command!=UINT16_MAX && !(command&4);
        if(!disabled)terminal_=true;
        return disabled;
    }
    bool terminal() const {return terminal_;}
};
}
