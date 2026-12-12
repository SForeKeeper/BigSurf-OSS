// SPDX-License-Identifier: BSD-3-Clause
// Audio A0 host tests: the production decoder against a synthetic table that uses
// the encodings of this machine's SNDW and SDCA function objects (embedded and
// named hierarchical children, buffer-extension tables, integer and package
// values), with the faults the plan names.
#include "Check.hpp"
#include "HostAcpi.hpp"
#include "../Rt1320.hpp"

using namespace BigSurfAudio;
using namespace HostAcpi;

namespace {

Value linkPackage(uint64_t quirk, uint64_t ipClock) {
    return P({Uuid(kDevicePropertiesUuid), P({
        Pair("intel-quirk-mask", I(quirk)),
        Pair("intel-sdw-ip-clock", I(ipClock)),
        Pair("intel-sdw-doais", I(1)),
        Pair("intel-sdw-dods", I(1)),
        Pair("mipi-sdw-clock-stop-mode0-supported", I(1)),
        Pair("mipi-sdw-clock-stop-mode1-supported", I(0)),
        Pair("mipi-sdw-clock-frequencies-supported", P({I(4800000), I(9600000)})),
        Pair("mipi-sdw-default-frame-rate", I(48000)),
        Pair("mipi-sdw-default-frame-row-size", I(50)),
        Pair("mipi-sdw-default-frame-col-size", I(4)),
        Pair("mipi-sdw-dynamic-frame-shape", I(1)),
        Pair("mipi-sdw-command-error-threshold", I(16)),
    })});
}

// SNDW: links 0..3 in the manager list, 0 and 1 named, 2 embedded, 3 disabled by quirk.
Device controller() {
    Device d;
    d.names["LNK0"] = linkPackage(0, 38400000);
    d.names["LNK1"] = linkPackage(0, 24000000);
    d.names["LNK3"] = linkPackage(kQuirkBusDisable, 38400000);
    d.names["_DSD"] = P({
        Uuid(kDevicePropertiesUuid), P({
            Pair("mipi-sdw-sw-interface-revision", I(0x00010000)),
            Pair("mipi-sdw-manager-list", I(0x0f)),
            Pair("mipi-sdw-master-count", I(4)),
        }),
        Uuid(kHierarchicalUuid), P({
            Pair("mipi-sdw-link-0-subproperties", S("LNK0")),
            Pair("mipi-sdw-link-1-subproperties", S("LNK1")),
            Pair("mipi-sdw-link-2-subproperties", linkPackage(0, 19200000)),
            Pair("mipi-sdw-link-3-subproperties", S("LNK3")),
        }),
    });
    return d;
}

std::string write(uint32_t a, uint8_t v) {
    std::string s(5, '\0');
    for (int i = 0; i < 4; ++i) s[i] = char((a >> (8 * i)) & 0xff);
    s[4] = char(v);
    return s;
}

std::string table() {
    return write(0xc000, 0x01) + write(0xffff, 0x02) + write(0x10007000, 0x67) + write(0x10007fff, 0x80) +
           write(0x1000d004, 0x0e) + write(0x3fc2bfc0, 0x00) + write(0x3fe36fff, 0x11);
}

Device function(uint64_t dc, const std::string &buffer, bool withTable = true) {
    Device d;
    d.names["_ADR"] = I(4);
    d.names["C005"] = P({Uuid(kDevicePropertiesUuid), P({
        Pair("mipi-sdca-control-access-mode", I(5)),
        Pair("mipi-sdca-control-dc-value", I(dc)),
    })});
    d.names["BUF0"] = B(buffer);
    std::vector<Value> dsd = {
        Uuid(kDevicePropertiesUuid), P({Pair("mipi-sdw-sw-interface-revision", I(0x00020001))}),
        Uuid(kHierarchicalUuid), P({Pair("mipi-sdca-control-0x5-subproperties", S("C005"))}),
    };
    if (withTable) {
        dsd.push_back(Uuid(kBufferUuid));
        dsd.push_back(P({Pair("mipi-sdca-function-initialization-table", S("BUF0"))}));
    }
    d.names["_DSD"] = P(dsd);
    return d;
}

AcpiStatus decode(Device &d, FunctionProperties &f, uint32_t revision = 0x0801) {
    return decodeFunction(d.names.at("_ADR").integer, d.dsd(), d.scope(), revision, Rt1320::kInitWindows,
                          Rt1320::kInitWindowCount, f);
}

}  // namespace

