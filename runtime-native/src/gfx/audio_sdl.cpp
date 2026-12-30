// SPDX-License-Identifier: GPL-3.0-or-later
// Native Linux SDL3 AudioSink (PipeWire / PulseAudio / ALSA) for audout & audren.
#ifndef _WIN32
#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "nxrt/audio_sdl_opts.h"
#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "nxrt/log.h"

namespace nxrt::audio {

using LinuxSinkFactory = std::shared_ptr<AudioSink> (*)();
void register_linux_audio_sink(LinuxSinkFactory fn);

namespace {

constexpr const char* kTag = "audio.sdl";

// Initialises SDL's audio subsystem on first use. platform.cpp initialises video/events/input only,
// because the sink may be asked for before or after the window. SDL documents SDL_InitSubSystem as a
// main-thread call; the boot's F1 page and the first sink open both run there, and the mutex keeps a
// concurrent first call from initialising twice.
std::mutex g_sdl_audio_mu;
bool ensure_sdl_audio_init() {
    std::lock_guard<std::mutex> lk(g_sdl_audio_mu);
    if (SDL_WasInit(SDL_INIT_AUDIO)) return true;
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        NXLOG_W(kTag, "SDL_InitSubSystem(AUDIO) failed: %s", SDL_GetError());
        return false;
    }
    const char* driver = SDL_GetCurrentAudioDriver();
    NXLOG_I(kTag, "SDL audio subsystem up: driver %s (%d available; PipeWire/PulseAudio/ALSA are chosen by SDL)",
            driver ? driver : "?", SDL_GetNumAudioDrivers());
    return true;
}

std::string ascii_lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

// Resolves [audio] device to an SDL playback device: "default"/empty is SDL's own default (the
// system's current default output, whatever backend serves it); otherwise an exact name, a
// case-insensitive substring, or the numeric SDL device id. The F1 Audio page and the launcher
// store the friendly name, so the name paths are the ones used in practice.
SDL_AudioDeviceID resolve_output_device(const std::string& want, std::string* picked) {
    *picked = "system default";
    if (want.empty() || want == "default") return SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    int count = 0;
    SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&count);
    if (!ids) {
        NXLOG_W(kTag, "SDL_GetAudioPlaybackDevices failed while resolving \"%s\": %s", want.c_str(), SDL_GetError());
        return SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    }
    const std::string needle = ascii_lower(want);
    SDL_AudioDeviceID chosen = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    bool found = false;
    auto consider = [&](SDL_AudioDeviceID id, bool substring) {
        const char* name = SDL_GetAudioDeviceName(id);
        if (!name || !*name) return false;
        const std::string n = name;
        const bool hit = substring ? ascii_lower(n).find(needle) != std::string::npos
                                   : (n == want || ascii_lower(n) == needle || std::to_string(id) == want);
        if (!hit) return false;
        chosen = id;
        *picked = n;
        return true;
    };
    for (int i = 0; i < count && !found; ++i) found = consider(ids[i], false);
    for (int i = 0; i < count && !found; ++i) found = consider(ids[i], true);
    SDL_free(ids);
    if (!found)
        NXLOG_W(kTag, "[audio] device \"%s\" is not an SDL playback device: using the system default", want.c_str());
    return chosen;
}

// SDL returns NULL for the default identity channel map. A NULL returned with a new SDL error is an unverified
// map and fails closed. A returned map is checked for a six-entry 5.1 order that keeps LFE at index 3.
bool stream_channel_map_preserves_lfe(SDL_AudioStream* stream, bool output) {
    SDL_ClearError();
    int count = 0;
    int* map = output ? SDL_GetAudioStreamOutputChannelMap(stream, &count)
                      : SDL_GetAudioStreamInputChannelMap(stream, &count);
    const char* error = SDL_GetError();
    const bool query_error = error && *error;
    const bool ok = sdl_channel_map_preserves_lfe(map, count, query_error);
    if (map) SDL_free(map);
    return ok;
}

