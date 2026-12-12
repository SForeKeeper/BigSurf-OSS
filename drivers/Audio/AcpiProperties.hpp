// SPDX-License-Identifier: BSD-3-Clause
// Audio A0: decoder for the SoundWire controller _DSD (link properties) and the
// SDCA function _DSD (function number, type, initialization table).
//
// Input is the evaluated ACPI object, as IOACPIPlatformDevice::evaluateObject
// returns it (OSArray/OSNumber/OSString/OSData), seen through AcpiNode. The
// controller's _INI rewrites its _DSD and LNKx packages from NVS (XTAL, link
// enables, DSDT SNDW._INI), so only the evaluated objects carry the runtime
// values; a raw-table reader would see the static defaults. Named targets of
// the hierarchical and buffer extensions ("LNK0", "BUF0") are evaluated on the
// same device through AcpiScope, as Linux does (drivers/acpi/property.c:206-213
// and 499-511). The decoder keeps no state and allocates nothing.
#pragma once
#if defined(KERNEL)
#include <stdint.h>
#include <stddef.h>
#else
#include <cstdint>
#include <cstddef>
#endif

namespace BigSurfAudio {

enum class AcpiKind : uint8_t { None, Integer, String, Buffer, Package };

// A borrowed view of one evaluated ACPI object.
struct AcpiOps {
    AcpiKind (*kind)(const void *handle);
    uint64_t (*integer)(const void *handle);
    const char *(*string)(const void *handle, size_t *length);
    const uint8_t *(*buffer)(const void *handle, size_t *length);
    size_t (*count)(const void *handle);
    const void *(*element)(const void *handle, size_t index);
};

struct AcpiNode {
    const void *handle = nullptr;
    const AcpiOps *ops = nullptr;
    AcpiKind kind() const { return handle && ops ? ops->kind(handle) : AcpiKind::None; }
    uint64_t integer() const { return ops->integer(handle); }
    size_t count() const { return kind() == AcpiKind::Package ? ops->count(handle) : 0; }
    AcpiNode at(size_t index) const {
        AcpiNode n; if (index < count()) { n.handle = ops->element(handle, index); n.ops = ops; } return n;
    }
    bool isString(const char *text) const;
    const uint8_t *bytes(size_t &length) const;
};

// Evaluates a 4-character object name on the device whose _DSD is decoded.
// The scope owns what it returns until it is destroyed.
struct AcpiScope {
    void *context = nullptr;
    AcpiNode (*resolve)(void *context, const char *name) = nullptr;
};

enum class AcpiStatus : uint8_t {
    Ok,
    Missing,      // a required property or named target is absent
    Truncated,    // a _DSD or property package is cut short or malformed
    BadType,      // a value has the wrong ACPI type or overflows its width
    BadLength,    // init table length is not a multiple of 5 bytes
    OutOfRange,   // an init-table address is outside the function's windows
    TooMany,      // more entries than the fixed storage holds, or links over SDW_INTEL_MAX_LINKS
    NoLinks,      // the controller names no link (intel-sdw-acpi.c:105-108)
};
const char *statusName(AcpiStatus status);

// _DSD UUIDs, byte order as ToUUID stores them.
extern const uint8_t kDevicePropertiesUuid[16];   // daffd814-6eba-4d8c-8a91-bc9bbf4aa301
extern const uint8_t kHierarchicalUuid[16];       // dbb8e3e6-5886-4ba6-8795-1319f52a966b
extern const uint8_t kBufferUuid[16];             // edb12dd0-363d-4085-a3d2-49522ca160c4

// Linux limits: SDW_INTEL_MAX_LINKS (include/linux/soundwire/sdw_intel.h:463).
constexpr unsigned kMaxLinks = 5;
// Fixed storage for the frequency and gear lists (the DSDT has 2 and none).
constexpr unsigned kMaxClockEntries = 8;
// SDW_INTEL_QUIRK_MASK_BUS_DISABLE (include/linux/soundwire/sdw_intel.h:387).
constexpr uint32_t kQuirkBusDisable = 1u << 1;
// The SNDW _ADR (sound/hda/core/intel-sdw-acpi.c:25, 154-160).
constexpr uint64_t kControllerAddress = 0x40000000;

struct LinkProperties {
    bool enabled = false;               // in the manager list and not BUS_DISABLE
    uint32_t quirkMask = 0;
    uint32_t ipClock = 0;               // "intel-sdw-ip-clock" as the firmware reports it
    uint32_t mclkFreq = 0;              // ipClock / 2 (drivers/soundwire/intel_auxdevice.c:176-182)
    uint32_t clockStopModes = 0;        // BIT(0) mode0, BIT(1) mode1 (mipi_disco.c:73-79)
    uint32_t maxClockFreq = 0;          // mipi_disco.c:81-112
    uint32_t clockFreqs[kMaxClockEntries] = {};
    uint8_t clockFreqCount = 0;
    uint32_t clockGears[kMaxClockEntries] = {};
    uint8_t clockGearCount = 0;
    uint32_t defaultFrameRate = 0, defaultRow = 0, defaultCol = 0;
    bool dynamicFrame = false;
    uint32_t errThreshold = 0;
    // Intel properties with hardware defaults (intel_auxdevice.c:200-236).
    uint16_t clde = 0, doaise2 = 0, dodse2 = 0, clds = 0, clss = 0;
    uint16_t doaise = 1, doais = 3, dodse = 0, dods = 1;
};

struct ControllerProperties {
    uint32_t revision = 0;              // "mipi-sdw-sw-interface-revision"
    uint32_t managerList = 0;           // bit per link
    uint32_t count = 0;                 // links named by the firmware
    uint32_t linkMask = 0;              // links enabled after the quirk check
    LinkProperties links[kMaxLinks];
};

// Decodes SNDW._DSD as sdw_intel_scan_controller (sound/hda/core/intel-sdw-acpi.c:56-133),
// then each enabled link as sdw_master_read_prop (drivers/soundwire/mipi_disco.c:49-152)
// and sdw_master_read_intel_prop (drivers/soundwire/intel_auxdevice.c:156-237).
AcpiStatus decodeController(AcpiNode dsd, const AcpiScope &scope, ControllerProperties &out);

// A peripheral _ADR (include/linux/soundwire/sdw.h:515-527).
struct PeripheralAddress {
    uint8_t link = 0, version = 0, unique = 0, classId = 0;
    uint16_t mfg = 0, part = 0;
};
PeripheralAddress decodePeripheralAddress(uint64_t adr);

// Peripheral _DSD: the SDCA interface revision decides function-type renumbering
// (sound/soc/sdca/sdca_functions.c:28-60).
AcpiStatus decodePeripheralRevision(AcpiNode dsd, uint32_t &sdcaRevision);
// Peripheral _DSD "mipi-sdw-simplified-clockstopprepare-sm-supported", which
// sdw_slave_read_prop puts into prop.simple_clk_stop_capable (mipi_disco.c:433-434):
// true when present and a nonzero u8, false for anything else, an unreadable _DSD
// included. A peripheral with it gets no ClockStopPrepare before a clock stop.
bool decodePeripheralSimpleClockStop(AcpiNode dsd);

struct AddressRange { uint32_t first, last; };

// The init table, kept as the evaluated buffer: 5 bytes per write, __le32 address
// then the value (sound/soc/sdca/sdca_functions.c:203-246).
struct InitTable {
    const uint8_t *data = nullptr;
    size_t count = 0;
    uint32_t address(size_t i) const {
        const uint8_t *p = data + i * 5;
        return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
    }
    uint8_t value(size_t i) const { return data[i * 5 + 4]; }
};

// Checks length (sdca_functions.c:224-227) and that every address lies in one of
// the function's windows. Linux applies the table without an address check
// (sdca_regmap.c:367-379); the windows are checked here because a table that
// would write outside the codec's register map is a decoding fault, and the
// writes go to a power amplifier.
AcpiStatus decodeInitTable(const uint8_t *data, size_t length, const AddressRange *ranges, size_t rangeCount,
                           InitTable &out);

constexpr uint32_t kFunctionSmartAmp = 0x01, kFunctionSmartMic = 0x03;   // include/sound/sdca_function.h:73-75

struct FunctionProperties {
    uint8_t number = 0;                 // _ADR, 1..7 (sdca_functions.c:107-115)
    uint32_t type = 0;                  // control 0x5 DC value, renumbered for revision < 0x0801
    InitTable init;                     // empty when the function has no table
};

// Decodes an SDCA function as find_sdca_function (sdca_functions.c:90-179) and
// find_sdca_init_table (sdca_functions.c:208-252).
AcpiStatus decodeFunction(uint64_t adr, AcpiNode dsd, const AcpiScope &scope, uint32_t sdcaRevision,
                          const AddressRange *ranges, size_t rangeCount, FunctionProperties &out);

// One device of the ACPI plane below HDAS, for the controller scan. A device
// with a null context is no device.
struct PlaneDevice {
    void *context = nullptr;
    // The device's _ADR; false when it has none.
    bool (*address)(void *context, uint64_t &adr) = nullptr;
    // Its INDEX'th child device; no device after the last.
    PlaneDevice (*child)(void *context, unsigned index) = nullptr;
};
// sdw_intel_acpi_scan (sound/hda/core/intel-sdw-acpi.c:134-199): the namespace
// below HDAS is walked DEPTH levels deep (2: SNDW is a child or a grandchild of
// HDAS) for the device whose _ADR is kControllerAddress; a device without _ADR,
// or with another one (this machine: IDA 0x10000000 above SNDW, UAOL 0x50000000
// beside it), is passed over and the walk goes on through its children.
PlaneDevice findSoundWireController(const PlaneDevice &hdas, unsigned depth = 2);

}  // namespace BigSurfAudio
