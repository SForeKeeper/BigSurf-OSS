// SPDX-License-Identifier: BSD-3-Clause
// Audio A6a host tests: the DMA buffer's writers. The IOAudioStream's sample
// buffer is the engine's own memory, so what IOAudioFamily does to it never
// reaches the hardware; the DMA buffer gets the clipped mix through
// Speaker::writeOutput (OutputStage::write) and the erase head's zeros through
// Speaker::eraseOutput (OutputStage::erase). The tests drive the production
// output-engine path on the SoundWire double as IOAudioFamily drives it: a
// client that writes ahead of the hardware's position (clipOutputSamples) and
// the erase head behind it (performErase, eraseOutputSamples), and compare every
// byte of the DMA buffer with an image built from those two calls alone.
#include "Check.hpp"
#include "SpeakerRig.hpp"
#include <cstring>

using namespace BigSurfAudio;
using namespace SdwModel;
using namespace SpeakerRig;

namespace {

constexpr uint32_t kN = Spk::kBufferFrames;

// IOAudioFamily's side of a running output engine.
struct Family : A6 {
    struct Hook final : WrapHook {
        void wrapped() override {}
    } hook;
    struct Listener final : EngineListener {
        void engineStopped(StopReason) override {}
    } listener;
    // The image: what the two calls alone leave in a buffer of the same size.
    OutputStage image{kN};
    std::vector<uint8_t> shadow = std::vector<uint8_t>(Spk::kBufferBytes, 0);
    uint32_t writeAt = 0, eraseHead = 0;
    uint64_t written = 0;
    bool same = true;
    Family() { spk.setEngine(&hook, &listener); }

    bool start() {
        if (spk.startEngine() != SpeakerStatus::Running) return false;
        image.setSampleLevel(Level::sampleLevel(spk.level()));
        image.streamStart();
        std::fill(shadow.begin(), shadow.end(), 0);   // the start's zeroing
        writeAt = (spk.currentFrame() + 64) % kN;       // the engine's sample offset
        eraseHead = spk.currentFrame();
        compare();
        return true;
    }
    void compare() { same = same && !std::memcmp(outBuffer(), shadow.data(), Spk::kBufferBytes); }
    // clipOutputSamples: FRAMES frames of GEN at the write position, split at the buffer's end.
    template <typename Gen> void clip(uint32_t frames, Gen gen) {
        std::vector<int32_t> in;
        while (frames) {
            uint32_t n = frames < 64 ? frames : 64;
            if (n > kN - writeAt) n = kN - writeAt;
            in.resize(n * 2);
            for (uint32_t i = 0; i < n; ++i) in[2 * i] = in[2 * i + 1] = gen(written + i) * 256;
            image.setSampleLevel(Level::sampleLevel(spk.level()));   // a fault takes the ceiling back at once
            spk.writeOutput(in.data(), writeAt, n);
            image.write(in.data(), shadow.data() + size_t(writeAt) * 8, writeAt, n);
            writeAt = (writeAt + n) % kN;
            written += n;
            frames -= n;
        }
        compare();
    }
    // performErase: from the erase head to the hardware's position.
    void eraseTimer() {
        const uint32_t now = spk.currentFrame();
        auto erase = [this](uint32_t first, uint32_t n) {
            if (!n) return;
            spk.eraseOutput(first, n);
            image.erase(shadow.data() + size_t(first) * 8, first, n);
        };
        if (now < eraseHead) {
            erase(eraseHead, kN - eraseHead);
            erase(0, now);
        } else {
            erase(eraseHead, now - eraseHead);
        }
        eraseHead = now;
        compare();
    }
    // US of a running engine in the kext's 10 ms steps: the work loop's check, the
    // erase timer, and (CLIENT) a client that keeps LEAD frames ahead of the position.
    template <typename Gen> void run(uint32_t us, bool client, Gen gen, uint32_t lead = 1024) {
        Completion never;
        for (uint32_t d = 0; d < us && spk.streaming(); d += Spk::kPollUs) {
            x.wait(never, Spk::kPollUs);
            spk.watchdog();
            x.pump();
            compare();
            eraseTimer();
            if (client) {
                const uint32_t ahead = (writeAt + kN - spk.currentFrame()) % kN;
                if (ahead < lead) clip(lead - ahead, gen);
            }
        }
    }
    bool allZero() {
        for (uint32_t i = 0; i < Spk::kBufferBytes; ++i)
            if (outBuffer()[i]) return false;
        return true;
    }
    int32_t peak() {
        int32_t p = 0;
        for (uint32_t f = 0; f < kN; ++f)
            for (unsigned ch = 0; ch < 2; ++ch) p = std::max(p, std::abs(outSample(f, ch)));
        return p;
    }
};

// A full-scale 750 Hz sine and a full-scale 20 Hz square (what saturates the filter's history).
int32_t sine(uint64_t f) { return int32_t(std::lround(8388607.0 * std::sin(2 * M_PI * double(f % 64) / 64.0))); }
int32_t square(uint64_t f) { return (f / 1200) % 2 ? Hp::kS24Min : Hp::kS24Max; }
int32_t silence(uint64_t) { return 0; }

int32_t stored(const std::vector<uint8_t> &b, uint32_t frame, unsigned ch) {
    const uint8_t *p = b.data() + size_t(frame) * 8 + ch * 4;
    return int32_t(uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24) >> 8;
}

}  // namespace