// The ACPI plane below HDAS for the controller scan: a tree of _ADR values.
struct Plane {
    struct Node {
        bool hasAdr = true;
        uint64_t adr = 0;
        std::vector<Node> children;
    };
    static PlaneDevice device(Node *n) {
        PlaneDevice d;
        d.context = n;
        d.address = [](void *c, uint64_t &adr) {
            auto node = static_cast<Node *>(c);
            adr = node->adr;
            return node->hasAdr;
        };
        d.child = [](void *c, unsigned i) {
            auto node = static_cast<Node *>(c);
            return i < node->children.size() ? device(&node->children[i]) : PlaneDevice();
        };
        return d;
    }
    static Node leaf(uint64_t adr) { Node n; n.adr = adr; return n; }
    static Node with(uint64_t adr, std::vector<Node> children) { Node n; n.adr = adr; n.children = std::move(children); return n; }
    static const Node *find(Node &hdas, unsigned depth = 2) {
        return static_cast<const Node *>(findSoundWireController(device(&hdas), depth).context);
    }
};

// A1 read this machine's plane: HDAS(_ADR 0x1f0003) > IDA@10000000 >
// SNDW@40000000 > SWRA@5d132000, SWRB@5d132001 (each AF02@2, AF04@4), and
// UAOL@50000000 beside SNDW.
TEST(controller_scan_finds_sndw_under_ida_beside_uaol) {
    const auto swr = [](uint64_t adr) { return Plane::with(adr, {Plane::leaf(2), Plane::leaf(4)}); };
    Plane::Node hdas = Plane::with(0x1f0003, {Plane::with(0x10000000, {
        Plane::with(0x40000000, {swr(0x5d132000), swr(0x5d132001)}),
        Plane::leaf(0x50000000),
    })});
    const Plane::Node *sndw = Plane::find(hdas);
    CHECK(sndw == &hdas.children[0].children[0] && sndw->adr == kControllerAddress && sndw->children.size() == 2);
    // UAOL listed before SNDW changes nothing; neither does a sibling of IDA.
    std::swap(hdas.children[0].children[0], hdas.children[0].children[1]);
    hdas.children.insert(hdas.children.begin(), Plane::leaf(0x50000000));
    sndw = Plane::find(hdas);
    CHECK(sndw && sndw->adr == kControllerAddress && sndw->children.size() == 2);
    // SNDW as a direct child of HDAS, as on other platforms.
    Plane::Node direct = Plane::with(0x1f0003, {Plane::leaf(0x50000000), Plane::with(0x40000000, {swr(0x5d132000)})});
    CHECK(Plane::find(direct) == &direct.children[1]);
    // A device without _ADR is passed over and its children are still walked.
    Plane::Node unnamed = Plane::with(0x1f0003, {Plane::with(0, {Plane::leaf(0x40000000)})});
    unnamed.children[0].hasAdr = false;
    CHECK(Plane::find(unnamed) == &unnamed.children[0].children[0]);
}

TEST(controller_scan_takes_no_other_device) {
    // No SNDW: UAOL (0x50000000) and IDA (0x10000000) are not it, nor is another
    // link type or the same nibble with other low bits.
    Plane::Node none = Plane::with(0x1f0003, {Plane::with(0x10000000, {Plane::leaf(0x50000000), Plane::leaf(0x40000001)}),
                                              Plane::leaf(0x30000000)});
    CHECK(Plane::find(none) == nullptr);
    // Three levels down is outside the walk (acpi_walk_namespace, max depth 2).
    Plane::Node deep = Plane::with(0x1f0003, {Plane::with(0x10000000, {Plane::with(0x20000000, {Plane::leaf(0x40000000)})})});
    CHECK(Plane::find(deep) == nullptr && Plane::find(deep, 3) == &deep.children[0].children[0].children[0]);
    Plane::Node empty = Plane::leaf(0x1f0003);
    CHECK(Plane::find(empty) == nullptr && findSoundWireController(PlaneDevice()).context == nullptr);
}