bool device_channel_map_preserves_lfe(SDL_AudioDeviceID device) {
    if (!device) return false;
    SDL_ClearError();
    int count = 0;
    int* map = SDL_GetAudioDeviceChannelMap(device, &count);
    const char* error = SDL_GetError();
    const bool query_error = error && *error;
    const bool ok = sdl_channel_map_preserves_lfe(map, count, query_error);
    if (map) SDL_free(map);
    return ok;
}

// The F1 Audio page and list_output_devices() see the same physical playback devices SDL opens.
std::vector<OutputDevice> list_sdl_output_devices() {
    std::vector<OutputDevice> out;
    if (!ensure_sdl_audio_init()) return out;
    int count = 0;
    SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&count);
    if (!ids) {
        NXLOG_W(kTag, "SDL_GetAudioPlaybackDevices failed: %s", SDL_GetError());
        return out;
    }
    const char* default_name = SDL_GetAudioDeviceName(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK);
    bool marked_default = false;
    for (int i = 0; i < count; ++i) {
        const char* name = SDL_GetAudioDeviceName(ids[i]);
        if (!name || !*name) continue;
        OutputDevice d;
        d.name = name;
        d.id = std::to_wstring(ids[i]);   // Linux: the numeric id; F1 and the ini carry the name
        if (!marked_default && default_name && d.name == default_name) {
            d.is_default = true;
            marked_default = true;
        }
        out.push_back(std::move(d));
    }
    SDL_free(ids);
    return out;
}

class SdlAudioSink final : public AudioSink {
public:
    ~SdlAudioSink() override { close(); }

    bool open(uint32_t sample_rate, uint32_t channels) override {
        std::lock_guard<std::mutex> lk(mu_);
        close_locked();
        if (!sample_rate || !channels) return false;
        if (!ensure_sdl_audio_init()) return false;
        SDL_AudioSpec spec{};
        spec.format = SDL_AUDIO_S16;
        spec.channels = static_cast<int>(channels);
        spec.freq = static_cast<int>(sample_rate);
        std::string device_name;
        const std::string want = config_get_str("audio", "device", "default");
        const SDL_AudioDeviceID device = resolve_output_device(want, &device_name);
        stream_ = SDL_OpenAudioDeviceStream(device, &spec, nullptr, nullptr);
        if (!stream_) {
            NXLOG_W(kTag, "SDL_OpenAudioDeviceStream(\"%s\", %u Hz, %u ch) failed: %s", device_name.c_str(), sample_rate, channels,
                    SDL_GetError());
            return false;
        }
        resolved_device_ = device;
        rate_ = sample_rate;
        channels_ = channels;
        started_ = false;
        const bool lfe = layout_has_lfe_locked();
        const int64_t preroll_ms = sdl_preroll_ms_clamped(config_get_int("audio", "sdl_preroll_ms", kSdlPrerollDefaultMs));
        const int64_t headroom_ms = sdl_headroom_ms_clamped(config_get_int("audio", "sdl_headroom_ms", kSdlHeadroomDefaultMs));
        preroll_frames_ = sdl_frames_for_ms(sample_rate, preroll_ms);
        headroom_frames_ = sdl_frames_for_ms(sample_rate, headroom_ms);
        last_gain_ = effective_volume();
        last_gain_valid_ = true;
        SDL_SetAudioStreamGain(stream_, last_gain_);
        queue_preroll_locked();
        SDL_ResumeAudioStreamDevice(stream_);
        const char* driver = SDL_GetCurrentAudioDriver();
        NXLOG_I(kTag,
                "SDL3 audio open: driver %s, device \"%s\", %u Hz, %u ch, headroom %.1f ms, preroll %.1f ms; current 5.1 layout with LFE: %s",
                driver ? driver : "?", device_name.c_str(), sample_rate, channels,
                static_cast<double>(headroom_frames_) * 1000.0 / sample_rate,
                static_cast<double>(preroll_frames_) * 1000.0 / sample_rate, lfe ? "yes" : "no");
        return true;
    }

    void close() override {
        std::lock_guard<std::mutex> lk(mu_);
        close_locked();
    }

