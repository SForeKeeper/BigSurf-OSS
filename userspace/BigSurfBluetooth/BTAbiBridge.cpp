// SPDX-License-Identifier: GPL-2.0-or-later
// The only userspace code that touches the kernel packet-ABI layouts. It
// includes the kernel header itself, so there is no second copy of a layout.
#include "BTAbi.h"
#include "RuntimeCore.hpp"
#include <string.h>

using bigsurfbt::PacketType;
using bigsurfbt::RecordKind;
using bigsurfbt::State;

static_assert(BSBT_ABI_VERSION == bigsurfbt::ABIVersion, "ABI version");
static_assert(BSBT_MAX_PACKET == bigsurfbt::MaxPacket, "maximum packet");
static_assert(BSBT_MAX_IN_FLIGHT == bigsurfbt::MaxInFlight, "client issues one command at a time");
static_assert(BSBT_STATUS_SIZE == sizeof(bigsurfbt::Status), "Status size");
static_assert(BSBT_SUBMIT_HEADER_SIZE == sizeof(bigsurfbt::SubmitHeader), "SubmitHeader size");
static_assert(BSBT_RECORD_HEADER_SIZE == sizeof(bigsurfbt::RecordHeader), "RecordHeader size");
static_assert(BSBT_PACKET_COMMAND == uint32_t(PacketType::Command) && BSBT_PACKET_ACL == uint32_t(PacketType::ACL) &&
              BSBT_PACKET_SCO == uint32_t(PacketType::SCO) && BSBT_PACKET_EVENT == uint32_t(PacketType::Event) &&
              BSBT_PACKET_ISO == uint32_t(PacketType::ISO), "packet types");
static_assert(BSBT_RECORD_PACKET == uint32_t(RecordKind::Packet) && BSBT_RECORD_TX_COMPLETE == uint32_t(RecordKind::TXComplete) &&
              BSBT_RECORD_STATE_CHANGED == uint32_t(RecordKind::StateChanged), "record kinds");
static_assert(BSBT_STATE_STOPPED == uint32_t(State::Stopped) && BSBT_STATE_STARTING == uint32_t(State::Starting) &&
              BSBT_STATE_ONLINE == uint32_t(State::Online) && BSBT_STATE_SUSPENDING == uint32_t(State::Suspending) &&
              BSBT_STATE_SUSPENDED == uint32_t(State::Suspended) && BSBT_STATE_RECOVERING == uint32_t(State::Recovering) &&
              BSBT_STATE_FAILED == uint32_t(State::Failed) && BSBT_STATE_STOPPING == uint32_t(State::Stopping), "states");
static_assert(sizeof(State) == 4 && sizeof(PacketType) == 4 && sizeof(RecordKind) == 4, "32-bit enum fields");

namespace {
bool knownPacket(uint32_t type) { return type >= BSBT_PACKET_COMMAND && type <= BSBT_PACKET_ISO; }
}

extern "C" int bsbt_encode_submit(uint8_t *out, size_t capacity, size_t *written, uint32_t type,
                                  uint64_t generation, uint64_t token, const uint8_t *packet, size_t length) {
    if (written) *written = 0;
    if (!out || !written || !packet || !token) return BSBT_ABI_ARGUMENT;
    if (!knownPacket(type) || type == BSBT_PACKET_EVENT) return BSBT_ABI_TYPE;
    if (length > bigsurfbt::MaxPacket) return BSBT_ABI_LENGTH;
    if (capacity < sizeof(bigsurfbt::SubmitHeader) + length) return BSBT_ABI_SHORT;
    if (!bigsurfbt::packetLength(PacketType(type), packet, length, false)) return BSBT_ABI_FRAMING;
    bigsurfbt::SubmitHeader header;
    memset(&header, 0, sizeof(header));
    header.abiVersion = bigsurfbt::ABIVersion;
    header.type = PacketType(type);
    header.generation = generation;
    header.token = token;
    header.length = uint32_t(length);
    header.reserved = 0;
    memcpy(out, &header, sizeof(header));
    memcpy(out + sizeof(header), packet, length);
    *written = sizeof(header) + length;
    return BSBT_ABI_OK;
}

