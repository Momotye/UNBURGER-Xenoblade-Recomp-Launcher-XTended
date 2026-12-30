// SPDX-License-Identifier: GPL-3.0-or-later
// Bass management (src/services/bass_management.h, src/services/audio_bass.cpp) and its option guards
// (include/nxrt/audio_bass_opts.h), measured with synthetic PCM and a fake sink. No audio device is opened.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "../src/services/bass_management.h"
#include "nxrt/audio_bass_opts.h"
#include "nxrt/audio_output_layout.h"
#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "test_framework.h"

NXTEST_GROUP(svc_bass_management)

namespace {

using nxrt::audio::BassManager;

constexpr double kPi = 3.14159265358979323846;
constexpr uint32_t kRate = 48000;

struct BassConfig {
    BassConfig(const char* on, const char* hz = "120", const char* db = "-10") {
        nxrt::config_set("audio", "bass_management", on);
        nxrt::config_set("audio", "bass_crossover_hz", hz);
        nxrt::config_set("audio", "bass_level_db", db);
    }
    ~BassConfig() {
        nxrt::config_set("audio", "bass_management", "0");
        nxrt::config_set("audio", "bass_crossover_hz", "120");
        nxrt::config_set("audio", "bass_level_db", "-10");
    }
};

struct Levels {
    double main_db = 0.0, lfe_db = 0.0;   // relative to the input tone
};

// A tone in one main channel only; the first half second (the filters settling) is not measured.
Levels tone(double hz, double level_db, uint32_t channel = 0) {
    constexpr size_t kFrames = kRate * 3 / 2, kSkip = kRate / 2;
    constexpr double kAmp = 8000.0;
    std::vector<int16_t> pcm(kFrames * BassManager::kChannels, 0);
    for (size_t i = 0; i < kFrames; ++i) {
        const double v = kAmp * std::sin(2.0 * kPi * hz * static_cast<double>(i) / kRate);
        pcm[i * BassManager::kChannels + channel] = static_cast<int16_t>(std::lround(v));
    }
    BassManager bass(kRate, 120.0, level_db);
    for (size_t at = 0; at < kFrames; at += 240) bass.process(&pcm[at * BassManager::kChannels], 240);   // 5 ms blocks
    double main = 0.0, lfe = 0.0;
    for (size_t i = kSkip; i < kFrames; ++i) {
        const double m = pcm[i * BassManager::kChannels + channel];
        const double l = pcm[i * BassManager::kChannels + BassManager::kLfe];
        main += m * m;
        lfe += l * l;
    }
    const double input = kAmp * kAmp / 2.0 * static_cast<double>(kFrames - kSkip);
    return {10.0 * std::log10(main / input + 1e-12), 10.0 * std::log10(lfe / input + 1e-12)};
}

class FakeDevice final : public nxrt::audio::AudioSink {
public:
    bool subwoofer = true;
    bool device_clock = true;
    bool fail_open = false;
    uint32_t queued = 120;
    uint32_t buffered = 320;
    uint32_t accept = 0xffffffffu;
    nxrt::audio::SinkStats counters;
    std::vector<int16_t> got;
    uint32_t channels = 0;
    uint32_t opened_rate = 0;
    const int16_t* last_pcm = nullptr;
    uint32_t last_frames = 0;

    bool open(uint32_t rate, uint32_t ch) override {
        opened_rate = rate;
        channels = ch;
        last_pcm = nullptr;
        last_frames = 0;
        return !fail_open;
    }
    void close() override {}
    uint32_t write(const int16_t* pcm, uint32_t frames) override {
        last_pcm = pcm;
        last_frames = frames;
        if (pcm && channels) got.assign(pcm, pcm + static_cast<size_t>(frames) * channels);
        return std::min(frames, accept);
    }
    uint32_t queued_frames() override { return queued; }
    uint32_t buffered_frames() override { return buffered; }
    bool has_device_clock() const override { return device_clock; }
    bool has_subwoofer() const override { return subwoofer; }
    const char* name() const override { return "fake"; }
    nxrt::audio::SinkStats stats() override { return counters; }
};

// The device gets the block unchanged and with the same pointer; settings are read when the stream opens.
bool passes_unchanged(const char* on, uint32_t channels, bool subwoofer, bool* same_pointer) {
    BassConfig cfg(on);
    auto dev = std::make_shared<FakeDevice>();
    dev->subwoofer = subwoofer;
    const auto sink = nxrt::audio::make_bass_sink(dev);
    if (!sink->open(kRate, channels)) return false;
    std::vector<int16_t> pcm(static_cast<size_t>(240) * channels, 8000);
    const int16_t* input = pcm.data();
    const uint32_t wrote = sink->write(input, 240);
    if (same_pointer) *same_pointer = dev->last_pcm == input;
    return wrote == 240 && dev->got == pcm;
}

}  // namespace

