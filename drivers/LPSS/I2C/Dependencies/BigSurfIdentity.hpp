#ifndef BIGSURF_IDENTITY_HPP
#define BIGSURF_IDENTITY_HPP
#include <string.h>
inline bool bigSurfValidACPIPath(const char* p) {
    if (!p || *p++ != '\\' || !*p) return false;
    while (*p) {
        unsigned length = 0;
        while (*p && *p != '.') {
            char c = *p++;
            if (length == 4 || !(c == '_' || (c >= 'A' && c <= 'Z') || (length && c >= '0' && c <= '9'))) return false;
            ++length;
        }
        if (!length) return false;
        if (!*p) return true;
        if (*p++ != '.' || !*p) return false;
    }
    return false;
}
// Strip ASL NameSeg padding, matching the GPIO provider's namespace spelling.
inline bool bigSurfCanonicalACPIPath(const char* source, char* output, unsigned capacity) {
    if (!output || !capacity || !bigSurfValidACPIPath(source)) return false;
    unsigned used = 0;
    if (capacity < 2) return false;
    output[used++] = *source++;
    while (*source) {
        const char* segment = source;
        while (*source && *source != '.') ++source;
        unsigned length = static_cast<unsigned>(source - segment);
        while (length > 1 && segment[length - 1] == '_') --length;
        if (length >= capacity - used) return false;
        for (unsigned i = 0; i < length; ++i) output[used++] = segment[i];
        if (*source) {
            if (used + 1 >= capacity) return false;
            output[used++] = *source++;
        }
    }
    output[used] = 0;
    return true;
}
inline bool bigSurfMatchesSource(const char* required, const char* published) {
    char left[128], right[128];
    return bigSurfCanonicalACPIPath(required, left, sizeof(left)) &&
        bigSurfCanonicalACPIPath(published, right, sizeof(right)) && !strcmp(left, right);
}
#endif
