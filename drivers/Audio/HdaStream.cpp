// SPDX-License-Identifier: BSD-3-Clause
#include "HdaStream.hpp"

namespace BigSurfAudio {

using namespace HdaS;

const char *resultName(StreamResult r) {
    switch (r) {
    case StreamResult::Ok: return "ok";
    case StreamResult::RunTimeout: return "run-timeout";
    case StreamResult::ResetTimeout: return "reset-timeout";
    case StreamResult::ExitResetTimeout: return "exit-reset-timeout";
    case StreamResult::Fragments: return "fragments";
    case StreamResult::Buffer: return "buffer";
    }
    return "unknown";
}

void HdaHostStream::update32(uint32_t o, uint32_t mask, uint32_t value) {
    const uint32_t old = mmio_.read32(o);
    const uint32_t v = (old & ~mask) | (value & mask);
    if (v != old) mmio_.write32(o, v);
}
void HdaHostStream::update16(uint32_t o, uint16_t mask, uint16_t value) {
    const uint16_t old = mmio_.read16(o);
    const uint16_t v = uint16_t((old & ~mask) | (value & mask));
    if (v != old) mmio_.write16(o, v);
}
// Linux updates SD_STS with a 32-bit access at SD + 3 (hda-stream.c:620-623); the
// byte is the status register, the three above it LPIB's low bytes (read-only).
void HdaHostStream::update8(uint32_t o, uint8_t mask, uint8_t value) {
    const uint8_t old = mmio_.read8(o);
    const uint8_t v = uint8_t((old & ~mask) | (value & mask));
    if (v != old) mmio_.write8(o, v);
}

// read_poll_timeout (include/linux/iopoll.h): read, test, give up with one last
// read once the timeout has passed, else usleep_range(sleep / 4 + 1, sleep).
bool HdaHostStream::pollCtl(uint32_t mask, uint32_t want) {
    const uint64_t deadline = delay_.nowUs() + RUN_TIMEOUT_US;
    for (;;) {
        if ((mmio_.read32(sd_ + SD_CTL) & mask) == want) return true;
        if (delay_.nowUs() > deadline) return (mmio_.read32(sd_ + SD_CTL) & mask) == want;
        delay_.sleep((POLL_INTERVAL_US >> 2) + 1, POLL_INTERVAL_US);
    }
}

StreamResult HdaHostStream::reset() {
    update32(sd_ + SD_CTL, CTL_CRST, CTL_CRST);
    unsigned timeout = RESET_TIMEOUT;
    do {
        if (mmio_.read32(sd_ + SD_CTL) & CTL_CRST) break;
    } while (--timeout);
    if (!timeout) return StreamResult::ResetTimeout;
    timeout = RESET_TIMEOUT;
    update32(sd_ + SD_CTL, CTL_CRST, 0);
    delay_.sleep(3, 3);   // udelay(3)
    do {
        if (!(mmio_.read32(sd_ + SD_CTL) & CTL_CRST)) break;
    } while (--timeout);
    if (!timeout) return StreamResult::ExitResetTimeout;
    return StreamResult::Ok;
}

// hda_dsp_stream_setup_bdl / hda_setup_bdle (hda-stream.c:64-186): one entry per
// period of a physically contiguous buffer, IOC on each (no_ipc_position is set in
// DSP-less mode, hda.c:828-829, so every period interrupts).
StreamResult HdaHostStream::setupBdl(const DmaRegion &bdl, const DmaRegion &buffer, uint32_t periodBytes, bool ioc) {
    frags_ = 0;
    const unsigned periods = bufsize_ / periodBytes;
    if (periods > MAX_BDL_ENTRIES) return StreamResult::Fragments;
    if (bdl.size < periods * BDL_ENTRY_BYTES) return StreamResult::Buffer;
    for (unsigned i = 0; i < periods; ++i) {
        const uint64_t addr = buffer.device + uint64_t(i) * periodBytes;
        uint8_t *e = bdl.cpu + i * BDL_ENTRY_BYTES;
        const uint32_t words[4] = {uint32_t(addr), uint32_t(addr >> 32), periodBytes, uint32_t(ioc)};
        for (unsigned w = 0; w < 4; ++w)
            for (unsigned b = 0; b < 4; ++b) e[4 * w + b] = uint8_t(words[w] >> (8 * b));   // cpu_to_le32
        ++frags_;
    }
    return StreamResult::Ok;
}

void HdaHostStream::spibDisable() {
    if (!hda_.capSPIB) return;   // "address of spib capability is NULL" (-EINVAL, ignored by the caller)
    const uint32_t mask = 1u << index_;
    mmio_.write32(hda_.capSPIB + SPIB_BASE + SPIB_INTERVAL * index_, 0);
    update32(hda_.capSPIB + SPIB_SPBFCCTL, mask, 0);
}

StreamResult HdaHostStream::hwParams(const DmaRegion &bdl, const DmaRegion &buffer, uint32_t bufferBytes,
                                        uint32_t periodBytes, uint16_t format) {
    return params(bdl, buffer, bufferBytes, periodBytes, format, false);
}

StreamResult HdaHostStream::codeLoaderParams(const DmaRegion &bdl, const DmaRegion &buffer, uint32_t bytes) {
    if (!hda_.capSPIB || bytes % (2 * BDL_ALIGN)) return StreamResult::Buffer;
    return params(bdl, buffer, bytes, bytes / 2, 0x40, true);  // HDA_CL_STREAM_FORMAT
}

StreamResult HdaHostStream::params(const DmaRegion &bdl, const DmaRegion &buffer, uint32_t bufferBytes,
                                   uint32_t periodBytes, uint16_t format, bool loader) {
    if (!periodBytes || bufferBytes % periodBytes || buffer.size < bufferBytes || (bdl.device & (BDL_ALIGN - 1)) ||
        (buffer.device & (BDL_ALIGN - 1)))
        return StreamResult::Buffer;
    opened_ = true;
    // The PPCTL write of :589-591 is skipped in DSP-less mode.
    update32(sd_ + SD_CTL, INT_MASK | CTL_DMA_START, 0);
    if (!pollCtl(CTL_DMA_START, 0)) return StreamResult::RunTimeout;
    running_ = false;
    update8(sd_ + SD_STS, INT_MASK, INT_MASK);
    StreamResult r = reset();
    if (r != StreamResult::Ok) return r;
    // No position buffer: the position comes from DPIB (USE_DPIB_REGISTERS).
    mmio_.write32(sd_ + SD_BDLPL, 0);
    mmio_.write32(sd_ + SD_BDLPU, 0);
    update32(sd_ + SD_CTL, INT_MASK | CTL_DMA_START, 0);
    if (!pollCtl(CTL_DMA_START, 0)) return StreamResult::RunTimeout;
    update8(sd_ + SD_STS, INT_MASK, INT_MASK);
    bufsize_ = bufferBytes;
    if ((r = setupBdl(bdl, buffer, periodBytes, !loader)) != StreamResult::Ok) return r;
    update32(sd_ + SD_CTL, TAG_MASK, uint32_t(tag_) << TAG_SHIFT);
    mmio_.write32(sd_ + SD_CBL, bufsize_);
    // DSP-less mode programs the codec's format value (hda-pcm.c:115-124); the
    // PPCTL decoupling around it (:136-150) is skipped in DSP-less mode.
    update16(sd_ + SD_FORMAT, 0xffff, format);
    update32(sd_ + SD_LVI, 0xffff, frags_ - 1);
    mmio_.write32(sd_ + SD_BDLPL, uint32_t(bdl.device));
    mmio_.write32(sd_ + SD_BDLPU, uint32_t(bdl.device >> 32));
    update32(sd_ + SD_CTL, INT_MASK, INT_MASK);
    if (loader) {
        const uint32_t mask = 1u << index_;
        update32(hda_.capSPIB + SPIB_SPBFCCTL, mask, mask);
        mmio_.write32(hda_.capSPIB + SPIB_BASE + SPIB_INTERVAL * index_, bufsize_);
    } else {
        spibDisable();
    }
    return StreamResult::Ok;
}

StreamResult HdaHostStream::start() {
    if (running_) return StreamResult::Ok;
    update32(INTCTL, 1u << index_, 1u << index_);
    update32(sd_ + SD_CTL, CTL_DMA_START | INT_MASK, CTL_DMA_START | INT_MASK);
    if (!pollCtl(CTL_DMA_START, CTL_DMA_START)) return StreamResult::RunTimeout;
    running_ = true;
    return StreamResult::Ok;
}

StreamResult HdaHostStream::stop() {
    update32(sd_ + SD_CTL, CTL_DMA_START | INT_MASK, 0);
    if (!pollCtl(CTL_DMA_START, 0)) return StreamResult::RunTimeout;
    mmio_.write8(sd_ + SD_STS, INT_MASK);
    running_ = false;
    update32(INTCTL, 1u << index_, 0);
    return StreamResult::Ok;
}

StreamResult HdaHostStream::hwFree() {
    const StreamResult r = reset();
    if (r != StreamResult::Ok) return r;
    spibDisable();
    opened_ = false;
    return StreamResult::Ok;
}

bool HdaHostStream::check(uint32_t intsts, bool &complete) {
    complete = false;
    if (!(intsts & (1u << index_)) || !opened_) return false;
    const uint8_t status = mmio_.read8(sd_ + SD_STS);
    mmio_.write8(sd_ + SD_STS, status);
    ++counters_.checks;
    counters_.lastStatus = status;
    if (status & INT_FIFO_ERR) ++counters_.fifoErrors;
    if (status & INT_DESC_ERR) ++counters_.descErrors;
    if (!running_ || !(status & INT_COMPLETE)) return true;
    ++counters_.completes;
    complete = true;
    return true;
}

uint32_t HdaHostStream::position() {
    const uint32_t pos = mmio_.read32(DPIB_BASE + DPIB_INTERVAL * index_);
    return pos >= bufsize_ ? 0 : pos;
}

}  // namespace BigSurfAudio
