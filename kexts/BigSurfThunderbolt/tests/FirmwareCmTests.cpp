// Exercise the production platform _OSC request and reply against the DSDT's
// U4FN/DOCM and TcssSsdt's STCM branches. The TCSS mode and connect mailboxes can time out
// while _OSC still returns success when the OS declined native USB4.
#include "../FirmwareCm.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace bstb::fwcm;

struct SurfaceAcpi {
    uint32_t oscp = 0;
    uint8_t u4cm = 0xa1;
    bool u4se = true, oscpReadable = true, pr3Allowed = true;
    bool modeAck = true, connectAck = true, cmosDecoded = true, amlTransportError = false;
    unsigned modeCommands = 0, connectCommands = 0, firmwareWrites = 0, restores = 0;
    uint8_t f4 = 0xff, f4DuringApply = 0;
    unsigned calls = 0, stcmCalls = 0;
    uint32_t requested[2] {}, statusIn[2] {};
    uint32_t oscm = 0xff, scme = 0, stcmArg = 0xff;

    bool readSupport(uint32_t &support) {
        support = oscp;
        return oscpReadable;
    }

    bool saveRecord(uint8_t &previous) {
        previous = f4;
        return cmosDecoded;
    }
    uint8_t restoreRecord(uint8_t previous) {
        ++restores;
        return f4 = previous;
    }
    void sample(bool before) {
        if (before) assert(!firmwareWrites && !stcmCalls);
        else f4DuringApply = f4;
    }

    void stcm(uint32_t mode) {
        ++stcmCalls;
        stcmArg = mode;
        if (!(u4cm & 0x80)) return;
        scme = u4cm & 7;
        if (scme != mode) {
            ++modeCommands;
            if (!modeAck) return;
            if (mode == 0) {
                ++connectCommands;
                if (!connectAck) return;
            }
        }
        scme = oscm = mode;
    }

    void evaluate(const uint8_t (&uuid)[16], unsigned rev, unsigned count,
                  Capabilities caps, Reply &reply) {
        // Byte comparisons are independent of the driver's UUID and DWORD encoding.
        const uint8_t platform[] = {0x6e,0xb0,0x11,0x08,0x27,0x4a,0xf9,0x44,
                                    0x8d,0x60,0x3c,0xbb,0xc2,0x2e,0x7b,0x48};
        assert(calls < 2 && count == 2);
        uint8_t buf[8];
        std::memcpy(buf, &caps, sizeof(buf));
        auto word = [&](unsigned i) {
            return uint32_t(buf[i]) | uint32_t(buf[i+1]) << 8 |
                   uint32_t(buf[i+2]) << 16 | uint32_t(buf[i+3]) << 24;
        };
        requested[calls] = word(4);
        statusIn[calls++] = word(0);
        if (std::memcmp(uuid, platform, 16)) {
            buf[0] = 6;
        } else if (rev != 1) {
            buf[0] = 10;
        } else {
            oscp = word(4);
            if (!pr3Allowed && (buf[4] & 4)) {
                buf[4] &= 0xfb;
                buf[0] |= 0x10;
            }
            const uint32_t native = (word(4) >> 18) & 1;
            if (!u4se && !native) {
                oscm = 0;
                stcm(1);
            } else if (u4se && (u4cm & 0x70) && !(buf[0] & 1)) {
                // DOCM calls WVCM before selecting TDM0 or inspecting the mailbox reply.
                ++firmwareWrites;
                f4 = native ? 0 : 1;
                oscm = 0;
                stcm(native);  // Surface CMSK=1 selects TDM0
            }
        }
        reply.ran = true;
        if (!(caps.status & 1) && amlTransportError) reply.ioReturn = -1;
        else reply.decode(buf, sizeof(buf));
    }
};

