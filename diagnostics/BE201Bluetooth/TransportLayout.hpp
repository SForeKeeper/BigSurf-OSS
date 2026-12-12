// SPDX-License-Identifier: GPL-2.0-or-later
// Wire layouts adapted from Linux btintel_pcie.h, Intel Corporation (2024),
// commit c03c1a14507dfaf8b856c2608f9ac216021fc222. See README.md.
#pragma once
#include <stdint.h>
#include <stddef.h>
namespace be201bt {
constexpr unsigned TxCount=32, RxCount=64, BufferSize=4096;
struct __attribute__((packed)) Context {
    uint16_t version, size; uint32_t config, reserved0[2];
    uint64_t trHead, trTail, crHead, crTail;
    uint16_t trCount, crCount; uint32_t rbdSize;
    uint64_t txDescriptors, txCompletions;
    uint16_t txCount, txCompletionCount, txDoorbell, txCompletionDoorbell;
    uint64_t rxDescriptors, rxCompletions;
    uint16_t rxCount, rxDoorbell, rxCompletionCount, rxCompletionDoorbell;
    uint16_t transferMSI, completionMSI; uint32_t reserved1;
    uint64_t debugAddress; uint32_t debugSize, debugFlags;
    uint64_t extension; uint32_t extensionSize, test, reserved2[2];
};
struct __attribute__((packed)) TransferDescriptor {
    uint8_t type; uint16_t size; uint8_t reserved; uint64_t address; uint32_t reserved1;
};
struct __attribute__((packed)) FreeDescriptor { uint32_t tag, reserved; uint64_t address; };
static_assert(sizeof(Context)==152, "context wire size");
static_assert(offsetof(Context, rxDescriptors)==80, "context RX offset");
static_assert(sizeof(TransferDescriptor)==16, "TX descriptor wire size");
static_assert(sizeof(FreeDescriptor)==16, "RX descriptor wire size");
constexpr size_t TxDescriptors=0, TxCompletions=512, RxDescriptors=640,
    RxCompletions=1664, TRHead=1920, TRTail=2048, CRHead=2176, CRTail=2304,
    ContextOffset=2432, TxBuffers=4096, RxBuffers=TxBuffers+TxCount*BufferSize,
    AllocationSize=RxBuffers+RxCount*BufferSize;
// Linux btintel_pcie.h:urbd0 stores tfd_index ("index of TFD + 1") in bits
// 0..15; btintel_pcie_msix_tx_handle stops reading at tfd_index >= count but
// never treats it as an error. Used only to record hardware evidence.
inline bool validTxCompletion(uint32_t raw) {return (raw&0xffffU)<TxCount;}
inline bool validIndex(uint16_t index, unsigned count) { return index < count; }
inline bool receiveLength(uint16_t length) { return length >= 6 && length <= BufferSize-8; }
}
