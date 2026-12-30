// SPDX-License-Identifier: GPL-3.0-or-later
// [audio] bass_management as a layer in front of the output device: 6-channel 5.1 frames pass through the crossover
// (bass_management.h) on their way to the device, whichever service they come from. Settings are read live from the
// [audio] keys and the output capability from the sink; when the output stops being a verified 5.1 layout the filter
// state is dropped and frames pass through unchanged.
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "bass_management.h"
#include "nxrt/audio_bass_opts.h"
#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "nxrt/log.h"

namespace nxrt::audio {

namespace {
class BassSink final : public AudioSink {
public:
    explicit BassSink(std::shared_ptr<AudioSink> inner) : inner_(std::move(inner)) {}

    bool open(uint32_t rate, uint32_t channels) override {
        std::lock_guard<std::mutex> lk(mu_);
        open_.store(false, std::memory_order_relaxed);
        bass_.reset();
        check_in_ = 0;
        pcm_.clear();
        hz_ = db_ = 0.0;
        const bool ok = inner_->open(rate, channels);
        rate_ = ok ? rate : 0;
        channels_ = ok ? channels : 0;
        open_.store(ok, std::memory_order_relaxed);
        return ok;
    }

    void close() override {
        std::lock_guard<std::mutex> lk(mu_);
        open_.store(false, std::memory_order_relaxed);
        bass_.reset();
        check_in_ = 0;
        rate_ = 0;
        channels_ = 0;
        pcm_.clear();
        inner_->close();
    }

    uint32_t write(const int16_t* pcm, uint32_t frames) override {
        if (!pcm || frames == 0) return 0;
        std::lock_guard<std::mutex> lk(mu_);
        if (channels_ != BassManager::kChannels) return inner_->write(pcm, frames);
        const uint32_t interval = std::max<uint32_t>(rate_ / 4, 1u);
        if (check_in_ <= frames) {
            check_in_ = interval;
            follow_settings();
        } else {
            check_in_ -= frames;
        }
        if (!bass_) return inner_->write(pcm, frames);
        const size_t samples = static_cast<size_t>(frames) * BassManager::kChannels;
        pcm_.resize(samples);
        std::memcpy(pcm_.data(), pcm, samples * sizeof(int16_t));
        bass_->process(pcm_.data(), frames);
        return inner_->write(pcm_.data(), frames);
    }

    uint32_t queued_frames() override { return inner_->queued_frames(); }
    uint32_t buffered_frames() override { return inner_->buffered_frames(); }
    bool has_device_clock() const override { return inner_->has_device_clock(); }
    bool has_subwoofer() const override { return open_.load(std::memory_order_relaxed) && inner_->has_subwoofer(); }
    const char* name() const override { return inner_->name(); }
    SinkStats stats() override { return inner_->stats(); }

private:
    void follow_settings() {
        const bool want = config_get_bool("audio", "bass_management", false);
        if (!want || !inner_->has_subwoofer()) {
            if (want && !told_) {
                told_ = true;
                NXLOG_W("audio", "bass management: the opened output is not a verified 5.1 layout with an LFE channel, so bass stays in the main channels");
            }
            bass_.reset();
            hz_ = db_ = 0.0;
            return;
        }
        if (rate_ == 0) {
            bass_.reset();
            return;
        }
        const double hz = bass_crossover_hz_value(config_get_double("audio", "bass_crossover_hz", kBassCrossoverDefaultHz));
        const double db = bass_level_db_value(config_get_double("audio", "bass_level_db", kBassLevelDefaultDb));
        if (bass_ && hz == hz_ && db == db_) return;
        bass_.emplace(rate_, hz, db);
        hz_ = hz;
        db_ = db;
        NXLOG_I("audio", "bass management: %.0f Hz crossover, %+.1f dB into LFE", hz, db);
    }

    std::shared_ptr<AudioSink> inner_;
    std::mutex mu_;   // serializes open, close and write from different guest threads
    std::atomic<bool> open_{false};
    std::optional<BassManager> bass_;
    std::vector<int16_t> pcm_;
    uint32_t rate_ = 0, channels_ = 0;
    uint32_t check_in_ = 0;   // frames until the settings are read again
    double hz_ = 0.0, db_ = 0.0;
    bool told_ = false;
};
}  // namespace

std::shared_ptr<AudioSink> make_bass_sink(std::shared_ptr<AudioSink> inner) {
    if (!inner) inner = std::make_shared<NullSink>();
    return std::make_shared<BassSink>(std::move(inner));
}

}  // namespace nxrt::audio