int main() {
    SurfaceAcpi boot;
    auto result = negotiate(boot.u4se, boot);
    assert(boot.calls == 2 && boot.statusIn[0] == 1 && boot.statusIn[1] == 0);
    assert(boot.requested[0] == 0 && boot.requested[1] == 0);
    assert(result.query.decoded && result.query.words.status == 1 && result.query.words.support == 0);
    assert(result.apply.decoded && result.apply.words.status == 0 && result.apply.words.support == 0);
    assert(boot.stcmCalls == 1 && boot.stcmArg == 0 && boot.oscm == 0 && boot.scme == 0);

    assert(boot.modeCommands == 1 && boot.connectCommands == 1);
    assert(boot.firmwareWrites == 1 && boot.f4DuringApply == 1 && boot.restores == 1 && boot.f4 == 0xff);
    assert(result.cmosSaved && result.restoreAttempted && result.previous == 0xff && result.readback == 0xff);

    // Other platform features survive. The AML may mask PR3 if RTD3 is disabled.
    SurfaceAcpi masked;
    masked.f4 = 0xa5;
    masked.oscp = 0x60024;
    masked.pr3Allowed = false;
    result = negotiate(masked.u4se, masked);
    assert(masked.requested[0] == 0x20024 && masked.requested[1] == 0x20020);
    assert(result.query.words.status == 0x11 && result.query.words.support == 0x20020);
    assert(result.apply.words.status == 0 && result.apply.words.support == 0x20020);

    assert(masked.f4DuringApply == 1 && masked.f4 == 0xa5 && result.readback == 0xa5);

    SurfaceAcpi disabled;
    disabled.u4se = false;
    result = negotiate(disabled.u4se, disabled);
    assert(disabled.calls == 0 && disabled.stcmCalls == 0 && !result.apply.ran);

    SurfaceAcpi missingBus;
    missingBus.oscpReadable = false;
    result = negotiate(missingBus.u4se, missingBus);
    assert(missingBus.calls == 0 && !result.query.ran);

    SurfaceAcpi timeout;
    timeout.modeAck = false;
    result = negotiate(timeout.u4se, timeout);
    assert(result.apply.decoded && result.apply.words.status == 0);
    assert(timeout.calls == 2 && timeout.stcmCalls == 1 && timeout.stcmArg == 0 && timeout.scme == 1);

    assert(timeout.modeCommands == 1 && !timeout.connectCommands && timeout.restores == 1 && timeout.f4 == 0xff);

    SurfaceAcpi connectTimeout;
    connectTimeout.connectAck = false;
    result = negotiate(true, connectTimeout);
    assert(connectTimeout.modeCommands == 1 && connectTimeout.connectCommands == 1 && connectTimeout.scme == 1);
    assert(result.apply.decoded && result.apply.words.status == 0 && connectTimeout.oscm == 0);
    assert(connectTimeout.f4DuringApply == 1 && connectTimeout.f4 == 0xff && connectTimeout.restores == 1);

    SurfaceAcpi floatingBank;
    floatingBank.cmosDecoded = false;
    result = negotiate(true, floatingBank);
    assert(floatingBank.calls == 1 && !result.apply.ran && !result.cmosSaved);
    assert(!floatingBank.firmwareWrites && !floatingBank.restores);

    SurfaceAcpi failedEvaluation;
    failedEvaluation.amlTransportError = true;
    result = negotiate(true, failedEvaluation);
    assert(result.apply.ran && result.apply.ioReturn && !result.apply.decoded);
    assert(failedEvaluation.f4DuringApply == 1 && failedEvaluation.restores == 1 && failedEvaluation.f4 == 0xff);

    // STCM returns the boot mode immediately when it matches, after DOCM has written CMOS.
    SurfaceAcpi alreadyFirmware;
    alreadyFirmware.u4cm = 0xa0;
    result = negotiate(true, alreadyFirmware);
    assert(alreadyFirmware.stcmCalls == 1 && !alreadyFirmware.modeCommands && !alreadyFirmware.connectCommands);
    assert(alreadyFirmware.f4DuringApply == 1 && result.restoreAttempted && alreadyFirmware.f4 == 0xff);

    std::puts("9 firmware CM cases passed");
}
