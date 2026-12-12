// Hop-zero TB_CFG transport. The NHI work loop owns the request, its deadline
// and both rings. No caller waits on the loop that delivers the reply.
#pragma once
#include "wire/nhi_regs.h"
#include "wire/tb_msgs.h"
#include "wire/tb_regs.h"
#include <stddef.h>

namespace bstb { namespace native {
using namespace wire;
constexpr unsigned Slots = 10;
constexpr unsigned TimeoutMs = 100; // tb.c:TB_TIMEOUT

// One prepared, cache-coherent device address range. The CPU and NHI use the
// same byte offsets within it, even when the PCI mapper translates its base.
struct alignas(256) Pool {
    ring_desc tx[Slots], rx[Slots];
    alignas(256) uint8_t txFrame[Slots][TB_FRAME_SIZE], rxFrame[Slots][TB_FRAME_SIZE];
};

inline uint32_t crc32c(const uint8_t *p, unsigned n) {
    uint32_t crc = ~0U;
    while (n--) {
        crc ^= *p++;
        for (unsigned bit = 0; bit != 8; ++bit)
            crc = (crc >> 1) ^ (0x82f63b78U & (0U - (crc & 1)));
    }
    return ~crc; // ctl.c:tb_crc operates on big-endian wire bytes
}
inline uint32_t word(const uint8_t *p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
inline void put(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}
inline bool notification(unsigned code) {
    switch (code) {
    case TB_CFG_ERROR_LINK_ERROR: case TB_CFG_ERROR_HEC_ERROR_DETECTED:
    case TB_CFG_ERROR_FLOW_CONTROL_ERROR: case TB_CFG_ERROR_DP_BW:
    case TB_CFG_ERROR_ROP_CMPLT: case TB_CFG_ERROR_POP_CMPLT:
    case TB_CFG_ERROR_PCIE_WAKE: case TB_CFG_ERROR_DP_CON_CHANGE:
    case TB_CFG_ERROR_DPTX_DISCOVERY: case TB_CFG_ERROR_LINK_RECOVERY:
    case TB_CFG_ERROR_ASYM_LINK: return true;
    default: return false;
    }
}

// Plug events are acknowledged immediately, even if the receiving router's
// adapters have not been enumerated. Keep falling edges independently of
// the coalesced last plug state so an unplug/replug cannot hide a DP drop.
struct BootUnplugs {
    struct Entry { uint64_t route; unsigned port, count, lastChange; };
    Entry entries[32] {};
    unsigned used {};
    bool armed {}, overflow {};

    void record(uint64_t route, unsigned port, unsigned change = 0) {
        if (!armed) return;
        for (unsigned i = 0; i < used; ++i) {
            if (entries[i].route == route && entries[i].port == port) {
                ++entries[i].count;
                entries[i].lastChange = change;
                return;
            }
        }
        if (used == sizeof(entries) / sizeof(*entries)) overflow = true;
        else entries[used++] = {route, port, 1, change};
    }
};

// RX and TX run under the same gate. A sequence identifies an ACK even when
// the TX ring was full at receipt. The worker consumes a range only after its
// topology commits. A history gap requires passive rediscovery.
struct PlugEvents {
    static constexpr unsigned Capacity = 64;
    struct Edge {
        uint64_t route;
        unsigned port, attachment;
        bool unplug, queued, completed;
    } entries[Capacity] {};
    uint64_t count {}, completions {};

    const Edge &at(uint64_t seq) const { return entries[(seq - 1) % Capacity]; }
    uint64_t oldest() const { return count < Capacity ? 1 : count - Capacity + 1; }
    uint64_t record(uint64_t route, unsigned port, bool unplug, unsigned attachment) {
        ++count;
        entries[(count - 1) % Capacity] = {route, port, attachment, unplug, false, false};
        return count;
    }
    void queued(uint64_t seq, bool ok) { entries[(seq - 1) % Capacity].queued = ok; }
    void complete(uint64_t seq) {
        ++completions;
        if (seq >= oldest()) entries[(seq - 1) % Capacity].completed = true;
    }
};

enum class Result { Idle, Waiting, Complete, Timeout, BadReply, RouterError, TxFull };
struct Control {
    Pool *pool {};
    uint64_t deviceBase {};
    unsigned hops {}, txHead {}, txTail {}, rxHead {}, rxTail {};
    bool running {}, dmaLive {}, msix {};
    Result result = Result::Idle;
    unsigned seq {}, error {}, port {}, matchedSlot {}, matchedLength {}, matchedFlags {};
    uint32_t txDone {}, rxDone {}, badCrc {}, timeouts {}, events {}, overflow {};
    uint64_t changedPorts {}, unpluggedPorts {}, notifications {};
    // Store request data across timeouts; one outstanding operation matches
    // ctl.c's serialized synchronous interface without sleeping on our loop.
    static constexpr unsigned MaxWords = TB_MAX_CONFIG_RW_LENGTH;
    static_assert(16 + MaxWords * 4 == TB_FRAME_SIZE, "maximum TB_CFG read fits one raw frame");
    uint32_t payload[MaxWords] {};
    tb_cfg_address address {};
    uint64_t requestRoute {}, errorRoute {};
    uint32_t attachmentChanges {}, requestEpoch {}, unclassifiedWrites {};
    PlugEvents plugs {};
    BootUnplugs bootUnplugs {}, departures {}, bandwidthEvents {};
    tb_cfg_pkg_type operation = TB_CFG_PKG_READ;
    bool rootRead {}, requestTxDone {}, retryRequest {};
    // ring_write_descriptors queues frames independently of RX reposting.
    // Only overflow uses heap storage. The gate owns it until posting or stop.
    struct Pending {
        Pending *next;
        tb_cfg_pkg_type type;
        unsigned count;
        uint32_t words[3 + MaxWords];
        unsigned serial;
        uint64_t event;
    };
    uint64_t slotEvent[Slots] {}, deferredPlug {};
    Pending *first {}, *last {};
    unsigned requestSerial {}, slotSerial[Slots] {}, queueFailures {};
    uint32_t generation {}, reads {}, writes {}, nonRootTx {};
    uint32_t rootWords[5] {};
    tb_regs_switch_header root {};

    bool rootReady() const { return running && rootRead && result == Result::Complete && requestTxDone; }
    bool txIdle() const { return txHead == txTail && !first && !deferredPlug; }
    bool failedRead() const {
        return running && result != Result::Waiting && result != Result::Complete;
    }

    // nhi.c:ring_interrupt_active. Intel's MSI-X tables receive a device-local
    // vector, even when IOKit has assigned a different provider source index.
    template<class IO> void mask(IO &io, unsigned index, bool enable) {
        unsigned reg = REG_RING_INTERRUPT_BASE + 4 * (index / 32);
        uint32_t bit = 1U << (index % 32);
        uint32_t value = io.read(reg);
        io.write(reg, enable ? value | bit : value & ~bit);
    }
    template<class IO> void vector(IO &io, unsigned index, unsigned tableIndex, bool enabling = true) {
        unsigned reg = REG_INT_VEC_ALLOC_BASE + 4 * (index / REG_INT_VEC_ALLOC_REGS);
        unsigned shift = (index % REG_INT_VEC_ALLOC_REGS) * REG_INT_VEC_ALLOC_BITS;
        io.write(reg, (io.read(reg) & ~(REG_INT_VEC_ALLOC_MASK << shift)) | (tableIndex << shift));
        if (enabling) io.write(REG_INT_THROTTLING_RATE + tableIndex * 4, 0); // tb_ring_alloc's default interval
    }
    template<class IO> bool disable(IO &io, bool tx) {
        unsigned options = tx ? REG_TX_OPTIONS_BASE : REG_RX_OPTIONS_BASE;
        unsigned base = tx ? REG_TX_RING_BASE : REG_RX_RING_BASE;
        mask(io, tx ? 0 : hops, false);
        if (msix) vector(io, tx ? 0 : hops, 0, false);
        io.write(options, 0);
        if (io.read(options) & RING_FLAG_ENABLE) return false; // flush disable before replacing the IOVA
        for (unsigned offset = 0; offset < 16; offset += 4) io.write(base + offset, 0);
        return true;
    }
    template<class IO> void postRx(IO &io) {
        auto &d = pool->rx[rxHead];
        d = {};
        d.phys = deviceBase + offsetof(Pool, rxFrame) + TB_FRAME_SIZE * rxHead;
        d.flags = static_cast<ring_desc_flags>(RING_DESC_POSTED | RING_DESC_INTERRUPT);
        rxHead = (rxHead + 1) % Slots;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        io.write(REG_RX_RING_BASE + 8, rxHead);
    }

    // IOPCIFamily can enable bus mastering during source allocation. Stage
    // one cannot service data rings, or resume any firmware-paused engine.
    template<class IO> bool canIsolate(IO &io, bool master) {
        uint32_t caps = io.read(REG_CAPS);
        hops = caps & 0x3ff;
        if (caps == ~0U || !hops) return false;
        for (unsigned hop = master ? 1U : 0U; hop < hops; ++hop)
            if ((io.read(REG_TX_OPTIONS_BASE + 32 * hop) |
                 io.read(REG_RX_OPTIONS_BASE + 32 * hop)) & RING_FLAG_ENABLE) return false;
        return true;
    }
    // nhi_disable_interrupts masks all TX/RX bits and clears all three
    // read-to-clear banks before any host source can dispatch inherited work.
    template<class IO> void isolate(IO &io, uint32_t *saved = nullptr) {
        for (unsigned i = 0; i < (2 * hops + 31) / 32; ++i) {
            unsigned reg = REG_RING_INTERRUPT_BASE + 4 * i;
            if (saved) saved[i] = io.read(reg);
            io.write(reg, 0);
        }
        (void)drainNotify(io);
    }

    // Called with ownership and D0 established, before admitting requests.
    // Quiesce inherited hop zero, install TX then RX, and leave the spare slot
    // required by nhi.c:ring_full. No fabric register participates in reset.
    template<class IO> bool start(IO &io) {
        uint32_t caps = io.read(REG_CAPS);
        hops = caps & 0x3ff;
        if (caps == ~0U || !hops) return false;
        for (unsigned ring = 0; ring < 2; ++ring) {
            bool tx = ring == 0;
            unsigned options = tx ? REG_TX_OPTIONS_BASE : REG_RX_OPTIONS_BASE;
            if (io.read(options) & RING_FLAG_ENABLE) {
                if (!disable(io, tx)) return false;
            }
        }
        txHead = txTail = rxHead = rxTail = 0;
        isolate(io);
        __builtin_memset(pool, 0, sizeof(*pool));
        unsigned misc = io.read(REG_DMA_MISC);
        io.write(REG_DMA_MISC, msix ? misc | REG_DMA_MISC_INT_AUTO_CLEAR : misc & ~REG_DMA_MISC_INT_AUTO_CLEAR);
        for (unsigned ring = 0; ring < 2; ++ring) {
            bool tx = ring == 0;
            unsigned base = tx ? REG_TX_RING_BASE : REG_RX_RING_BASE;
            unsigned options = tx ? REG_TX_OPTIONS_BASE : REG_RX_OPTIONS_BASE;
            uint64_t addr = deviceBase + (tx ? offsetof(Pool, tx) : offsetof(Pool, rx));
            io.write(base, uint32_t(addr));
            io.write(base + 4, uint32_t(addr >> 32));
            io.write(base + 8, 0);
            io.write(base + 12, Slots | (tx ? 0 : TB_FRAME_SIZE << 16));
            io.write(options + 4, tx ? 0 : ~0U);
            io.write(options, RING_FLAG_ENABLE | RING_FLAG_RAW);
            if (msix) vector(io, tx ? 0 : hops, tx ? 0 : 1);
            mask(io, tx ? 0 : hops, true);
        }
        for (unsigned i = 1; i < Slots; ++i) postRx(io);
        ++generation;
        dmaLive = running = true;
        return true;
    }

    // Called under the gate before D3 or unmapping. All asynchronous consumers
    // use the same gate and see running=false after the hardware stops.
    template<class IO> bool stop(IO &io) {
        retire(io);
        if (!dmaLive) return true;
        if (io.read(REG_CAPS) == ~0U) return false;
        bool rxStopped = disable(io, false);
        bool txStopped = disable(io, true);
        if (!rxStopped || !txStopped) return false;
        (void)io.read(REG_TX_RING_BASE);
        dmaLive = false;
        return true;
    }

    // The gate holds off interrupt delivery, but DMA can finish an RX
    // descriptor up to the RX-disable readback. Sample after that fence.
    template<class IO> bool stopForStandby(IO &io, bool &rxLost) {
        if (!stop(io)) return false;
        const unsigned oldOverflow = overflow;
        (void)drainNotify(io);
        rxLost = completed(pool->rx[rxTail]) || overflow != oldOverflow;
        if (rxLost) {
            ++attachmentChanges;
            departures.overflow = true;
        }
        return true;
    }
    // Detach holds the PCI provider until the ring readbacks or a PCIe
    // transaction fence retires its DMA. A confirmed removed device cannot
    // issue a new fetch. A transiently unreadable BAR alone cannot retire it.
    template<class IO, class Pci, class PendingReads>
    bool stopForRemoval(IO &io, Pci &pci, PendingReads transactionsPending, bool &fenced) {
        if (dmaLive && pci.isInactive() && pci.configRead16(0) == 0xffff) {
            retire(io);
        } else {
            if (stop(io)) return true;
            pci.setBusMasterEnable(false);
            if ((pci.configRead16(4) & 4) || transactionsPending()) return false;
        }
        fenced = true;
        dmaLive = false;
        return true;
    }
    template<class IO> void retire(IO &io) {
        running = false;
        result = Result::Idle;
        deferredPlug = 0;
        while (first) {
            Pending *item = first;
            first = item->next;
            io.freeFrame(item);
        }
        last = nullptr;
    }

    template<class IO> void postTx(IO &io, tb_cfg_pkg_type type, const uint32_t *words,
                                    unsigned count, unsigned serial, uint64_t event) {
        unsigned next = (txHead + 1) % Slots;
        slotSerial[txHead] = serial;
        slotEvent[txHead] = event;
        if ((words[0] & 0x3fffffU) || words[1]) ++nonRootTx;
        if (type == TB_CFG_PKG_READ) ++reads;
        if (type == TB_CFG_PKG_WRITE) ++writes;
        auto *p = pool->txFrame[txHead];
        for (unsigned i = 0; i < count; ++i) put(p + 4 * i, words[i]);
        put(p + 4 * count, crc32c(p, 4 * count));
        auto &d = pool->tx[txHead];
        d = {};
        d.phys = deviceBase + offsetof(Pool, txFrame) + TB_FRAME_SIZE * txHead;
        d.length = 4 * (count + 1);
        d.sof = d.eof = type;
        d.flags = static_cast<ring_desc_flags>(RING_DESC_POSTED | RING_DESC_INTERRUPT);
        txHead = next;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        io.write(REG_TX_RING_BASE + 8, next << 16);
    }
    template<class IO> bool send(IO &io, tb_cfg_pkg_type type, const uint32_t *words,
                                 unsigned count, unsigned serial = 0, uint64_t event = 0) {
        // Only config transactions and event acknowledgments belong on this
        // channel. tb_cfg_reset uses a distinct package that drops boot paths.
        if (type != TB_CFG_PKG_READ && type != TB_CFG_PKG_WRITE &&
            type != TB_CFG_PKG_ERROR && type != TB_CFG_PKG_NOTIFY_ACK) return false;
        if (!first && (txHead + 1) % Slots != txTail) {
            postTx(io, type, words, count, serial, event);
            return true;
        }
        Pending *item = io.allocateFrame();
        if (!item) { ++queueFailures; return false; }
        item->next = nullptr;
        item->type = type;
        item->count = count;
        item->serial = serial;
        item->event = event;
        __builtin_memcpy(item->words, words, count * sizeof(uint32_t));
        if (last) last->next = item;
        else first = item;
        last = item;
        return true;
    }

    // tb_cfg_read_raw and tb_cfg_write_raw serialize one outstanding
    // address. Reply storage belongs to the channel until the next begin().
    template<class IO> bool begin(IO &io, tb_cfg_space space, unsigned configPort, unsigned offset,
                                  unsigned length, const uint32_t *writeData = nullptr, uint64_t route = 0,
                                  bool inventoryWrite = false, bool retry = true) {
        // A parked plug ACK can hold more topology changes behind it in RX.
        // Leave config admission closed until those frames can be drained.
        if (!running || deferredPlug || result == Result::Waiting || !length || length > MaxWords ||
            offset > 0x1fff || configPort > 63 || (route >> 54)) return false;
        if (writeData && !inventoryWrite) ++unclassifiedWrites;
        requestEpoch = attachmentChanges;
        retryRequest = retry;
        requestRoute = route;
        address = {};
        address.space = space;
        address.port = configPort;
        address.offset = offset;
        address.length = length;
        operation = writeData ? TB_CFG_PKG_WRITE : TB_CFG_PKG_READ;
        if (writeData) __builtin_memcpy(payload, writeData, length * 4);
        rootRead = !route && !writeData && space == TB_CFG_SWITCH && !configPort && !offset && length == 5;
        seq = 0;
        transmitRequest(io);
        return result == Result::Waiting;
    }
    template<class IO> void transmitRequest(IO &io) {
        address.seq = seq;
        uint32_t words[3 + MaxWords] {};
        words[0] = uint32_t(requestRoute >> 32);
        words[1] = uint32_t(requestRoute);
        __builtin_memcpy(words + 2, &address, sizeof(address));
        unsigned n = 3;
        if (operation == TB_CFG_PKG_WRITE) {
            __builtin_memcpy(words + 3, payload, address.length * 4);
            n += address.length;
        }
        if (!++requestSerial) ++requestSerial;
        requestTxDone = false;
        result = send(io, operation, words, n, requestSerial) ? Result::Waiting : Result::TxFull;
    }
    template<class IO> void deadline(IO &io) {
        if (result != Result::Waiting) return;
        ++timeouts;
        // Replaying a router doorbell can execute the operation twice. An
        // ordinary write retry after unplug can reach a replacement router.
        if (!retryRequest || seq == 3 || (operation == TB_CFG_PKG_WRITE && requestEpoch != attachmentChanges))
            result = Result::Timeout;
        else { ++seq; transmitRequest(io); }
    }

    template<class IO> bool ackPlug(IO &io, uint64_t sequence) {
        const auto &edge = plugs.at(sequence);
        const unsigned group = edge.unplug ? TB_CFG_ERROR_PG_HOT_UNPLUG : TB_CFG_ERROR_PG_HOT_PLUG;
        const uint32_t ack[] = {uint32_t(edge.route >> 32), uint32_t(edge.route),
                                group << 30 | edge.port << 8 | TB_CFG_ERROR_ACK_PLUG_EVENT};
        if (!send(io, TB_CFG_PKG_ERROR, ack, 3, 0, sequence)) return false;
        plugs.queued(sequence, true);
        return true;
    }

    template<class IO> void receive(IO &io, unsigned slot, const ring_desc &d) {
        const uint8_t *p = pool->rxFrame[slot];
        unsigned len = d.length;
        if (len < 12 || len > TB_FRAME_SIZE || (len & 3)) return;
        len -= 4;
        if (crc32c(p, len) != word(p + len)) { ++badCrc; return; }
        const uint32_t high = word(p) & 0x3fffffU;
        const uint64_t route = (uint64_t(high) << 32) | word(p + 4);
        if (len < 12) return;
        uint32_t field = word(p + 8);
        unsigned type = d.eof;
        if (type == TB_CFG_PKG_EVENT || (type == TB_CFG_PKG_ERROR && notification(field & 255))) {
            if (len != 12) return;
            unsigned code = field & 255;
            // tb_handle_notification acknowledges only protocol notifications.
            // Link, HEC and operation-completion events are consumed locally.
            if (type == TB_CFG_PKG_ERROR && code != TB_CFG_ERROR_PCIE_WAKE &&
                code != TB_CFG_ERROR_DP_CON_CHANGE && code != TB_CFG_ERROR_DPTX_DISCOVERY &&
                code != TB_CFG_ERROR_DP_BW) {
                notifications |= 1ULL << code;
                ++events;
                return;
            }
            ++events;
            if (type == TB_CFG_PKG_EVENT) {
                const auto event = plugs.record(route, field & 63, field >> 31, attachmentChanges + 1);
                // tb_cfg_ack_plug sends once per frame. If TX and the allocator
                // are both full, keep this ACK in the journal until TX advances.
                // The edge invalidates config writes even while its ACK waits.
                if (!ackPlug(io, event)) deferredPlug = event;
                // Coalesce acknowledged changes by root adapter for a later
                // topology scan. Only the last state per adapter is actionable.
                if (field >> 31) {
                    bootUnplugs.record(route, field & 63);
                    departures.record(route, field & 63, attachmentChanges + 1);
                }
                ++attachmentChanges;
                if (route) return;
                uint64_t bit = 1ULL << (field & 63);
                changedPorts |= bit;
                if (field >> 31) unpluggedPorts |= bit;
                else unpluggedPorts &= ~bit;
            } else {
                const uint32_t ack[] = {high, uint32_t(route)};
                if (code == TB_CFG_ERROR_DP_BW) {
                    bandwidthEvents.record(route, (field >> 8) & 63);
                    ++attachmentChanges;
                }
                send(io, TB_CFG_PKG_NOTIFY_ACK, ack, 2);
                notifications |= 1ULL << (field & 255);
            }
            return;
        }
        if (result != Result::Waiting) return;
        bool failed = type == TB_CFG_PKG_ERROR;
        if (!failed && route != requestRoute) return;
        unsigned expected = 12 + (operation == TB_CFG_PKG_READ ? 4 * address.length : 0);
        if (!failed && (type != operation || len != expected || ((field >> 27) & 3) != seq)) return;
        if ((word(p) & ~0x3fffffU) != 0x80000000U || d.sof || (failed && len != 12)) {
            result = Result::BadReply;
            return;
        }
        if (failed) {
            errorRoute = route;
            error = field & 255;
            port = (field >> 8) & 63;
            result = Result::RouterError;
            return;
        }
        tb_cfg_address addr;
        __builtin_memcpy(&addr, &field, sizeof(addr));
        if (addr.zero || addr.offset != address.offset || addr.space != address.space || addr.length != address.length) {
            result = Result::BadReply;
            return;
        }
        port = addr.port; // sender's upstream port may differ from the request
        if (operation == TB_CFG_PKG_READ)
            for (unsigned i = 0; i < address.length; ++i) payload[i] = word(p + 12 + i * 4);
        if (rootRead) {
            __builtin_memcpy(rootWords, payload, sizeof(rootWords));
            __builtin_memcpy(&root, rootWords, sizeof(root));
        }
        matchedSlot = slot;
        matchedFlags = d.flags;
        matchedLength = d.length;
        result = rootRead && (root.route_hi || root.route_lo || !root.max_port_number) ? Result::BadReply : Result::Complete;
    }

    // nhi_interrupt_work reads the entire clear-on-read bank, including the
    // overflow bitmap. Leaving the last word unread suppresses the next MSI.
    template<class IO> unsigned drainNotify(IO &io) {
        unsigned pending = 0;
        for (unsigned i = 0; i < RING_NOTIFY_REG_COUNT(hops); ++i) {
            uint32_t bits = io.read(REG_RING_NOTIFY_BASE + 4 * i);
            if (!i && (bits & 1)) pending |= 1;
            if (i == hops / 32 && (bits & (1U << (hops % 32)))) pending |= 2;
            if (i == 2 * hops / 32 && (bits & (1U << (2 * hops % 32)))) ++overflow;
        }
        return pending;
    }

    // Called under the completion gate by the IRQ or a standby boundary poll.
    // DMA is coherent on this x86 NHI. Acquire before consuming frame bytes.
    template<class IO> void interrupt(IO &io, unsigned pending, bool poll = false) {
        if (!running) return;
        const unsigned oldOverflow = overflow, oldCrc = badCrc;
        if (!msix || poll) pending = drainNotify(io);
        if (poll) pending |= 3;
        while ((pending & 1) && txHead != txTail && completed(pool->tx[txTail])) {
            if (slotEvent[txTail]) plugs.complete(slotEvent[txTail]);
            if (requestSerial && slotSerial[txTail] == requestSerial) requestTxDone = true;
            txTail = (txTail + 1) % Slots;
            ++txDone;
        }
        if (deferredPlug && ackPlug(io, deferredPlug)) deferredPlug = 0;
        unsigned remaining = Slots - 1;
        // With an ACK held in the journal, preserve the remaining RX
        // descriptors. The TX IRQ resumes RX even on split MSI-X vectors.
        while (!deferredPlug && pending && remaining-- && completed(pool->rx[rxTail])) {
            receive(io, rxTail, pool->rx[rxTail]);
            rxTail = (rxTail + 1) % Slots;
            ++rxDone;
            postRx(io);
        }
        // An undecodable frame or an overrun can hide a disconnect. Retire
        // the affected snapshot even when the replacement emits no event.
        if (overflow != oldOverflow || badCrc != oldCrc) {
            ++attachmentChanges;
            departures.overflow = true;
        }
        while (first && (txHead + 1) % Slots != txTail) {
            Pending *item = first;
            first = item->next;
            if (!first) last = nullptr;
            // Drain RX first: an unplug and TX space can be signalled together.
            // Queued config retries belong to a single request and attachment.
            if (!item->serial || (item->serial == requestSerial && result == Result::Waiting &&
                                  (item->type != TB_CFG_PKG_WRITE || requestEpoch == attachmentChanges)))
                postTx(io, item->type, item->words, item->count, item->serial, item->event);
            io.freeFrame(item);
        }
        // Dropping stale requests can empty the queue without posting a
        // descriptor. Give the parked ACK a TX completion to wake RX.
        if (deferredPlug && txHead == txTail && ackPlug(io, deferredPlug)) deferredPlug = 0;
    }
    static bool completed(const volatile ring_desc &d) {
        if (!(d.flags & RING_DESC_COMPLETED)) return false;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        return true;
    }
};
}} // namespace bstb::native
