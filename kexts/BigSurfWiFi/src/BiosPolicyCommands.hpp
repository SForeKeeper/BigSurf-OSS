// SPDX-License-Identifier: BSD-3-Clause
// The controller gate owns the BIOS command history for one firmware start.
#pragma once
#include "Protocol.hpp"
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#include <string.h>
#endif

namespace bigsurf {
struct BiosPolicyCommands {
    char text[256]; // Generation and at most six wire-ID/length/result triples.
    explicit BiosPolicyCommands(uint64_t generation) {
        snprintf(text, sizeof(text), "generation=%llu", generation);
    }
    void append(unsigned wireId, size_t length, Error result) {
        const size_t used = strlen(text);
        snprintf(text + used, sizeof(text) - used, " %04x/%zu/%u", wireId, length, unsigned(result));
    }
};

// Firmware load may retry internally. Only a successful load supplies the
// command generation for PHY initialization, NVM and BIOS policy replay.
template<class Transport, class Controller>
bool startRuntimeFirmware(Transport &transport, Controller &controller) {
    controller.setProperty("BiosPolicyCommands", "starting-firmware");
    if (!transport.startFirmware()) {
        controller.setProperty("BiosPolicyCommands", "firmware-start-failed");
        return false;
    }
    controller.setProperty("BiosPolicyCommands", BiosPolicyCommands(transport.generation()).text);
    return true;
}
}
