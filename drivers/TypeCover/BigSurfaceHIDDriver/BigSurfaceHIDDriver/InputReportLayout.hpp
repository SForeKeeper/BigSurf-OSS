#ifndef TYPECOVER_INPUT_REPORT_LAYOUT_HPP
#define TYPECOVER_INPUT_REPORT_LAYOUT_HPP

#include <stddef.h>
#include <stdint.h>

namespace TypeCover {
// The descriptor, rather than a fixed transport buffer, defines accepted input.
// Limits bound kernel allocations and reject arithmetic overflow/malformed items.
struct InputReportLayout {
    static constexpr size_t MaxReportBytes = 4096;
    uint32_t bits[256] {};
    bool numbered {false};

    size_t reportBytes(unsigned id) const {
        return bits[id] ? (bits[id] + 7) / 8 + (numbered ? 1 : 0) : 0;
    }
    size_t capacity() const {
        size_t result = 0;
        for (unsigned id = 0; id < 256; ++id)
            if (reportBytes(id) > result) result = reportBytes(id);
        return result;
    }
    bool accepts(const uint8_t* data, size_t length) const {
        if (!data || !length) return false;
        unsigned id = numbered ? data[0] : 0;
        return reportBytes(id) == length;
    }
    bool parse(const uint8_t* data, size_t length, bool requireInput = true) {
        if (!data || !length) return false;
        bool controlReport = false;
        for (unsigned id = 0; id < 256; ++id) bits[id] = 0;
        numbered = false;
        struct Globals { uint32_t size, count, id; } state {0, 0, 0}, stack[8];
        unsigned depth = 0;
        for (size_t offset = 0; offset < length;) {
            uint8_t prefix = data[offset++];
            if (prefix == 0xfe) {
                if (length - offset < 2) return false;
                size_t bytes = data[offset];
                offset += 2;
                if (bytes > length - offset) return false;
                offset += bytes;
                continue;
            }
            unsigned bytes = prefix & 3;
            if (bytes == 3) bytes = 4;
            if (bytes > length - offset) return false;
            uint32_t value = 0;
            for (unsigned i = 0; i < bytes; ++i)
                value |= uint32_t(data[offset++]) << (8 * i);
            unsigned type = (prefix >> 2) & 3, tag = prefix >> 4;
            if (type == 1) {
                switch (tag) {
                    case 7: state.size = value; break;
                    case 8:
                        if (!value || value > 255) return false;
                        state.id = value; numbered = true; break;
                    case 9: state.count = value; break;
                    case 10:
                        if (depth == 8) return false;
                        stack[depth++] = state; break;
                    case 11:
                        if (!depth) return false;
                        state = stack[--depth]; break;
                    default: break;
                }
            } else if (type == 0 && (tag == 8 || (!requireInput && (tag == 9 || tag == 11)))) {
                if (!state.size || !state.count || state.size > MaxReportBytes * 8 ||
                    state.count > MaxReportBytes * 8 / state.size) return false;
                if (tag != 8) { controlReport = true; continue; }
                uint32_t added = state.size * state.count;
                if (bits[state.id] > MaxReportBytes * 8 - added) return false;
                bits[state.id] += added;
            }
        }
        if (depth || (numbered && bits[0])) return false;
        return (capacity() || (!requireInput && controlReport)) && capacity() <= MaxReportBytes;
    }
};

// Linux drivers/hid/hid-multitouch.c:mt_feature_mapping: when the Contact
// Count Maximum feature value is zero (or unreadable, as on the Type Cover),
// use the field's logical maximum if it is at most MT_MAX_MAXCONTACT (250),
// else MT_DEFAULT_MAXCONTACT (10).
static inline uint8_t resolveContactCountMaximum(uint8_t featureMax, uint32_t logicalMax) {
    if (featureMax) return featureMax;
    if (logicalMax >= 1 && logicalMax <= 250) return static_cast<uint8_t>(logicalMax);
    return 10;
}
static inline int wrapperCount(uint8_t contactMax, unsigned fingerCount) {
    return fingerCount ? static_cast<int>((contactMax + fingerCount - 1) / fingerCount) : 0;
}

// Linux drivers/hid/hid-multitouch.c:mt_touch_report updates expected contacts
// on non-zero contact_count, or resets to zero at the start of a new frame
// (currentReport == 1) while preserving continuation packets (currentReport > 1).
static inline void updateMultitouchPacketCounter(uint8_t reportedContacts,
                                                 uint8_t fingerCount,
                                                 uint8_t wrapperCount,
                                                 uint8_t &currentContactCount,
                                                 uint8_t &reportCount,
                                                 uint8_t &currentReport) {
    if (reportedContacts != 0) {
        currentContactCount = reportedContacts;
        uint8_t reports = fingerCount ? static_cast<uint8_t>((reportedContacts + fingerCount - 1) / fingerCount) : 1;
        if (!reports) reports = 1;
        if (wrapperCount && reports > wrapperCount) reports = wrapperCount;
        reportCount = reports;
        currentReport = 1;
    } else if (currentReport <= 1) {
        currentContactCount = 0;
        reportCount = 1;
        currentReport = 1;
    }
}

// Linux drivers/hid/hid-multitouch.c:1343-1356: a packet with
// reportedContacts == 0 at the start of a new frame (currentReport == 1)
// that carries the same Scan Time as the just-completed frame is an orphan
// continuation packet from a scan whose contact count dropped, not a
// 0-contact sentinel lift frame.
static inline bool isSameScanZeroContactContinuation(uint8_t reportedContacts,
                                                     uint8_t currentReport,
                                                     bool hasScan,
                                                     uint32_t scan,
                                                     bool hasPrevScan,
                                                     uint32_t prevScan) {
    return reportedContacts == 0 && currentReport <= 1 && hasScan && hasPrevScan && scan == prevScan;
}
}
#endif
