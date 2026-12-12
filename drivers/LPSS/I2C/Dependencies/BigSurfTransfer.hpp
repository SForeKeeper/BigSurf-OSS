// SPDX-License-Identifier: GPL-2.0-or-later
// DesignWare transfer result, as Linux i2c_dw_xfer_common and
// i2c_dw_handle_tx_abort (refs/linux/drivers/i2c/busses/i2c-designware-master.c,
// i2c-designware-common.c) and the i2c core's -EAGAIN retry.
#pragma once
#include <stdint.h>
#include "../VoodooI2C/VoodooI2CController/VoodooI2CControllerConstants.hpp"

namespace BigSurfI2C {
// i2c_dw_disable at the adapter power boundary. The direct handler is
// drained and the transfer lock is held. A master can still hold SCL after a
// timed-out transfer. Ten periods at this adapter's 400 kHz take 25 us.
template<class Read, class Write, class Delay>
bool disableForPower(Read read, Write write, Delay delay) {
    uint32_t raw = read(DW_IC_RAW_INTR_STAT);
    uint32_t status = read(DW_IC_STATUS);
    uint32_t enable = read(DW_IC_ENABLE);
    if ((raw & DW_IC_INTR_MST_ON_HOLD) || (status & DW_IC_STATUS_MASTER_HOLD_TX_FIFO_EMPTY)) {
        if (!(enable & 1)) {
            enable |= 1;
            write(enable, DW_IC_ENABLE);
            delay(25);
        }
        write(enable | DW_IC_ENABLE_ABORT, DW_IC_ENABLE);
        for (unsigned us = 0; us < 100 && (read(DW_IC_ENABLE) & DW_IC_ENABLE_ABORT); us += 10)
            delay(10);
    }
    bool disabled = false;
    for (unsigned poll = 0; poll < 101; ++poll) {
        write(0, DW_IC_ENABLE);
        if (!(read(DW_IC_ENABLE_STATUS) & 1)) {
            disabled = true;
            break;
        }
        delay(25);
    }
    write(0, DW_IC_INTR_MASK);
    read(DW_IC_CLR_INTR);
    return disabled;
}

enum class Outcome {
    Success,
    MessageError,    // msg_err: early STOP during a read or write (-EIO)
    NoAck,           // address or data NOACK (-EREMOTEIO)
    ArbitrationLost, // -EAGAIN: the i2c core runs the transfer again
    GeneralCallRead, // read after a general call (-EINVAL)
    Abort,           // any other TX_ABRT source (-EIO)
    Early,           // completed with a transfer still in progress (-EIO)
};

// i2c_dw_configure / i2c_dw_probe: adap->retries = 3, so __i2c_transfer makes
// at most four attempts while the controller answers -EAGAIN.
static const unsigned kAttempts = 1 + 3;
static const uint32_t kReadBatchInterruptMask = DW_IC_INTR_DEFAULT_MASK & ~DW_IC_INTR_TX_EMPTY;

// A standalone read can issue a FIFO-sized group with no queued write or
// repeated START. Each submitted read command owns one RX credit until drained.
inline unsigned readBatchSize(unsigned width, unsigned remaining) {
    return width < remaining ? width : remaining;
}

inline uint32_t takeReadCommand(unsigned &remaining) {
    --remaining;
    return remaining ? DW_IC_DATA_CMD_READ : DW_IC_DATA_CMD_READ | DW_IC_DATA_CMD_STOP;
}

inline bool readBatchComplete(unsigned unsent, int outstanding, bool drained) {
    return !unsent && !outstanding && drained;
}

inline Outcome transferOutcome(int messageError, int commandError, uint32_t status, uint32_t abortSource) {
    if (messageError) return Outcome::MessageError;
    if (!commandError && !status) return Outcome::Success;
    if (commandError == DW_IC_ERR_TX_ABRT) {
        if (abortSource & DW_IC_TX_ABRT_NOACK) return Outcome::NoAck;
        if (abortSource & DW_IC_TX_ARB_LOST) return Outcome::ArbitrationLost;
        if (abortSource & DW_IC_TX_ABRT_GCALL_READ) return Outcome::GeneralCallRead;
        return Outcome::Abort;
    }
    return Outcome::Early;
}
}
