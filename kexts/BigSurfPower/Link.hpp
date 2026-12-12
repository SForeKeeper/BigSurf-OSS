// Boot-resident block BigSurfPower shares with its peer kexts (#39, #1041). BigSurfPower owns it and never unloads,
// so its address stays valid for the boot. A peer obtains the address once through the kernel-only OID
// kern.bigsurf_power.link (bsp-link=1) and keeps a null pointer, doing nothing, when the OID is absent.
// Pure: the same header compiles into peer kexts and host tests.
#pragma once
#include <stdint.h>

namespace bsp {
constexpr uint32_t LinkVersion = 1;

struct Link {
    uint32_t version, size;                     // LinkVersion, sizeof(Link): a peer refuses any other block
    void (*mark)(uint32_t kind, uint64_t now);  // frame/input activity (boost::Kind, mach_absolute_time);
                                                // atomic; set once the engine runs with bsp-boost=1, else null.
                                                // Any thread, never blocks; a peer loads it per call
    uint8_t interactiveCpus;                    // atomic; written by BigSurfSched: where enforce sends Interactive
                                                // wake-ups (bit n = CPU n); 0 = unknown = all
    uint8_t hfiUnusable;                        // atomic; written by BigSurfPower; 0 until then
    uint8_t hfiPerf[8], hfiEff[8];              // per-CPU HFI performance and efficiency capabilities
    uint8_t standby {};                         // atomic; written by BigSurfPower: 1 while runtime dark standby holds,
                                                // 0 otherwise. Sits in trailing padding after hfiEff[8] so LinkVersion
                                                // and 40-byte LP64 sizeof(Link) stay compatible across peer kext builds
};
static_assert(sizeof(void *) != 8 || sizeof(Link) == 40, "64-bit bsp::Link ABI size must remain 40 bytes");

// A block a peer may use: the version and size it was built against.
inline bool linkUsable(const Link *l) { return l && l->version == LinkVersion && l->size == sizeof(Link); }

// Hooks sample the current thermal hint once per decision. Zero covers a missing peer
// and the interval before the package has produced its first timestamp.
inline uint8_t linkHfiUnusable(const Link *l) {
    return l ? __atomic_load_n(&l->hfiUnusable, __ATOMIC_ACQUIRE) : 0;
}

// Whether BigSurfPower currently holds runtime dark standby (#1041). Safe from scheduler hooks with interrupts off.
inline bool linkStandby(const Link *l) { return l && __atomic_load_n(&l->standby, __ATOMIC_ACQUIRE) != 0; }

// Peer frame-activity signal: one call per frame event, nothing with a null link or a null mark.
inline bool linkMark(Link *l, uint32_t kind, uint64_t now) {
    if (!l) return false;
    void (*fn)(uint32_t, uint64_t) = __atomic_load_n(&l->mark, __ATOMIC_ACQUIRE);
    if (!fn) return false;
    fn(kind, now);
    return true;
}
}  // namespace bsp
