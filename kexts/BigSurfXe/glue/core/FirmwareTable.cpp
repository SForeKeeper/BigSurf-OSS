// SPDX-License-Identifier: MIT
#include "FirmwareTable.hpp"

namespace bsxe {

namespace {

// Compares `name` with `canonical` transformed by LinuxKPI fallback `form`:
// 0 exact, 1 basename, 2 '/'→'_', 3 '/','.'→'_', 4 '/','.','-'→'_'.
bool matchesForm(const char *canonical, const char *name, int form) {
    const char *c = canonical;
    if (form == 1) {
        const char *slash = nullptr;
        for (const char *p = canonical; *p; ++p)
            if (*p == '/') slash = p;
        if (!slash || !slash[1]) return false;  // LinuxKPI skips step 2 when there is no distinct basename
        c = slash + 1;
    }
    for (;; ++c, ++name) {
        char x = *c;
        if (form >= 2 && x == '/') x = '_';
        if (form >= 3 && x == '.') x = '_';
        if (form >= 4 && x == '-') x = '_';
        if (x != *name) return false;
        if (!x) return true;
    }
}

}  // namespace

const FirmwareEntry *firmwareLookup(const FirmwareEntry *table, size_t count, const char *name) {
    if (!table || !name || !name[0]) return nullptr;
    if (strLen(name, kFirmwareNameMax) >= kFirmwareNameMax) return nullptr;
    for (int form = 0; form <= 4; ++form)
        for (size_t i = 0; i < count; ++i)
            if (table[i].name && matchesForm(table[i].name, name, form)) return &table[i];
    return nullptr;
}

bool firmwareVerify(const FirmwareEntry &e) {
    if (!e.data && e.size) return false;
    uint8_t d[kSha256Bytes];
    sha256(e.data, e.size, d);
    return byteEq(d, e.sha256, kSha256Bytes);
}

}  // namespace bsxe
