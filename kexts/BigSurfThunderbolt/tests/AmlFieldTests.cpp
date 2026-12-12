// #966: AmlField.hpp against tables encoded here the way the platform's are: a global NVS region at a constant
// address with a field far into it (a multi-byte reserved gap), a region whose address is a Name of another
// table, access-type entries inside a field list, a field that is a single bit of a register, a SystemIO region
// (the CMOS index/data pair), a region whose address is computed, and the bytes of a Field opcode inside a
// buffer. The firmware's tables are data the driver did not write: every truncation of them is parsed too, under
// the address sanitizer, and gives either the full table's answer or none.
#include "../AmlField.hpp"
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>
static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while (0)
using namespace bstb::aml;
using Bytes = std::vector<uint8_t>;

static void put(Bytes &out, const Bytes &more) {out.insert(out.end(), more.begin(), more.end());}
static Bytes text(const std::string &s) {return Bytes(s.begin(), s.end());}

// PkgLength of a package whose content after the length is `content` bytes: the length counts itself.
static Bytes package(size_t content) {
    for (size_t own = 1; own <= 4; ++own) {
        const size_t length = content + own;
        if (own == 1 && length < 0x40) return {uint8_t(length)};
        if (own > 1 && length < (size_t(1) << (4 + 8 * (own - 1)))) {
            Bytes out {uint8_t((own - 1) << 6 | (length & 0xf))};
            for (size_t i = 0; i + 1 < own; ++i) out.push_back(uint8_t(length >> (4 + 8 * i)));
            return out;
        }
    }
    assert(false);
    return {};
}
// A field list entry's bit count: a PkgLength that does not count itself.
static Bytes bits(size_t count) {
    if (count < 0x40) return {uint8_t(count)};
    if (count < 0x1000) return {uint8_t(0x40 | (count & 0xf)), uint8_t(count >> 4)};
    return {uint8_t(0x80 | (count & 0xf)), uint8_t(count >> 4), uint8_t(count >> 12)};
}
static Bytes named(const std::string &name, size_t count) {
    Bytes out = text(name);
    put(out, bits(count));
    return out;
}
static Bytes reserved(size_t count) {
    Bytes out {0x00};
    put(out, bits(count));
    return out;
}
static Bytes dword(uint32_t v) {return {0x0c, uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)};}
static Bytes region(const Bytes &name, uint8_t space, const Bytes &offset, const Bytes &length) {
    Bytes out {0x5b, 0x80};
    put(out, name);
    out.push_back(space);
    put(out, offset);
    put(out, length);
    return out;
}
static Bytes field(const Bytes &regionName, const std::vector<Bytes> &entries) {
    Bytes body = regionName;
    body.push_back(0x01);  // FieldFlags
    for (const Bytes &e : entries) put(body, e);
    Bytes out {0x5b, 0x81};
    put(out, package(body.size()));
    put(out, body);
    return out;
}
static Bytes name(const std::string &n, const Bytes &value) {
    Bytes out {0x08};
    put(out, text(n));
    put(out, value);
    return out;
}

struct Answer {
    bool found;
    uint64_t address;
    uint32_t bytes;
};
static Answer ask(const std::vector<Bytes> &tables, const char *variable) {
    std::vector<Table> view;
    for (const Bytes &t : tables) view.push_back({t.data(), t.size()});
    Answer a {false, 0, 0};
    a.found = locate(view.data(), view.size(), variable, a.address, a.bytes);
    return a;
}