NXTEST(bass_goes_to_lfe_and_leaves_the_mains) {
    const Levels l = tone(40.0, 0.0);
    CHECK(std::abs(l.lfe_db) < 0.3);
    CHECK(l.main_db < -35.0);
}

NXTEST(treble_stays_in_the_mains) {
    const Levels l = tone(1000.0, 0.0);
    CHECK(std::abs(l.main_db) < 0.1);
    CHECK(l.lfe_db < -60.0);
}

NXTEST(both_sides_are_6_db_down_at_the_crossover) {
    const Levels l = tone(120.0, 0.0);
    CHECK(std::abs(l.main_db + 6.02) < 0.1);
    CHECK(std::abs(l.lfe_db + 6.02) < 0.1);
}

NXTEST(the_level_applies_to_redirected_bass) {
    CHECK(std::abs(tone(40.0, -10.0).lfe_db - tone(40.0, 0.0).lfe_db + 10.0) < 0.1);
}

NXTEST(every_main_channel_reaches_lfe) {
    for (uint32_t channel : {0u, 1u, 2u, 4u, 5u}) {
        const Levels l = tone(40.0, 0.0, channel);
        CHECK(std::abs(l.lfe_db) < 0.3);
        CHECK(l.main_db < -35.0);
    }
}

NXTEST(the_games_own_lfe_passes_through) {
    std::vector<int16_t> pcm(480 * BassManager::kChannels, 0);
    for (size_t i = 0; i < 480; ++i)
        pcm[i * BassManager::kChannels + BassManager::kLfe] = i % 2 == 0 ? 32767 : -32768;
    const std::vector<int16_t> before = pcm;
    BassManager bass(kRate, 120.0, 0.0);
    bass.process(pcm.data(), 480);
    CHECK(pcm == before);
}

NXTEST(redirected_bass_soft_clips_without_wrapping) {
    constexpr size_t kFrames = kRate * 3 / 2, kSkip = kRate / 2;
    constexpr double kAmp = 12000.0;
    std::vector<int16_t> pcm(kFrames * BassManager::kChannels, 0);
    for (size_t i = 0; i < kFrames; ++i) {
        const int16_t v = static_cast<int16_t>(std::lround(kAmp * std::sin(2.0 * kPi * 40.0 * static_cast<double>(i) / kRate)));
        for (uint32_t ch = 0; ch < BassManager::kChannels; ++ch)
            if (ch != BassManager::kLfe) pcm[i * BassManager::kChannels + ch] = v;
    }
    BassManager bass(kRate, 120.0, 6.0);
    for (size_t at = 0; at < kFrames; at += 240) bass.process(&pcm[at * BassManager::kChannels], 240);
    int low = 0, high = 0;
    for (size_t i = kSkip; i < kFrames; ++i) {
        const int v = pcm[i * BassManager::kChannels + BassManager::kLfe];
        low = std::min(low, v);
        high = std::max(high, v);
    }
    CHECK(high > 32000);
    CHECK(low < -32000);
}

NXTEST(option_helpers_clamp_and_default_on_non_finite) {
    using namespace nxrt::audio;
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    CHECK_EQ(bass_crossover_hz_value(-1.0), 40.0);
    CHECK_EQ(bass_crossover_hz_value(999.0), 250.0);
    CHECK_EQ(bass_crossover_hz_value(nan), 120.0);
    CHECK_EQ(bass_crossover_hz_value(inf), 120.0);
    CHECK_EQ(bass_level_db_value(-30.0), -20.0);
    CHECK_EQ(bass_level_db_value(100.0), 6.0);
    CHECK_EQ(bass_level_db_value(nan), -10.0);
    CHECK_EQ(bass_level_db_value(-inf), -10.0);
    CHECK_EQ(bass_crossover_hz_step(119.6), 120);
    CHECK_EQ(bass_level_db_step(-10.4), -10);
}

