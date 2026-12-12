// SPDX-License-Identifier: GPL-2.0-or-later
// Intel package hardware feedback. BigSurfPower owns one wired table and polls it on its
// engine tick. The peer link carries raw capability bytes and the zero-performance CPU mask.
#pragma once
#include "Link.hpp"
#include "Policy.hpp"

namespace bsp { namespace hfi {
constexpr uint32_t Pointer = 0x17d0, Config = 0x17d1, Status = 0x1b1, Interrupt = 0x1b2;
constexpr uint64_t Updated = 1u << 26, Notify = 1u << 25;
constexpr unsigned CPUs = sizeof(Link::hfiPerf), PageBytes = 4096;

struct Layout {
    unsigned bytes {};
    unsigned offset[CPUs] {};
    bool efficiency {};
    uint64_t ack {};
};

// Linux hfi_parse_features and init_hfi_cpu_index. With one or two defined columns both
// the change header and each row round to eight bytes. CPUID supplies a signed row index,
// independent of XNU's cpu_number. The link can address logical CPUs 0 through 7.
inline bool layout(const CPU *cpu, Layout &out) {
    const uint32_t flags = cpu[0].hfiLeaf;
    out.bytes = (1 + ((flags >> 8) & 15)) * PageBytes;
    out.efficiency = flags & 2;
    // thermal_intr_init_pkg_clear_mask: RW0C log bits get ones even if they were clear
    // at the read. A thermal event arriving between RDMSR and WRMSR must survive.
    out.ack = (cpu[0].features & (1u << 6) ? 0xaaaU : 0) |
              (cpu[0].features & (1u << 24) ? 1u << 25 : 0);
    for (unsigned i = 0; i < CPUs; ++i) {
        const CPU &c = cpu[i];
        if (!c.seen || !(c.features & (1u << 19)) || !(c.hfiLeaf & 1)) return false;
        const int row = int16_t(c.hfiLeaf >> 16);
        if (row < 0 || unsigned(row) >= (out.bytes - 16) / 8) return false;
        out.offset[i] = 16 + unsigned(row) * 8;
    }
    return true;
}

enum class Event { Idle, Duplicate, Changed, AckFault };
struct Feedback {
    bool initialized {};
    uint64_t timestamp {}, updates {}, acks {}, ackFaults {}, parkedUpdates {};
};

// On the sole polling thread, status is the engine's existing package thermal read.
// intel_hfi_process_event: hardware freezes the table until the RW0C acknowledgement,
// including on duplicate timestamps. Copy only the fields consumed by this package.
template<class IO>
inline Event poll(const Layout &layout, Feedback &f, Link &link, const volatile uint8_t *table,
                 uint64_t status, IO &io) {
    if (!(status & Updated)) return Event::Idle;
    const uint64_t timestamp = *reinterpret_cast<const volatile uint64_t *>(table);
    const bool changed = timestamp != f.timestamp || !f.initialized;
    f.initialized = true;
    uint8_t perf[CPUs], eff[CPUs], mask = 0;
    if (changed) {
        for (unsigned i = 0; i < CPUs; ++i) {
            const volatile uint8_t *row = table + layout.offset[i];
            perf[i] = row[0];
            eff[i] = layout.efficiency ? row[1] : 0;
            if (!perf[i]) mask |= uint8_t(1u << i);
        }
    }
    if (!io.write(Status, layout.ack)) {
        ++f.ackFaults;
        __atomic_store_n(&link.hfiUnusable, uint8_t(0), __ATOMIC_RELEASE);
        return Event::AckFault;
    }
    ++f.acks;
    if (!changed) return Event::Duplicate;
    for (unsigned i = 0; i < CPUs; ++i) {
        __atomic_store_n(&link.hfiPerf[i], perf[i], __ATOMIC_RELAXED);
        __atomic_store_n(&link.hfiEff[i], eff[i], __ATOMIC_RELAXED);
    }
    __atomic_store_n(&link.hfiUnusable, mask, __ATOMIC_RELEASE);
    f.timestamp = timestamp;
    ++f.updates;
    if (mask) ++f.parkedUpdates;
    return Event::Changed;
}

// Called on CPU 0 after the buffer has been wired. Intel HFI can retain its first
// physical pointer across disable. Refuse a foreign table or enhanced/interrupt
// mode, since polling its events would consume another thermal client's updates.
struct Registers {
    uint64_t ptr {}, config {}, intr {};
    bool programmed {}, enabledByUs {};
};
template<class IO>
inline const char *enable(IO &io, uint64_t phys, Registers &r, uint64_t ack) {
    const uint64_t expected = phys | 1;
    if (!io.read(Pointer, r.ptr) || !io.read(Config, r.config) || !io.read(Interrupt, r.intr))
        return "msr_read_failed";
    if ((r.ptr && r.ptr != expected) || (r.config & 3) || (r.intr & Notify)) return "in_use";
    // A sticky event from an earlier epoch must never qualify as initialization.
    uint64_t status;
    if (!io.read(Status, status)) return "msr_read_failed";
    if ((status & Updated) && !io.write(Status, ack)) return "ack_failed";
    const uint64_t config = r.config | 1;
    if (!io.write(Pointer, expected)) return "msr_write_failed";
    r.programmed = true;
    if (!io.write(Config, config)) return "msr_write_failed";
    r.enabledByUs = true;
    if (!io.read(Pointer, r.ptr) || !io.read(Config, r.config) ||
        r.ptr != expected || r.config != config) return "readback_failed";
    return "active";
}

// The sleepable owner holds the engine lock. Intel SDM vol. 3B, Hardware Feedback
// Interface Configuration, requires the first notification before clearing enable.
// Allow the five-second initialization window if sleep precedes the first tick.
// After clearing enable use the 2 ms budget from Linux hfi_disable. A timeout or a
// racing table update keeps the pages wired and disqualifies this epoch from resume.
template<class IO, class Sleep, class Delay>
inline bool disable(IO &io, Registers &r, Feedback &f, uint64_t ack,
                    const volatile uint64_t *table, Sleep sleepMS, Delay delayUS) {
    if (!r.enabledByUs) return true;
    uint64_t status = 0;
    bool sampled = io.read(Status, status);
    if (!f.initialized) {
        for (unsigned ms = 0; sampled && !(status & Updated) && ms < 5000; ++ms) {
            sleepMS();
            sampled = io.read(Status, status);
        }
        if (!sampled || !(status & Updated)) return false;
        f.initialized = true;
    }
    // Hardware freezes a pending table until acknowledged. If another update wins
    // the interval between the acknowledgement and WRMSR, its timestamp distinguishes
    // it from a disable completion, which does not write a new capability table.
    uint64_t last = f.timestamp;
    bool drained = sampled;
    if (sampled && (status & Updated)) {
        last = *table;
        drained = io.write(Status, ack);
    }
    if (!io.read(Config, r.config) || !io.write(Config, r.config & ~uint64_t(1))) return false;
    if (!io.read(Config, r.config) || (r.config & 1)) return false;
    r.enabledByUs = false;
    for (unsigned us = 0; us < 2000; ++us) {
        if (!io.read(Status, status)) return false;
        if (status & Updated) {
            const bool same = *table == last;
            return io.write(Status, ack) && drained && same;
        }
        delayUS();
    }
    return false;
}
} }