int main() {
    // The differentiated table: 36 header bytes that are not AML, then the objects.
    Bytes dsdt(36, 0x5b);  // a header full of the extended opcode prefix
    put(dsdt, name("TCNB", dword(0x70042f98)));
    put(dsdt, region(text("TCNV"), 0x00, text("TCNB"), {0x0b, 0x80, 0x00}));
    put(dsdt, field(text("TCNV"), {named("TCRV", 16), named("TCA0", 32), reserved(0x38 * 8 - 48), named("IOMB", 64),
                                   named("TAIL", 8)}));
    // A buffer whose bytes start like a Field and do not parse as one.
    put(dsdt, {0x11, 0x0a, 0x0a, 0x06, 0x5b, 0x81, 0x0b, 'U', '4', 'C', 'M'});
    put(dsdt, region({'\\', 'G', 'N', 'V', 'S'}, 0x00, dword(0x70038000), {0x0b, 0xed, 0x0a}));
    put(dsdt, field({'\\', 'G', 'N', 'V', 'S'},
                    {named("OSYS", 16), {0x01, 0x03, 0x00} /* AccessField */, reserved(0xa47 * 8 - 16), named("U4CM", 8),
                     named("CMSK", 8), named("U4SE", 8), named("WIDE", 128), named("ODD_", 3), named("AFTR", 5)}));
    put(dsdt, region(text("CMIO"), 0x01, {0x0a, 0x72}, {0x0a, 0x02}));
    put(dsdt, field(text("CMIO"), {named("IO72", 8), named("IO73", 8)}));
    // A region whose address is an expression (Add (TCNB, 0x10)).
    put(dsdt, region(text("CALC"), 0x00, {0x72, 'T', 'C', 'N', 'B', 0x0a, 0x10, 0x00}, {0x0a, 0x10}));
    put(dsdt, field(text("CALC"), {named("CAL0", 8)}));

    // A secondary table: the region's address is its own Name, the region one of the device's registers, named
    // with the two-segment prefix; the field list holds a bit after a reserved run.
    Bytes ssdt(36, 0x00);
    put(ssdt, name("ITNB", dword(0x70031000)));
    put(ssdt, region(text("ITNV"), 0x00, text("ITNB"), {0x0a, 0x40}));
    put(ssdt, field(text("ITNV"), {reserved(13 * 8), named("ITFP", 16), named("ITCT", 16)}));
    put(ssdt, region(text("IOMR"), 0x00, text("IOMB"), {0x0b, 0x00, 0x01}));
    put(ssdt, field({0x2e, 'P', 'C', '0', '0', 'I', 'O', 'M', 'R'}, {reserved(0x40 * 8), reserved(15), named("TD3C", 1),
                                                                    named("TACK", 1)}));
    const std::vector<Bytes> tables {ssdt, dsdt};

    // Fields at a constant region address: the reserved gap and the entries before it are counted.
    Answer a = ask(tables, "U4CM");
    CHECK(a.found && a.address == 0x70038000 + 0xa47 && a.bytes == 1);
    a = ask(tables, "CMSK");
    CHECK(a.found && a.address == 0x70038000 + 0xa48 && a.bytes == 1);
    a = ask(tables, "U4SE");
    CHECK(a.found && a.address == 0x70038000 + 0xa49 && a.bytes == 1);
    a = ask(tables, "OSYS");
    CHECK(a.found && a.address == 0x70038000 && a.bytes == 2);
    // A region at a Name: the field in one table, the Name in the same or in another.
    a = ask(tables, "IOMB");
    CHECK(a.found && a.address == 0x70042f98 + 0x38 && a.bytes == 8);
    a = ask(tables, "ITCT");
    CHECK(a.found && a.address == 0x70031000 + 15 && a.bytes == 2);
    a = ask({dsdt}, "ITCT");
    CHECK(!a.found);
    // The Field is found, and its place inside the region, where no address is given: a single bit, a field
    // off a byte boundary or wider than 8 bytes, a SystemIO region, a computed address, a region at a Name
    // that is itself a field (IOMR at IOMB), and a name no table has.
    Field f;
    CHECK(field(ssdt.data(), ssdt.size(), "TD3C", f) && f.bitOffset == 0x40 * 8 + 15 && f.bitWidth == 1 &&
          std::string(f.region) == "IOMR");
    CHECK(field(dsdt.data(), dsdt.size(), "IO73", f) && f.bitOffset == 8 && std::string(f.region) == "CMIO");
    for (const char *none : {"TD3C", "TACK", "WIDE", "ODD_", "AFTR", "IO72", "IO73", "CAL0", "XXXX", "GNVS", "TCNB"})
        CHECK(!ask(tables, none).found);
    // The Name of a region's address is read as a constant of any width.
    uint64_t value = 0;
    const Bytes names = [] {
        Bytes n = name("ONE_", {0x01});
        put(n, name("BYTE", {0x0a, 0x7f}));
        put(n, name("WORD", {0x0b, 0x34, 0x12}));
        put(n, name("QWRD", {0x0e, 1, 2, 3, 4, 5, 6, 7, 8}));
        put(n, name("TEXT", {0x0d, 'a', 0x00}));
        return n;
    }();
    CHECK(nameConstant(names.data(), names.size(), "ONE_", value) && value == 1);
    CHECK(nameConstant(names.data(), names.size(), "BYTE", value) && value == 0x7f);
    CHECK(nameConstant(names.data(), names.size(), "WORD", value) && value == 0x1234);
    CHECK(nameConstant(names.data(), names.size(), "QWRD", value) && value == 0x0807060504030201ull);
    CHECK(!nameConstant(names.data(), names.size(), "TEXT", value));

    // Every truncation of either table: the full answer or none, and no read past the bytes given (each prefix
    // is its own allocation, so the sanitizer sees one).
    const char *variables[] = {"U4CM", "U4SE", "IOMB", "ITFP", "ITCT", "TD3C"};
    for (unsigned which = 0; which < 2; ++which) {
        const Bytes &whole = which ? dsdt : ssdt;
        for (size_t length = 0; length < whole.size(); ++length) {
            const Bytes cut(whole.begin(), whole.begin() + length);
            for (const char *variable : variables) {
                const Answer full = ask(tables, variable);
                const Answer part = ask(which ? std::vector<Bytes> {ssdt, cut} : std::vector<Bytes> {cut, dsdt}, variable);
                CHECK(!part.found || (full.found && part.address == full.address && part.bytes == full.bytes));
            }
        }
    }
    std::printf("AmlFieldTests: %u checks\n", checks);
    return 0;
}