TEST(controller_links_from_named_and_embedded_children) {
    Device d = controller();
    ControllerProperties c;
    CHECK(decodeController(d.dsd(), d.scope(), c) == AcpiStatus::Ok);
    CHECK(c.revision == 0x00010000 && c.managerList == 0x0f && c.count == 4);
    CHECK(c.linkMask == 0x7);   // link 3 has BUS_DISABLE
    const LinkProperties &l0 = c.links[0];
    CHECK(l0.enabled && l0.ipClock == 38400000 && l0.mclkFreq == 19200000);
    CHECK(l0.clockFreqCount == 2 && l0.clockFreqs[1] == 9600000 && l0.maxClockFreq == 9600000);
    CHECK(l0.clockStopModes == 1 && l0.dynamicFrame && l0.errThreshold == 16);
    CHECK(l0.defaultFrameRate == 48000 && l0.defaultRow == 50 && l0.defaultCol == 4);
    // Intel defaults where the table is silent (intel_auxdevice.c:200-208).
    CHECK(l0.doaise == 1 && l0.doais == 1 && l0.dods == 1 && l0.clde == 0);
    CHECK(c.links[1].mclkFreq == 12000000 && c.links[2].mclkFreq == 9600000);
    CHECK(!c.links[3].enabled && c.links[3].quirkMask == kQuirkBusDisable);
    CHECK(d.evaluations == 3);   // LNK0, LNK1, LNK3; link 2 is embedded
}

TEST(controller_master_count_when_no_manager_list) {
    Device d = controller();
    d.names["_DSD"].elements[1] = P({Pair("mipi-sdw-master-count", I(2))});
    ControllerProperties c;
    CHECK(decodeController(d.dsd(), d.scope(), c) == AcpiStatus::Ok);
    CHECK(c.managerList == 0x3 && c.count == 2 && c.linkMask == 0x3);
}

TEST(controller_link_counts) {
    Device d = controller();
    ControllerProperties c;
    d.names["_DSD"].elements[1] = P({Pair("mipi-sdw-manager-list", I(0))});
    CHECK(decodeController(d.dsd(), d.scope(), c) == AcpiStatus::NoLinks);
    d.names["_DSD"].elements[1] = P({Pair("mipi-sdw-master-count", I(0))});
    CHECK(decodeController(d.dsd(), d.scope(), c) == AcpiStatus::NoLinks);
    d.names["_DSD"].elements[1] = P({Pair("mipi-sdw-master-count", I(6))});
    CHECK(decodeController(d.dsd(), d.scope(), c) == AcpiStatus::TooMany);
    d.names["_DSD"].elements[1] = P({Pair("mipi-sdw-sw-interface-revision", I(1))});
    CHECK(decodeController(d.dsd(), d.scope(), c) == AcpiStatus::Missing);
}

TEST(controller_unnamed_link_is_not_selected) {
    Device d = controller();
    d.names.erase("LNK1");
    ControllerProperties c;
    CHECK(decodeController(d.dsd(), d.scope(), c) == AcpiStatus::Ok);
    CHECK(c.linkMask == 0x5);
}

TEST(controller_truncated_packages) {
    ControllerProperties c;
    {   Device d = controller();   // odd element count
        d.names["_DSD"].elements.pop_back();
        CHECK(decodeController(d.dsd(), d.scope(), c) == AcpiStatus::Truncated); }
    {   Device d = controller();   // a property pair cut to its key
        d.names["_DSD"].elements[1].elements[1].elements.pop_back();
        CHECK(decodeController(d.dsd(), d.scope(), c) == AcpiStatus::Truncated); }
    {   Device d = controller();   // a UUID cut short
        d.names["_DSD"].elements[0].bytes.pop_back();
        CHECK(decodeController(d.dsd(), d.scope(), c) == AcpiStatus::Truncated); }
    {   Device d = controller();   // a link package with only its UUID
        d.names["LNK0"].elements.pop_back();
        CHECK(decodeController(d.dsd(), d.scope(), c) == AcpiStatus::Truncated); }
}