NXTEST(the_sink_redirects_bass_only_when_asked_and_possible) {
    bool same_pointer = false;
    CHECK(!passes_unchanged("1", 6, true, &same_pointer));   // active
    CHECK(same_pointer == false);
    CHECK(passes_unchanged("0", 6, true, &same_pointer));    // off by default
    CHECK(same_pointer);
    CHECK(passes_unchanged("1", 2, true, &same_pointer));    // stereo
    CHECK(same_pointer);
    CHECK(passes_unchanged("1", 6, false, &same_pointer));   // no subwoofer: the bass must not vanish
    CHECK(same_pointer);
}

NXTEST(the_sink_matches_the_crossover_for_actual_51) {
    BassConfig cfg("1");
    auto dev = std::make_shared<FakeDevice>();
    dev->subwoofer = true;
    const auto sink = nxrt::audio::make_bass_sink(dev);
    REQUIRE(sink->open(kRate, 6));
    constexpr uint32_t kFrames = 480;
    std::vector<int16_t> pcm(static_cast<size_t>(kFrames) * 6, 0);
    for (uint32_t i = 0; i < kFrames; ++i) {
        const int16_t v = static_cast<int16_t>(std::lround(8000.0 * std::sin(2.0 * kPi * 40.0 * i / kRate)));
        for (uint32_t ch = 0; ch < 6; ++ch)
            if (ch != BassManager::kLfe) pcm[i * 6 + ch] = v;
    }
    std::vector<int16_t> expected = pcm;
    BassManager bass(kRate, 120.0, -10.0);
    bass.process(expected.data(), kFrames);
    CHECK_EQ(sink->write(pcm.data(), kFrames), kFrames);
    CHECK(dev->got == expected);
    CHECK(dev->got != pcm);
}

NXTEST(the_sink_forwards_telemetry_clock_and_name) {
    BassConfig cfg("1");
    auto dev = std::make_shared<FakeDevice>();
    dev->queued = 120;
    dev->buffered = 320;
    dev->device_clock = true;
    dev->counters.frames_written = 11;
    dev->counters.frames_accepted = 7;
    dev->counters.frames_dropped = 4;
    dev->counters.underruns = 2;
    dev->counters.queued_peak = 3;
    dev->counters.queued_peak_frames = 9;
    dev->counters.queued_low_frames = 5;
    dev->counters.sample_rate = kRate;
    const auto sink = nxrt::audio::make_bass_sink(dev);
    REQUIRE(sink->open(kRate, 6));
    CHECK_EQ(sink->queued_frames(), 120u);
    CHECK_EQ(sink->buffered_frames(), 320u);
    CHECK(sink->has_device_clock());
    CHECK(sink->has_subwoofer());
    CHECK_EQ(std::string(sink->name()), std::string("fake"));
    const nxrt::audio::SinkStats st = sink->stats();
    CHECK_EQ(st.frames_written, 11ull);
    CHECK_EQ(st.frames_accepted, 7ull);
    CHECK_EQ(st.frames_dropped, 4ull);
    CHECK_EQ(st.underruns, 2ull);
    CHECK_EQ(st.queued_peak, 3u);
    CHECK_EQ(st.queued_peak_frames, 9u);
    CHECK_EQ(st.queued_low_frames, 5u);
    CHECK_EQ(st.sample_rate, kRate);
}

NXTEST(sinks_without_actual_51_output_report_no_subwoofer) {
    auto null = std::make_shared<nxrt::audio::NullSink>();
    CHECK(!null->has_subwoofer());
    auto paced = nxrt::audio::make_paced_sink();
    CHECK(!paced->has_subwoofer());
    auto dev = std::make_shared<FakeDevice>();
    dev->subwoofer = true;
    auto tee = nxrt::audio::make_wav_tee(dev, "unused_bass_test.wav");
    CHECK(tee->has_subwoofer());
    dev->subwoofer = false;
    CHECK(!tee->has_subwoofer());
    tee->close();
}

NXTEST(the_sink_handles_partial_null_and_zero_writes) {
    BassConfig cfg("1");
    auto dev = std::make_shared<FakeDevice>();
    dev->subwoofer = true;
    dev->accept = 30;
    const auto sink = nxrt::audio::make_bass_sink(dev);
    REQUIRE(sink->open(kRate, 6));
    CHECK_EQ(sink->write(nullptr, 10), 0u);
    CHECK(dev->last_pcm == nullptr);
    std::vector<int16_t> pcm(100 * 6, 1000);
    CHECK_EQ(sink->write(pcm.data(), 0), 0u);
    CHECK_EQ(sink->write(pcm.data(), 100), 30u);
    CHECK_EQ(dev->last_frames, 100u);
    CHECK_EQ(dev->got.size(), 600u);
}

