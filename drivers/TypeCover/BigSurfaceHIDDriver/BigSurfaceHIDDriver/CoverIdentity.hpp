#ifndef TYPECOVER_COVER_IDENTITY_HPP
#define TYPECOVER_COVER_IDENTITY_HPP
#include <stddef.h>
#include <stdint.h>
namespace TypeCover {
// #628: which cover the kept HID subtree belongs to. Linux surface_hid_core.c
// takes vendor/product/version from the SAM HID attributes and parses the
// report descriptor on every KIP re-add; a reopen here compares the same data.
struct HIDIdentity {
    bool known {false};
    uint16_t vendor {0}, product {0}, version {0};
    uint32_t length {0}, hash {0};
};
static inline uint32_t descriptorHash(const uint8_t *bytes, size_t length) {
    uint32_t hash = 2166136261u; // FNV-1a
    for (size_t i = 0; i < length; ++i) { hash ^= bytes[i]; hash *= 16777619u; }
    return hash;
}
static inline HIDIdentity makeIdentity(uint16_t vendor, uint16_t product, uint16_t version,
                                       const uint8_t *bytes, size_t length) {
    HIDIdentity identity;
    if (!bytes || !length) return identity;
    identity.known = true;
    identity.vendor = vendor; identity.product = product; identity.version = version;
    identity.length = static_cast<uint32_t>(length);
    identity.hash = descriptorHash(bytes, length);
    return identity;
}
static inline bool sameIdentity(const HIDIdentity &a, const HIDIdentity &b) {
    return a.known && b.known && a.vendor == b.vendor && a.product == b.product &&
        a.version == b.version && a.length == b.length && a.hash == b.hash;
}
struct CoverIdentity { HIDIdentity keyboard, touchpad; };
// The keyboard names the cover. A touchpad counts only when both sides have
// one: the Flex's EC can answer its descriptor read empty (#635).
static inline bool sameCover(const CoverIdentity &a, const CoverIdentity &b) {
    if (!sameIdentity(a.keyboard, b.keyboard)) return false;
    return !a.touchpad.known || !b.touchpad.known || sameIdentity(a.touchpad, b.touchpad);
}

// Unknown: a read failed (cover gone again); keep the subtree. Same: #281's
// reopen. Reuse: a parked set of an earlier cover matches; swap it in.
// Rebuild: create devices from the new descriptors and park the current set.
// Refuse: every park slot holds another cover; keep the subtree.
enum class IdentityAction { Unknown, Same, Reuse, Rebuild, Refuse };
struct IdentityPlan { IdentityAction action; unsigned parked; };
static inline IdentityPlan planIdentity(const CoverIdentity &active, const CoverIdentity &read,
                                        const CoverIdentity *parked, unsigned count, unsigned capacity) {
    if (!read.keyboard.known || !active.keyboard.known) return {IdentityAction::Unknown, 0};
    if (sameCover(active, read)) return {IdentityAction::Same, 0};
    for (unsigned i = 0; i < count; ++i)
        if (sameCover(parked[i], read)) return {IdentityAction::Reuse, i};
    if (count >= capacity) return {IdentityAction::Refuse, 0};
    return {IdentityAction::Rebuild, 0};
}

// A started IOHIDDevice is never stopped or terminated here (#288: every
// termination of a cover's HID subtree has hit a freed IOHIDDevice). A device
// for the new cover is attached (which reads its descriptors), checked against
// the identity just read, then started; until it starts, a failure detaches it
// as SurfaceHIDDriver::start's rollback does. A cover detached during the
// rebuild fails a SAM read and leaves the current set untouched.
template<class Attach, class Identity, class Start, class Detach>
bool createDevice(const HIDIdentity &expected, Attach attach, Identity identity, Start start, Detach detach) {
    if (!attach() || !sameIdentity(identity(), expected) || !start()) { detach(); return false; }
    return true;
}

// Sets of devices for covers seen on this boot, other than the active one.
// A parked set stays attached and started but gets no input and no SAM I/O.
template<class Set, unsigned Capacity>
class ParkedCovers {
    Set sets[Capacity] {};
    CoverIdentity ids[Capacity] {};
    unsigned used {0};
public:
    static const unsigned kCapacity = Capacity;
    unsigned count() const { return used; }
    const CoverIdentity *identities() const { return ids; }
    // Reuse: the active set takes slot i, the parked one becomes active.
    void exchange(unsigned i, Set &active, CoverIdentity &activeId) {
        Set set = sets[i]; sets[i] = active; active = set;
        CoverIdentity id = ids[i]; ids[i] = activeId; activeId = id;
    }
    // Rebuild: park the active set, install the fresh one.
    bool park(Set &active, CoverIdentity &activeId, const Set &fresh, const CoverIdentity &freshId) {
        if (used >= Capacity) return false;
        sets[used] = active; ids[used] = activeId; ++used;
        active = fresh; activeId = freshId;
        return true;
    }
    template<class Each> void drain(Each each) {
        for (unsigned i = 0; i < used; ++i) { each(sets[i]); sets[i] = Set {}; ids[i] = CoverIdentity {}; }
        used = 0;
    }
};

enum class IdentityResult { Unknown, Same, Reused, Rebuilt, Refused, Failed };
static inline const char *identityResultName(IdentityResult result) {
    switch (result) {
        case IdentityResult::Unknown: return "unknown";
        case IdentityResult::Same:    return "same";
        case IdentityResult::Reused:  return "reused";
        case IdentityResult::Rebuilt: return "rebuilt";
        case IdentityResult::Refused: return "refused";
        case IdentityResult::Failed:  return "failed";
    }
    return "unknown";
}
// One reopen. create builds the new cover's keyboard (createDevice); reuse(i)
// and park() swap sets under the caller's input gate. A new touchpad is not
// built here: the reopen that follows attaches one for an active set without.
template<class Create, class Reuse, class Park>
IdentityResult reconcileCover(const CoverIdentity &active, const CoverIdentity &read,
                              const CoverIdentity *parked, unsigned count, unsigned capacity,
                              Create create, Reuse reuse, Park park) {
    IdentityPlan plan = planIdentity(active, read, parked, count, capacity);
    switch (plan.action) {
        case IdentityAction::Unknown: return IdentityResult::Unknown;
        case IdentityAction::Same:    return IdentityResult::Same;
        case IdentityAction::Refuse:  return IdentityResult::Refused;
        case IdentityAction::Reuse:   reuse(plan.parked); return IdentityResult::Reused;
        case IdentityAction::Rebuild:
            if (!create(read.keyboard)) return IdentityResult::Failed;
            return park() ? IdentityResult::Rebuilt : IdentityResult::Failed;
    }
    return IdentityResult::Unknown;
}
}
#endif