TEST(controller_bad_values) {
    ControllerProperties c;
    {   Device d = controller();   // u16 Intel property over its width
        d.names["LNK0"].elements[1].elements[3] = Pair("intel-sdw-dods", I(0x10000));
        CHECK(decodeController(d.dsd(), d.scope(), c) == AcpiStatus::BadType); }
    {   Device d = controller();   // a target that is a path, not a local name
        d.names["_DSD"].elements[3].elements[0] = Pair("mipi-sdw-link-0-subproperties", S("\\_SB.LNK0"));
        CHECK(decodeController(d.dsd(), d.scope(), c) == AcpiStatus::BadType); }
    {   Device d = controller();
        std::vector<Value> many;
        for (int i = 0; i < 9; ++i) many.push_back(I(1000));
        d.names["LNK0"].elements[1].elements[6] = Pair("mipi-sdw-clock-frequencies-supported", P(many));
        CHECK(decodeController(d.dsd(), d.scope(), c) == AcpiStatus::TooMany); }
}

TEST(peripheral_address_fields) {
    const PeripheralAddress a = decodePeripheralAddress(0x000030025D132001ull);
    CHECK(a.link == 0 && a.version == 3 && a.unique == 0);
    CHECK(a.mfg == Rt1320::kManufacturer && a.part == Rt1320::kPart && a.classId == 1);
    CHECK(decodePeripheralAddress(0x000030025D132000ull).classId == 0);
}

TEST(function_type_and_table) {
    Device d = function(1, table());
    FunctionProperties f;
    CHECK(decode(d, f) == AcpiStatus::Ok);
    CHECK(f.number == 4 && f.type == kFunctionSmartAmp && f.init.count == 7);
    CHECK(f.init.address(2) == 0x10007000 && f.init.value(2) == 0x67);
    CHECK(f.init.address(6) == 0x3fe36fff && f.init.value(6) == 0x11);
    // The table is the evaluated buffer itself, not a copy.
    CHECK(f.init.data == reinterpret_cast<const uint8_t *>(d.names["BUF0"].bytes.data()));
}

TEST(function_type_renumbered_before_0801) {
    Device d = function(2, table());
    FunctionProperties f;
    CHECK(decode(d, f, 0x0800) == AcpiStatus::Ok && f.type == kFunctionSmartMic);
    Device bad = function(9, table());
    CHECK(decode(bad, f, 0x0800) == AcpiStatus::BadType);
}

TEST(function_without_table) {
    Device d = function(3, table(), false);
    FunctionProperties f;
    CHECK(decode(d, f) == AcpiStatus::Ok && f.type == 3 && f.init.count == 0);
    Device empty = function(3, "");
    CHECK(decode(empty, f) == AcpiStatus::Ok && f.init.count == 0);
}

TEST(function_faults) {
    FunctionProperties f;
    {   Device d = function(1, table().substr(0, 14));   // odd-length: 2 writes and 4 bytes
        CHECK(decode(d, f) == AcpiStatus::BadLength && f.init.count == 0); }
    {   Device d = function(1, table() + write(0xbfff, 0));   // below the vendor window
        CHECK(decode(d, f) == AcpiStatus::OutOfRange); }
    {   Device d = function(1, write(0x10008000, 0));   // one past the patch window
        CHECK(decode(d, f) == AcpiStatus::OutOfRange); }
    {   Device d = function(1, write(0x41001988, 0));   // PDE23 request (an SDCA control) is not a table target
        CHECK(decode(d, f) == AcpiStatus::OutOfRange); }
    {   Device d = function(1, table());   // the named buffer is absent
        d.names.erase("BUF0");
        CHECK(decode(d, f) == AcpiStatus::Missing); }
    {   Device d = function(1, table());   // the name resolves to a package
        d.names["BUF0"] = P({I(1)});
        CHECK(decode(d, f) == AcpiStatus::BadType); }
    {   Device d = function(1, table());   // truncated control package
        d.names["C005"].elements.pop_back();
        CHECK(decode(d, f) == AcpiStatus::Truncated); }
    {   Device d = function(1, table());   // truncated buffer-extension pair
        d.names["_DSD"].elements[5].elements[0].elements.pop_back();
        CHECK(decode(d, f) == AcpiStatus::Truncated); }
    {   Device d = function(1, table());
        d.names["_ADR"] = I(8);
        CHECK(decode(d, f) == AcpiStatus::BadType); }
}

int main() { return Check::run(); }