NXTEST(the_sink_follows_live_config_and_resets_the_filter) {
    BassConfig cfg("0");
    auto dev = std::make_shared<FakeDevice>();
    dev->subwoofer = true;
    const auto sink = nxrt::audio::make_bass_sink(dev);
    REQUIRE(sink->open(4000, 6));
    std::vector<int16_t> silence(1000 * 6, 0);
    const int16_t* silence_in = silence.data();
    CHECK_EQ(sink->write(silence_in, 1000), 1000u);
    CHECK(dev->last_pcm == silence_in);
    CHECK(dev->got == silence);

    nxrt::config_set("audio", "bass_management", "1");
    std::vector<int16_t> tone(1000 * 6, 0);
    for (size_t i = 0; i < 1000; ++i) {
        const int16_t v = static_cast<int16_t>(std::lround(8000.0 * std::sin(2.0 * kPi * 40.0 * static_cast<double>(i) / 4000.0)));
        for (uint32_t ch = 0; ch < 6; ++ch)
            if (ch != BassManager::kLfe) tone[i * 6 + ch] = v;
    }
    const int16_t* tone_in = tone.data();
    CHECK_EQ(sink->write(tone_in, 1000), 1000u);
    CHECK(dev->last_pcm != tone_in);
    CHECK(dev->got != tone);

    nxrt::config_set("audio", "bass_management", "0");
    std::vector<int16_t> again(1000 * 6, 123);
    const int16_t* again_in = again.data();
    CHECK_EQ(sink->write(again_in, 1000), 1000u);
    CHECK(dev->last_pcm == again_in);
    CHECK(dev->got == again);

    nxrt::config_set("audio", "bass_management", "1");
    std::vector<int16_t> zeros(1000 * 6, 0);
    CHECK_EQ(sink->write(zeros.data(), 1000), 1000u);
    const std::vector<int16_t> zero_expect(1000 * 6, 0);
    CHECK(dev->got == zero_expect);
}

NXTEST(the_sink_open_resets_filter_state) {
    BassConfig cfg("1");
    auto dev = std::make_shared<FakeDevice>();
    dev->subwoofer = true;
    const auto sink = nxrt::audio::make_bass_sink(dev);
    REQUIRE(sink->open(kRate, 6));
    std::vector<int16_t> tone(static_cast<size_t>(480) * 6, 0);
    for (size_t i = 0; i < 480; ++i) {
        const int16_t v = static_cast<int16_t>(std::lround(20000.0 * std::sin(2.0 * kPi * 40.0 * static_cast<double>(i) / kRate)));
        for (uint32_t ch = 0; ch < 6; ++ch)
            if (ch != BassManager::kLfe) tone[i * 6 + ch] = v;
    }
    CHECK_EQ(sink->write(tone.data(), 480), 480u);
    sink->close();
    REQUIRE(sink->open(kRate, 6));
    std::vector<int16_t> zeros(static_cast<size_t>(480) * 6, 0);
    CHECK_EQ(sink->write(zeros.data(), 480), 480u);
    const std::vector<int16_t> zero_expect(static_cast<size_t>(480) * 6, 0);
    CHECK(dev->got == zero_expect);
}

NXTEST(the_sink_clamps_invalid_config_values) {
    BassConfig cfg("1", "nan", "1000");
    auto dev = std::make_shared<FakeDevice>();
    dev->subwoofer = true;
    const auto sink = nxrt::audio::make_bass_sink(dev);
    REQUIRE(sink->open(kRate, 6));
    constexpr uint32_t kFrames = 480;
    std::vector<int16_t> pcm(static_cast<size_t>(kFrames) * 6, 0);
    for (uint32_t i = 0; i < kFrames; ++i) {
        const int16_t v = static_cast<int16_t>(std::lround(8000.0 * std::sin(2.0 * kPi * 40.0 * i / kRate)));
        for (uint32_t ch = 0; ch < 6; ++ch)
            if (ch != BassManager::kLfe) pcm[i * 6 + ch] = v;
    }
    std::vector<int16_t> expected = pcm;
    BassManager bass(kRate, 120.0, 6.0);   // NaN crossover uses 120 Hz; level 1000 clamps to 6 dB
    bass.process(expected.data(), kFrames);
    CHECK_EQ(sink->write(pcm.data(), kFrames), kFrames);
    CHECK(dev->got == expected);
}

