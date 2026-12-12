// SPDX-License-Identifier: BSD-3-Clause
// Audio A4: one HDA capture stream of the Lunar Lake controller in DSP-less mode,
// as sound/soc/sof/intel/hda-stream.c programs a host DMA stream: buffer
// descriptor list (hda_dsp_stream_setup_bdl), hw_params (stream reset, tag, CBL,
// format, LVI, BDL pointer, interrupt enables), SPIB off, trigger start/stop,
// hw_free, the per-stream interrupt check and the DPIB position. Portable: the
// registers go through Mmio and Delay, the buffers are given as DmaRegion.
#pragma once
#include "HdaController.hpp"

namespace BigSurfAudio {

namespace HdaS {
// sound/soc/sof/intel/hda.h, include/sound/hda_register.h
constexpr uint32_t INTCTL = 0x20, INTSTS = 0x24;
constexpr uint32_t SD_BASE = 0x80, SD_INTERVAL = 0x20;          // SOF_HDA_ADSP_LOADER_BASE, SOF_HDA_ADSP_SD_ENTRY_SIZE
constexpr uint32_t SD_CTL = 0x00, SD_STS = 0x03, SD_LPIB = 0x04, SD_CBL = 0x08, SD_LVI = 0x0c, SD_FORMAT = 0x12,
                   SD_BDLPL = 0x18, SD_BDLPU = 0x1c;
constexpr uint32_t CTL_CRST = 0x1, CTL_DMA_START = 0x2;         // SOF_STREAM_SD_OFFSET_CRST, SOF_HDA_SD_CTL_DMA_START
constexpr uint8_t INT_COMPLETE = 0x04, INT_FIFO_ERR = 0x08, INT_DESC_ERR = 0x10, INT_MASK = 0x1c;
constexpr unsigned TAG_SHIFT = 20;
constexpr uint32_t TAG_MASK = 0xfu << 20;
constexpr uint32_t DPIB_BASE = 0x1084, DPIB_INTERVAL = 0x20;    // AZX_REG_VS_SDXDPIB_XBASE / XINTERVAL
constexpr uint32_t SPIB_SPBFCCTL = 0x4, SPIB_BASE = 0x08, SPIB_INTERVAL = 0x08;
constexpr unsigned RESET_TIMEOUT = 300;                         // HDA_DSP_STREAM_RESET_TIMEOUT (reads)
constexpr uint32_t RUN_TIMEOUT_US = 300, POLL_INTERVAL_US = 500; // HDA_DSP_STREAM_RUN_TIMEOUT, HDA_DSP_REG_POLL_INTERVAL_US
constexpr unsigned MAX_BDL_ENTRIES = 256;                       // HDA_DSP_BDL_SIZE / sizeof(struct sof_intel_dsp_bdl)
constexpr uint32_t BDL_ENTRY_BYTES = 16;
constexpr uint32_t BDL_ALIGN = 128;
}  // namespace HdaS

// A buffer the controller reaches by DMA: its bus address and its CPU mapping.
struct DmaRegion {
    uint64_t device = 0;
    uint8_t *cpu = nullptr;
    uint32_t size = 0;
};

enum class StreamResult : uint8_t {
    Ok,
    RunTimeout,        // DMA_START did not follow within HDA_DSP_STREAM_RUN_TIMEOUT
    ResetTimeout,      // CRST did not set ("timeout waiting for stream reset")
    ExitResetTimeout,  // CRST did not clear ("timeout waiting for stream to exit reset")
    Fragments,         // more than HDA_DSP_MAX_BDL_ENTRIES ("stream frags exceeded")
    Buffer,            // the regions are too small or misaligned
};
const char *resultName(StreamResult r);

struct StreamCounters {
    unsigned checks = 0;               // INTSTS had this stream's bit
    unsigned completes = 0;            // SD_STS BCIS while running
    unsigned fifoErrors = 0, descErrors = 0;
    uint8_t lastStatus = 0;
};

class HdaHostStream {
public:
    // INDEX is the stream's index (capture streams come first, hda-stream.c:
    // hda_dsp_stream_init), TAG its stream tag (index + 1 for capture).
    HdaHostStream(Mmio &mmio, Delay &delay, const ControllerReport &hda, unsigned index, uint8_t tag)
        : mmio_(mmio), delay_(delay), hda_(hda), index_(index), tag_(tag), sd_(HdaS::SD_BASE + HdaS::SD_INTERVAL * index) {}

    // hda_dsp_stream_hw_params (hda-stream.c:563-756) for DSP-less mode, then
    // hda_dsp_stream_spib_config(DISABLE) as hda_dsp_pcm_hw_params does (hda-pcm.c:133-145).
    StreamResult hwParams(const DmaRegion &bdl, const DmaRegion &buffer, uint32_t bufferBytes, uint32_t periodBytes,
                          uint16_t format);
    // Caller owns PPCTL. Two contiguous BDLEs, no IOC, and SPIB = payload size.
    StreamResult codeLoaderParams(const DmaRegion &bdl, const DmaRegion &buffer, uint32_t bytes);
    StreamResult start();             // hda_dsp_stream_trigger START (:397-428)
    StreamResult stop();              // hda_dsp_stream_trigger STOP (:436-461)
    StreamResult hwFree();            // hda_dsp_stream_hw_free (:757-789)
    // hda_dsp_stream_check (:828-875) for this stream given INTSTS: true when the
    // stream's bit was set (STS read and written back); COMPLETE is set when the
    // stream runs and its status had BCIS (a period elapsed).
    bool check(uint32_t intsts, bool &complete);
    // hda_dsp_stream_get_position, SOF_HDA_POSITION_QUIRK_USE_DPIB_REGISTERS (:1131-1155).
    uint32_t position();
    uint32_t lpib() { return mmio_.read32(sd_ + HdaS::SD_LPIB); }
    uint32_t ctl() { return mmio_.read32(sd_ + HdaS::SD_CTL); }
    bool running() const { return running_; }
    bool opened() const { return opened_; }
    uint32_t bufferBytes() const { return bufsize_; }
    unsigned fragments() const { return frags_; }
    uint8_t tag() const { return tag_; }
    unsigned index() const { return index_; }
    const StreamCounters &counters() const { return counters_; }

private:
    Mmio &mmio_;
    Delay &delay_;
    const ControllerReport &hda_;
    unsigned index_;
    uint8_t tag_;
    uint32_t sd_;
    uint32_t bufsize_ = 0;
    unsigned frags_ = 0;
    bool running_ = false, opened_ = false;
    StreamCounters counters_;

    // snd_sof_dsp_update_bits: writes only when the value changes.
    void update32(uint32_t o, uint32_t mask, uint32_t value);
    void update16(uint32_t o, uint16_t mask, uint16_t value);
    void update8(uint32_t o, uint8_t mask, uint8_t value);
    // snd_sof_dsp_read_poll_timeout on SD_CTL (read_poll_timeout semantics).
    bool pollCtl(uint32_t mask, uint32_t want);
    StreamResult reset();            // hda_dsp_stream_reset (:358-395)
    StreamResult setupBdl(const DmaRegion &bdl, const DmaRegion &buffer, uint32_t periodBytes, bool ioc);
    StreamResult params(const DmaRegion &bdl, const DmaRegion &buffer, uint32_t bytes, uint32_t periodBytes,
                        uint16_t format, bool loader);
    void spibDisable();              // hda_dsp_stream_spib_config(DISABLE) (:187-217)
};

}  // namespace BigSurfAudio