    uint32_t write(const int16_t* pcm, uint32_t frames) override {
        if (!pcm || !frames) return 0;
        std::lock_guard<std::mutex> lk(mu_);
        if (!stream_ || !channels_) return 0;
        frames_written_.fetch_add(frames, std::memory_order_relaxed);
        const float gain = effective_volume();
        if (!last_gain_valid_ || sdl_gain_changed(gain, last_gain_)) {
            SDL_SetAudioStreamGain(stream_, gain);
            last_gain_ = gain;
            last_gain_valid_ = true;
        }
        uint32_t raw_before = raw_queued_locked();
        if (started_ && raw_before == 0) {
            underruns_.fetch_add(1, std::memory_order_relaxed);
            queue_preroll_locked();
            raw_before = raw_queued_locked();
        }
        // Cap the raw host queue at ~250 ms so latency never runs away if guest submits bursts.
        const uint32_t max_q = std::max<uint32_t>(rate_ / 4, 4096u);
        if (raw_before >= max_q) {
            frames_dropped_.fetch_add(frames, std::memory_order_relaxed);
            return 0;
        }
        const uint32_t take = std::min(frames, max_q - raw_before);
        const int bytes = static_cast<int>(take * channels_ * sizeof(int16_t));
        if (!SDL_PutAudioStreamData(stream_, pcm, bytes)) {
            frames_dropped_.fetch_add(frames, std::memory_order_relaxed);
            return 0;
        }
        started_ = true;
        frames_accepted_.fetch_add(take, std::memory_order_relaxed);
        if (take < frames) frames_dropped_.fetch_add(frames - take, std::memory_order_relaxed);
        const uint32_t raw_after = raw_before + take;
        update_bounds(raw_after);
        return take;
    }

    uint32_t queued_frames() override {
        std::lock_guard<std::mutex> lk(mu_);
        return sdl_guest_queued_frames(raw_queued_locked(), headroom_frames_);
    }

    uint32_t buffered_frames() override {
        std::lock_guard<std::mutex> lk(mu_);
        return raw_queued_locked();
    }

    bool has_device_clock() const override { return true; }
    bool has_subwoofer() const override {
        std::lock_guard<std::mutex> lk(mu_);
        return layout_has_lfe_locked();
    }
    const char* name() const override { return "sdl3"; }

    SinkStats stats() override {
        SinkStats s;
        s.frames_written = frames_written_.load(std::memory_order_relaxed);
        s.frames_accepted = frames_accepted_.load(std::memory_order_relaxed);
        s.frames_dropped = frames_dropped_.load(std::memory_order_relaxed);
        s.underruns = underruns_.load(std::memory_order_relaxed);
        s.queued_peak_frames = queue_peak_.load(std::memory_order_relaxed);
        const uint32_t low = queue_low_.load(std::memory_order_relaxed);
        s.queued_low_frames = low == 0xffffffffu ? 0 : low;
        s.sample_rate = rate_;
        return s;
    }

private:
    // Checks the resolved playback device, the currently bound logical device, the stream formats and all three
    // channel maps. The bass layer calls has_subwoofer() from its settings poll, not from write(); a missing device,
    // failed query, stereo or headphone migration, downmix or map error fails closed.
    bool layout_has_lfe_locked() const {
        if (!stream_ || channels_ != 6) return false;
        const SDL_AudioDeviceID opened = SDL_GetAudioStreamDevice(stream_);
        SdlLayoutFacts facts;
        facts.requested_channels = channels_;
        SDL_AudioSpec resolved_spec{};
        if (resolved_device_ && SDL_GetAudioDeviceFormat(resolved_device_, &resolved_spec, nullptr)) {
            facts.resolved_device_format_ok = true;
            facts.resolved_device_channels = resolved_spec.channels > 0 ? static_cast<uint32_t>(resolved_spec.channels) : 0;
        }
        facts.opened_device_present = opened != 0;
        SDL_AudioSpec device_spec{};
        if (facts.opened_device_present && SDL_GetAudioDeviceFormat(opened, &device_spec, nullptr)) {
            facts.device_format_ok = true;
            facts.opened_device_channels = device_spec.channels > 0 ? static_cast<uint32_t>(device_spec.channels) : 0;
        }
        SDL_AudioSpec input_spec{}, output_spec{};
        if (SDL_GetAudioStreamFormat(stream_, &input_spec, &output_spec)) {
            facts.stream_format_ok = true;
            facts.stream_input_channels = input_spec.channels > 0 ? static_cast<uint32_t>(input_spec.channels) : 0;
            facts.stream_output_channels = output_spec.channels > 0 ? static_cast<uint32_t>(output_spec.channels) : 0;
        }
        if (!sdl_layout_is_51(facts)) return false;
        if (!stream_channel_map_preserves_lfe(stream_, true)) return false;
        if (!stream_channel_map_preserves_lfe(stream_, false)) return false;
        return device_channel_map_preserves_lfe(opened);
    }

