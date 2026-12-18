// SPDX-License-Identifier: MIT
#pragma once
// #45 I4: the panel's
// brightness as an IODisplay parameter, served by the KMS bridge's backlight
// op (bsxe_kms.h; intel_backlight_set_acpi under connection_mutex). Attached
// under slot 0 while it is bound to KMS (call site: stage I8).
#include <IOKit/graphics/IODisplay.h>
#include <IOKit/IOWorkLoop.h>
#include <stdint.h>

namespace BigSurfDisplay {
// KmsHead::backlightInfo (contract version 2): the panel's level and range,
// whether Linux has the backlight enabled, and the functions it installed
// (kBsxeKmsBacklight*).
struct BacklightInfo { uint32_t level, max, enabled, kind; };
// #45 P: the level the owner set survives a reboot. macOS keeps none for a
// built-in panel above the driver: WindowServer's CoreDisplay
// (InitializeBrightnessControl) reads the display's linear-brightness and
// writes it back, its display preferences hold no brightness, and
// CoreBrightness's DisplayMacOS module (the one used here) stores none. On an
// Intel Mac the framebuffer's AppleBacklightParameterHandler (25G241
// AppleBacklightExpert.kext) keeps it in NVRAM: setPanelTable reads
// "backlight-level" as the starting level, setBrightnessParameters writes it on
// a change. This driver does the same with its own variable (Apple's is a
// UInt16 raw value; this PWM's range is 0..192000): NVRAM
// "bigsurf-backlight-level" (Apple GUID), 8 bytes, level then the maximum it
// belongs to, little-endian.
struct StoredLevel { uint32_t level, max; };
// /options: found is whether the variable exists; out holds its value when it
// is 8 bytes, else zeros (refused by restore).
bool loadStoredLevel(StoredLevel &out);
// Writes the variable and commits it (IONVRAM-FORCESYNCNOW, as BigSurfXe's
// guards). From a kernel thread: IODTNVRAM refuses a write from a task that is
// neither the kernel nor admin (xnu IONVRAM.cpp verifyPermission).
bool saveStoredLevel(const StoredLevel &level);
// #529: WindowServer's startup mode for the panel. A permanent configuration ends
// in CoreDisplay's MPSetStartupMode -> IOFBSetStartupDisplayModeAndDepth ->
// IOFramebuffer::setStartupDisplayMode, where an Apple driver records the mode the
// next boot lights. NVRAM "bigsurf-xe-display-startup" (Apple GUID), 12 bytes: the
// mode's nominal width, height and refresh (16.16) as getInformationForDisplayMode
// reports them, little-endian. Same rules as the level (found; kernel thread).
struct StoredStartup { uint32_t width, height, refresh; };
bool loadStoredStartup(StoredStartup &out);
bool saveStoredStartup(const StoredStartup &mode);
// KmsHead::backlight: set=false reads the level and the maximum; set=true
// applies level (0..max) and returns what the bridge stored. info may be null
// (a backend without the version-2 op); Unsupported from it means the same.
// persist (null: nothing is kept) takes a committed level that differs from the
// stored one, on the work loop.
struct BacklightPort {
    void *ctx;
    IOReturn (*backlight)(void *ctx, bool set, uint32_t &level, uint32_t &max);
    IOReturn (*info)(void *ctx, BacklightInfo &out);
    void (*persist)(void *ctx, const StoredLevel &level);
};
enum class Restored : uint8_t { Nvram, Absent, Unusable };
// Bridge state as the framebuffer sees it. Callers serialize on the
// framebuffer's work loop, the same gate as every other KmsHead op.
class BacklightParameters {
public:
    void bind(const BacklightPort &port);
    void unbind();
    // One op: info where the backend has it, else the backlight get. Present
    // while bound and the bridge reports a maximum.
    IOReturn refresh();
    // Clamped to floor()..max, one set op; level() follows the bridge's reply.
    IOReturn set(uint32_t level);
    // After the bind's refresh: a stored level of this maximum within
    // floor()..max is set (one set op, its result in rc) and is what NVRAM
    // holds; anything else leaves Linux's level and no op.
    Restored restore(bool found, const StoredLevel &stored, IOReturn &rc);
    // "commit": hands level() to the port's persist when it differs from what
    // NVRAM holds.
    void commit();
    // #479, #485: display power, from AppleBacklightDisplay's "dsyp"
    // (IOBacklightDisplay.cpp:829-874: Off at display power 0 and 1 and while
    // the lid is closed, On otherwise). Off is one set op of 0, which
    // intel_backlight_set_acpi applies as PWM duty 0 (this panel's VBT minimum is
    // 0); the PWM controller, panel power and pipe stay on, so WindowServer's
    // flips and vblanks carry on with the lid closed (owner decision 3: the pipe
    // goes off only through kIOPowerAttribute, after WindowServer is told).
    // level() keeps the level from before. On is one set op of level(). A
    // request for the state already held takes no op. While dark, set() changes
    // level() only and refresh() keeps it (the bridge then holds 0).
    IOReturn setPower(bool on);
    bool dark() const { return dark_; }
    // #45 G4: the lowest level offered, the parameter's minimum. Level 0 turns
    // the PWM backlight off and this panel's VBT minimum is 0, so Linux's own
    // minimum is 0 (get_backlight_min_vbt) and a visible bottom is left to the
    // caller. The firmware has one: the lowest _BCL level is 1 % (DSDT PBCL,
    // 1..100), which _BCM posts as BCLP 1 * 255 / 100 = 2 of 255 (SSDT13 AINT),
    // and Linux's ASLE handler applies a BCLP with intel_backlight_set_acpi(bclp,
    // 255): round(2 * max / 255), 1506 of 192000.
    static constexpr uint32_t floorBclp = 2, bclpMax = 255;
    uint32_t floor() const { return uint32_t((uint64_t(max_) * floorBclp + bclpMax / 2) / bclpMax); }
    bool present() const { return bound_ && max_; }
    uint32_t level() const { return level_; }
    uint32_t maximum() const { return max_; }
    // From the last info refresh; false and kBsxeKmsBacklightNone (0) without it.
    bool enabled() const { return enabled_; }
    uint32_t kind() const { return kind_; }
private:
    BacklightPort port_{};
    bool bound_ = false, enabled_ = false, dark_ = false;
    uint32_t level_ = 0, max_ = 0, kind_ = 0;
    StoredLevel stored_{};
};
}