TEST(a_client_that_stops_writing_leaves_only_zeros_behind_the_erase_head) {
    Family t;
    t.bringUp();
    CHECK(t.start());
    // A client plays 400 ms of a full-scale sine at the ceiling's level 0.
    t.run(400 * 1000, true, sine);
    const OutputStageReport &o = t.spk.output();
    CHECK(t.same && t.m.playedFrames > 0 && t.m.unsafeFrames == 0);
    CHECK(!t.allZero() && t.peak() <= Level::samplePeak(0) && t.peak() > Level::samplePeak(0) / 2);
    CHECK(o.erases > 0 && o.erasedFrames > 0 && o.eraseRestarts == 0 && o.restarts == 0);
    // It stops writing; the engine runs on. One buffer later the erase head has
    // passed every frame it wrote: the DMA buffer holds zeros and nothing else,
    // and the looping DMA plays no sample again.
    t.run(100 * 1000, false, silence);
    CHECK(t.same && t.allZero());
    const unsigned played = t.m.playedFrames;
    t.run(400 * 1000, false, silence);
    CHECK(t.same && t.allZero() && t.m.playedFrames == played && t.spk.streaming());
    // The client comes back (a full-scale square, the filter's worst input): the
    // write restarts the filter and no stored sample is above the level's peak.
    t.writeAt = (t.spk.currentFrame() + 64) % kN;
    t.run(300 * 1000, true, square);
    CHECK(t.same && t.peak() <= Level::samplePeak(0) && t.m.unsafeFrames == 0 && t.m.playedFrames > played);
    t.run(200 * 1000, false, silence);
    CHECK(t.same && t.allZero());
    t.spk.stop(StopReason::Request);
    CHECK(t.speakerOff() && t.same && t.allZero());
}

TEST(the_dma_buffer_holds_only_what_the_high_pass_and_the_zeroing_wrote) {
    // Three engine runs with a raised ceiling, a fault stop and an underrunning
    // client: after every step the DMA buffer equals the image that
    // OutputStage::write and OutputStage::erase alone produce.
    Family t;
    t.bringUp();
    t.raiseTo(12);
    CHECK(t.start());
    t.run(300 * 1000, true, sine);
    t.run(60 * 1000, false, silence);     // the client falls behind the hardware
    t.run(300 * 1000, true, square, 256);
    CHECK(t.same && t.peak() <= Level::samplePeak(12) && t.m.unsafeFrames == 0);
    t.spk.stop(StopReason::Request);
    CHECK(t.same);
    // A fault stop (a lost stream interrupt) and the next start.
    CHECK(t.start());
    t.run(100 * 1000, true, sine);
    t.m.outIocLostAtUs = t.m.clock + 50 * 1000;
    t.run(400 * 1000, true, sine);
    CHECK(t.spk.report().stopReason == StopReason::IrqLost && t.same && t.speakerOff());
    t.m.outIocLostAtUs = UINT64_MAX;
    t.allow(0);                           // the fault took the ceiling back to level 0
    CHECK(t.start() && t.allZero());      // the start's zeroing: the last run's audio is gone before the DMA starts
    t.run(200 * 1000, true, square);
    CHECK(t.same && t.peak() <= Level::samplePeak(0) && t.m.unsafeFrames == 0);
    t.spk.stop(StopReason::Request);
    CHECK(t.same && t.speakerOff());
}

TEST(an_erase_range_is_cut_at_the_buffers_end) {
    Family t;
    t.bringUp();
    CHECK(t.start());
    t.clip(kN, sine);
    CHECK(!t.allZero());
    // The speaker's buffer ends the test's DMA memory (the address sanitizer
    // guards what follows) and its BDL lies just before it.
    const std::vector<uint8_t> bdl(t.outBuffer() - Spk::kBdlBytes, t.outBuffer());
    t.spk.eraseOutput(kN, 16);            // starts past the end: nothing
    t.spk.eraseOutput(kN + 5, 0xffffffffu);
    CHECK(t.same && !std::memcmp(bdl.data(), t.outBuffer() - Spk::kBdlBytes, Spk::kBdlBytes));
    t.spk.eraseOutput(kN - 8, 0xffffffffu);   // runs past the end: the last 8 frames
    bool tail = true, rest = true;
    for (uint32_t f = 0; f < kN; ++f) {
        const bool zero = !t.outSample(f, 0) && !t.outSample(f, 1);
        if (f >= kN - 8) tail = tail && zero;
        else rest = rest && !std::memcmp(t.outBuffer() + size_t(f) * 8, t.shadow.data() + size_t(f) * 8, 8);
    }
    CHECK(tail && rest && !std::memcmp(bdl.data(), t.outBuffer() - Spk::kBdlBytes, Spk::kBdlBytes));
    t.spk.eraseOutput(0, kN);
    CHECK(t.allZero());
    t.spk.stop(StopReason::Request);
}