    void close_locked() {
        if (stream_) {
            SDL_DestroyAudioStream(stream_);
            stream_ = nullptr;
        }
        resolved_device_ = 0;
        started_ = false;
        last_gain_valid_ = false;
        preroll_frames_ = 0;
        headroom_frames_ = 0;
    }

    void queue_preroll_locked() {
        if (!stream_ || !channels_) return;
        const uint32_t target = sdl_initial_silence_frames(headroom_frames_, preroll_frames_);
        const uint32_t raw = raw_queued_locked();
        if (raw >= target) return;
        const uint32_t add = target - raw;
        const size_t samples = static_cast<size_t>(add) * channels_;
        const std::vector<int16_t> silence(samples, 0);
        const int bytes = static_cast<int>(samples * sizeof(int16_t));
        if (bytes > 0 && SDL_PutAudioStreamData(stream_, silence.data(), bytes)) update_bounds(raw_queued_locked());
    }

    uint32_t raw_queued_locked() const {
        if (!stream_ || !channels_) return 0;
        const int bytes = SDL_GetAudioStreamQueued(stream_);
        if (bytes <= 0) return 0;
        return static_cast<uint32_t>(bytes) / (channels_ * sizeof(int16_t));
    }

    void update_bounds(uint32_t q) {
        uint32_t p = queue_peak_.load(std::memory_order_relaxed);
        while (q > p && !queue_peak_.compare_exchange_weak(p, q, std::memory_order_relaxed)) {}
        uint32_t l = queue_low_.load(std::memory_order_relaxed);
        while (q < l && !queue_low_.compare_exchange_weak(l, q, std::memory_order_relaxed)) {}
    }

    mutable std::mutex mu_;
    SDL_AudioStream* stream_ = nullptr;
    SDL_AudioDeviceID resolved_device_ = 0;
    uint32_t rate_ = 0;
    uint32_t channels_ = 0;
    uint32_t preroll_frames_ = 0;
    uint32_t headroom_frames_ = 0;
    bool started_ = false;
    float last_gain_ = 0.0f;
    bool last_gain_valid_ = false;
    std::atomic<uint64_t> frames_written_{0};
    std::atomic<uint64_t> frames_accepted_{0};
    std::atomic<uint64_t> frames_dropped_{0};
    std::atomic<uint64_t> underruns_{0};
    std::atomic<uint32_t> queue_peak_{0};
    std::atomic<uint32_t> queue_low_{0xffffffffu};
};

std::shared_ptr<AudioSink> make_sdl_audio_sink() {
    return std::make_shared<SdlAudioSink>();
}

}  // namespace

void ensure_sdl_audio_sink_registered() {
    register_linux_audio_sink(&make_sdl_audio_sink);
    register_linux_audio_device_enumerator(&list_sdl_output_devices);
}

// The Linux sink accessor: install the factory/enumerator, then select. It is defined here (not in
// src/services/audio_sink.cpp) so a native boot's existing call to nxrt::audio::sink() is an
// undefined reference before the runtime archives are scanned and pulls this member from
// libnxrt_gfx.a; that is how the archive order in build_native_boot.sh resolves it.
std::shared_ptr<AudioSink> sink_impl();

std::shared_ptr<AudioSink> sink() {
    ensure_sdl_audio_sink_registered();
    return sink_impl();
}

}  // namespace nxrt::audio
#endif