// The IODisplayParameterHandler IODisplay finds under the framebuffer. It
// publishes in IODisplayParameters
// "brightness", "linear-brightness" and "usable-linear-brightness" (each
// floor..max, value the current level) and "commit" (value 0), and routes a
// doIntegerSet of any of the three to the bridge on the framebuffer's work loop
// as the same Linux level; "commit" hands the level to BacklightParameters::
// commit (#45 P: CoreBrightness commits once a slider move settles, its
// DSDeviceSetFloatReport rearming a commit timer). Absent (setDisplay false)
// while the bridge has no backlight.
//
// #45 B: the built-in slider and keys reach the panel through WindowServer's
// CoreDisplay, not through "brightness". CoreDisplay::Display (25G241
// CoreDisplay, InitializeBrightnessControl 0x7ff80538ddb0, its constructor at
// 0x7ff80538d182) keeps one parameter name for the backlight: "brightness" when
// the display's info dictionary carries IODisplayBacklightTypeAndVersion, else
// "linear-brightness" (the default it starts with); SetEDRScaleFactor
// (0x7ff8053845bb) writes that name with IODisplaySetFloatParameter and
// UpdateLinearBrightnessRange reads its range. This display has no
// IODisplayBacklightTypeAndVersion, so the slider wrote "linear-brightness",
// which IODisplay::setProperties drops when no handler published it.
// CoreBrightness reads "usable-linear-brightness" for its usable range.
//
// #649: CoreDisplay::Display::GetUserBrightness (25G241 0x7ff80538fca0) turns the
// linear level into the user level by writing "linear-brightness-probe" and
// reading "brightness-probe"; RefreshUserBrightness (the key path, 0x7ff8053903c0)
// writes "brightness-probe" and sets the linear level it reads back from
// "linear-brightness-probe". WindowServer's sandbox lets those writes through only
// on an AppleBacklightDisplay, so the framebuffer makes the panel one (a registered
// "backlight" service and getAppleSense kGenericLCD, AppleBacklightDisplay::probe)
// and the pair is published only there: a write of one sets the other to the same
// value, no bridge op (the identity conversion); BigSurfBacklightProbe holds the
// last one. With the pair failing, GetUserBrightness took 1.0 and the first key
// step went from the top (180094 after a restored 42168, 02-566); on AppleDisplay
// the pair froze the key path (framebuffer 254), so there it is not published.
// "dsyp" carries AppleBacklightDisplay's display power to
// BacklightParameters::setPower (0 dark; 1, the dim state's MinUsable, and 2
// lit at the kept level); BigSurfBacklightPower reads "dark" or "lit".
// BigSurfBacklightDisplay names the display class the handler serves.
//
// Every set is recorded: BigSurfBacklightSets (the last kRecords, oldest
// first: "#<seq> <name> <value> -> level <level>/<max> rc 0x<rc>") and
// BigSurfBacklightSetCounts ({name: count}, commit included). setProperties
// records, as "<name> <value> unhandled", what is written to the display that
// no BigSurfBacklight parameter takes (IODisplay::setProperties hands every
// handler the whole write first), so one look after a slider move shows the
// parameter it wrote.
class BigSurfBacklight final : public IODisplayParameterHandler {
    OSDeclareDefaultStructors(BigSurfBacklight);
public:
    static constexpr unsigned kRecords = 16, kCounted = 8, kNameMax = 32;
    static BigSurfBacklight *withParameters(BigSurfDisplay::BacklightParameters *, IOWorkLoop *);
    bool setDisplay(IODisplay *display) override;
    bool doIntegerSet(OSDictionary *params, const OSSymbol *paramName, UInt32 value) override;
    bool doDataSet(const OSSymbol *, OSData *) override { return false; }
    bool doUpdate() override;
    IOReturn setProperties(OSObject *properties) override;
private:
    struct Record { uint32_t seq, value, level, max; int32_t rc; bool handled; char name[kNameMax]; };
    struct Count { uint32_t n; char name[kNameMax]; };
    static IOReturn refreshAction(OSObject *, void *, void *, void *, void *);
    static IOReturn setAction(OSObject *, void *, void *, void *, void *);
    static IOReturn commitAction(OSObject *, void *, void *, void *, void *);
    static IOReturn powerAction(OSObject *, void *, void *, void *, void *);
    static bool observe(void *self, const OSSymbol *key, OSObject *object);
    static bool ours(const OSSymbol *name);
    bool publish();
    void record(const char *name, uint32_t value, bool handled, IOReturn rc);
    void count(const char *name);
    void publishRecords();
    BigSurfDisplay::BacklightParameters *params_ = nullptr;
    IOWorkLoop *loop_ = nullptr;
    IODisplay *display_ = nullptr;
    Record records_[kRecords] = {};
    Count counts_[kCounted] = {};
    uint32_t seq_ = 0;
};