extern "C" int bsbt_decode_status(const void *bytes, size_t size, struct bsbt_status_view *view) {
    if (!bytes || !view) return BSBT_ABI_ARGUMENT;
    if (size != sizeof(bigsurfbt::Status)) return BSBT_ABI_SHORT;
    bigsurfbt::Status status;
    memcpy(&status, bytes, sizeof(status));
    if (status.abiVersion != bigsurfbt::ABIVersion) return BSBT_ABI_VERSION_MISMATCH;
    if (uint32_t(status.state) > BSBT_STATE_STOPPING) return BSBT_ABI_FIELD;
    if (status.nativeAdapterBound > 1 || status.writableSlots > bigsurfbt::MaxInFlight || status.commandCredits > 255)
        return BSBT_ABI_FIELD;
    view->abiVersion = status.abiVersion;
    view->state = uint32_t(status.state);
    view->generation = status.generation;
    view->writableSlots = status.writableSlots;
    view->commandCredits = status.commandCredits;
    view->nativeAdapterBound = status.nativeAdapterBound;
    view->lastError = status.lastError;
    return BSBT_ABI_OK;
}

extern "C" int bsbt_decode_record(const uint8_t *bytes, size_t size, struct bsbt_record_view *view) {
    if (!bytes || !view) return BSBT_ABI_ARGUMENT;
    if (size < sizeof(bigsurfbt::RecordHeader)) return BSBT_ABI_SHORT;
    bigsurfbt::RecordHeader header;
    memcpy(&header, bytes, sizeof(header));
    if (header.abiVersion != bigsurfbt::ABIVersion) return BSBT_ABI_VERSION_MISMATCH;
    if (header.reserved) return BSBT_ABI_RESERVED;
    if (header.length > bigsurfbt::MaxPacket || size != sizeof(header) + header.length) return BSBT_ABI_LENGTH;
    const uint8_t *data = bytes + sizeof(header);
    switch (header.kind) {
    case RecordKind::Packet:
        // Controller-to-host only; UserClient::receive never sets token/status.
        if (!knownPacket(header.type) || header.type == BSBT_PACKET_COMMAND) return BSBT_ABI_TYPE;
        if (header.token || header.status) return BSBT_ABI_FIELD;
        // The kernel trims each inbound packet to its header length
        // (bigsurfbt::inboundLength), so the delivered size must be exact.
        if (!bigsurfbt::packetLength(PacketType(header.type), data, header.length, true)) return BSBT_ABI_FRAMING;
        break;
    case RecordKind::TXComplete:
        if (header.length || header.type || !header.token) return BSBT_ABI_FIELD;
        break;
    case RecordKind::StateChanged:
        if (header.length || header.token || header.type > BSBT_STATE_STOPPING) return BSBT_ABI_FIELD;
        break;
    default:
        return BSBT_ABI_KIND;
    }
    view->kind = uint32_t(header.kind);
    view->generation = header.generation;
    view->token = header.token;
    view->type = header.type;
    view->length = header.length;
    view->status = header.status;
    view->data = header.length ? data : nullptr;
    return BSBT_ABI_OK;
}

extern "C" const char *bsbt_state_name(uint32_t state) {
    static const char *const names[] = {"Stopped", "Starting", "Online", "Suspending",
                                        "Suspended", "Recovering", "Failed", "Stopping"};
    return state < sizeof(names) / sizeof(names[0]) ? names[state] : "Unknown";
}

extern "C" const char *bsbt_abi_error(int code) {
    switch (code) {
    case BSBT_ABI_OK: return "ok";
    case BSBT_ABI_SHORT: return "wrong size";
    case BSBT_ABI_VERSION_MISMATCH: return "ABI version mismatch";
    case BSBT_ABI_RESERVED: return "reserved field nonzero";
    case BSBT_ABI_KIND: return "unknown record kind";
    case BSBT_ABI_LENGTH: return "length does not match record";
    case BSBT_ABI_TYPE: return "invalid packet type";
    case BSBT_ABI_FRAMING: return "HCI header length mismatch";
    case BSBT_ABI_FIELD: return "invalid field value";
    case BSBT_ABI_ARGUMENT: return "invalid argument";
    default: return "unknown";
    }
}