TEST(an_erase_behind_the_writer_leaves_the_filter_alone) {
    // The erase head follows the hardware, the writer stays ahead of it: the
    // stream the filter sees is unbroken, and what it stores is what it stores
    // with no erase at all.
    OutputStage a{kN}, b{kN};
    a.setSampleLevel(Level::kSampleTop);
    b.setSampleLevel(Level::kSampleTop);
    std::vector<uint8_t> ba(kN * 8, 0), bb(kN * 8, 0);
    std::vector<int32_t> in(256 * 2);
    bool equal = true;
    uint64_t g = 0;
    for (unsigned block = 0; block < 64; ++block) {   // four buffers
        const uint32_t at = (block * 256) % kN;
        for (uint32_t i = 0; i < 256; ++i, ++g) in[2 * i] = in[2 * i + 1] = square(g) * 256;
        a.write(in.data(), ba.data() + size_t(at) * 8, at, 256);
        b.write(in.data(), bb.data() + size_t(at) * 8, at, 256);
        equal = equal && !std::memcmp(ba.data() + size_t(at) * 8, bb.data() + size_t(at) * 8, 256 * 8);
        // The erase head: the 256 frames written two blocks ago (behind the writer).
        if (block >= 2) {
            const uint32_t behind = ((block - 2) * 256) % kN;
            a.erase(ba.data() + size_t(behind) * 8, behind, 256);
        }
    }
    CHECK(equal && a.report().restarts == 0 && a.report().eraseRestarts == 0 && a.report().erases == 62);
    CHECK(a.report().erasedFrames == 62 * 256 && b.report().erases == 0);
}

TEST(a_write_after_the_erase_head_passed_restarts_the_filter) {
    // A full-scale square saturates the filter's history. The client stops, the
    // erase head zeroes everything, and the next write begins exactly at the
    // expected frame with a full-scale constant: continued from the old history
    // it would store the square's decaying tail; restarted, a constant stores nothing.
    for (unsigned level : {0u, Level::kSampleTop}) {
        OutputStage stage{kN}, stale{kN};
        stage.setSampleLevel(level);
        stale.setSampleLevel(level);
        std::vector<uint8_t> buf(kN * 8, 0), other(kN * 8, 0);
        std::vector<int32_t> in(kN * 2);
        // The square's last edge is 10 frames before the last frame written.
        for (uint32_t i = 0; i < kN; ++i) in[2 * i] = in[2 * i + 1] = square(i + 4800 - (kN - 110)) * 256;
        stage.write(in.data(), buf.data(), 0, kN - 100);
        stale.write(in.data(), other.data(), 0, kN - 100);
        // One erase that ends just before the last frame written: the writer is still ahead.
        stage.erase(buf.data(), 0, kN - 101);
        CHECK(stored(buf, kN - 101, 0) != 0);
        // The next one passes it.
        stage.erase(buf.data() + size_t(kN - 101) * 8, kN - 101, 101);
        bool zero = true;
        for (uint8_t v : buf) zero = zero && !v;
        CHECK(zero);
        std::vector<int32_t> dc(200 * 2, Hp::kS24Max * 256);
        stage.write(dc.data(), buf.data() + size_t(kN - 100) * 8, kN - 100, 100);
        stage.write(dc.data() + 200, buf.data(), 0, 100);
        stale.write(dc.data(), other.data() + size_t(kN - 100) * 8, kN - 100, 100);
        const int32_t floor = Hp::kS24Max / Hp::kDcDivisor + Hp::kDeadBand;
        int32_t peak = 0, stalePeak = 0;
        for (uint32_t f = 0; f < kN; ++f) peak = std::max(peak, std::abs(stored(buf, f, 0)));
        for (uint32_t f = kN - 100; f < kN; ++f) stalePeak = std::max(stalePeak, std::abs(stored(other, f, 0)));
        CHECK(stage.report().eraseRestarts == 1 && stage.report().restarts == 1 && stale.report().restarts == 0);
        CHECK(peak <= floor && peak <= Level::samplePeak(level));
        CHECK(stalePeak > 100 * floor && stalePeak <= Level::samplePeak(level));   // what the restart avoids, itself under the peak
        // A stream start clears the note with the rest of the state.
        stage.erase(buf.data(), 0, kN);
        stage.streamStart();
        stage.write(dc.data(), buf.data(), 0, 100);
        CHECK(stage.report().starts == 2 && stage.report().restarts == 0 && stage.report().eraseRestarts == 0);
    }
}

int main() { return Check::run(); }