NXTEST(xaudio2_layout_guard_accepts_only_standard_51_masks) {
    using namespace nxrt::audio;
    CHECK(xaudio2_mask_is_51(0x3F));     // SPEAKER_5POINT1: FL FR FC LFE BL BR
    CHECK(xaudio2_mask_is_51(0x60F));    // SPEAKER_5POINT1_SURROUND: FL FR FC LFE SL SR
    CHECK(!xaudio2_mask_is_51(0));       // unknown/absent mask
    CHECK(!xaudio2_mask_is_51(0x3));     // stereo
    CHECK(!xaudio2_mask_is_51(0x7));     // missing LFE
    CHECK(!xaudio2_mask_is_51(0x0B));    // 2.1
    CHECK(!xaudio2_mask_is_51(0x37));    // 5.0 without LFE
    CHECK(!xaudio2_mask_is_51(0x63F));   // 7.1
    CHECK(!xaudio2_mask_is_51(0x3F | 0x40));    // extra channel bit
    CHECK(!xaudio2_mask_is_51(0x60F | 0x10));   // extra channel bit
    CHECK(xaudio2_output_is_51_with_lfe(6, true, true, 0x3F));
    CHECK(xaudio2_output_is_51_with_lfe(6, true, true, 0x60F));
    CHECK(!xaudio2_output_is_51_with_lfe(6, false, true, 0x3F));    // open failed
    CHECK(!xaudio2_output_is_51_with_lfe(6, true, false, 0x3F));    // mask query failed
    CHECK(!xaudio2_output_is_51_with_lfe(2, true, true, 0x3F));     // stereo source
    CHECK(!xaudio2_output_is_51_with_lfe(6, true, true, 0x63F));    // 7.1 layout
}

NXTEST(the_sink_tracks_successful_open_and_close_state) {
    BassConfig cfg("1");
    auto dev = std::make_shared<FakeDevice>();
    dev->subwoofer = true;
    dev->fail_open = true;
    const auto sink = nxrt::audio::make_bass_sink(dev);
    CHECK(!sink->open(kRate, 6));
    CHECK(!sink->has_subwoofer());
    dev->fail_open = false;
    REQUIRE(sink->open(kRate, 6));
    CHECK(sink->has_subwoofer());
    sink->close();
    CHECK(!sink->has_subwoofer());
}

NXTEST(the_sink_drops_bass_cleanly_when_capability_is_lost) {
    BassConfig cfg("1");
    auto dev = std::make_shared<FakeDevice>();
    dev->subwoofer = true;
    const auto sink = nxrt::audio::make_bass_sink(dev);
    REQUIRE(sink->open(4000, 6));
    std::vector<int16_t> tone(1000 * 6, 0);
    for (size_t i = 0; i < 1000; ++i) {
        const int16_t v = static_cast<int16_t>(std::lround(8000.0 * std::sin(2.0 * kPi * 40.0 * static_cast<double>(i) / 4000.0)));
        for (uint32_t ch = 0; ch < 6; ++ch)
            if (ch != BassManager::kLfe) tone[i * 6 + ch] = v;
    }
    const std::vector<int16_t> before = tone;
    const int16_t* tone_in = tone.data();
    CHECK_EQ(sink->write(tone_in, 1000), 1000u);
    CHECK(tone == before);           // caller frames are not modified in place
    CHECK(dev->last_pcm != tone_in);
    CHECK(dev->got != tone);
    CHECK(sink->has_subwoofer());

    // The output changes to stereo or headphones: no stale filter state or redirected samples remain.
    dev->subwoofer = false;
    std::vector<int16_t> stereo_frames(1000 * 6, 4321);
    const int16_t* stereo_in = stereo_frames.data();
    CHECK_EQ(sink->write(stereo_in, 1000), 1000u);
    CHECK(dev->last_pcm == stereo_in);
    CHECK(dev->got == stereo_frames);
    CHECK(!sink->has_subwoofer());

    // The output returns to 5.1: a fresh filter starts from silence with no tail from the earlier run.
    dev->subwoofer = true;
    std::vector<int16_t> zeros(1000 * 6, 0);
    CHECK_EQ(sink->write(zeros.data(), 1000), 1000u);
    CHECK(sink->has_subwoofer());
    CHECK(dev->last_pcm != zeros.data());
    const std::vector<int16_t> zero_expect(1000 * 6, 0);
    CHECK(dev->got == zero_expect);
}
