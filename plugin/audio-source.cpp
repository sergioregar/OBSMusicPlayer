#include "audio-source.hpp"
#include "music-ffi.h"

#include <obs-module.h>
#include <util/platform.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

namespace obsmp {
namespace {

constexpr const char *kAudioSourceId = "obs_music_player_audio";
constexpr const char *kPrimaryMixerName = "Music Player";
constexpr const char *kFallbackMixerName = "OBS Music Player";
constexpr uint32_t kFirstGlobalChannel = 10;

std::mutex g_sourcesMutex;
std::vector<obs_source_t *> g_activeSources;

// Dedicated global output channel state (accessed on OBS UI thread)
int g_boundChannel = -1;
obs_source_t *g_globalSource = nullptr;

struct MusicAudioContext {
    obs_source_t *source = nullptr;
};

void onPcmFromRust(const float *samples, uint32_t frames, uint16_t channels, uint32_t sample_rate)
{
    if (!samples || frames == 0 || sample_rate == 0)
        return;

    std::lock_guard<std::mutex> lock(g_sourcesMutex);
    if (g_activeSources.empty())
        return;

    struct obs_source_audio audio = {};
    audio.data[0] = reinterpret_cast<const uint8_t *>(samples);
    audio.frames = frames;
    audio.speakers = (channels == 1) ? SPEAKERS_MONO : SPEAKERS_STEREO;
    audio.format = AUDIO_FORMAT_FLOAT;
    audio.samples_per_sec = sample_rate;
    audio.timestamp = os_gettime_ns();

    for (obs_source_t *src : g_activeSources) {
        if (src) {
            obs_source_output_audio(src, &audio);
        }
    }
}

const char *sourceGetName(void *)
{
    return kFallbackMixerName;
}

void *sourceCreate(obs_data_t *, obs_source_t *source)
{
    auto *ctx = new MusicAudioContext();
    ctx->source = source;
    {
        std::lock_guard<std::mutex> lock(g_sourcesMutex);
        g_activeSources.push_back(source);
    }
    return ctx;
}

void sourceDestroy(void *data)
{
    auto *ctx = static_cast<MusicAudioContext *>(data);
    if (!ctx)
        return;
    {
        std::lock_guard<std::mutex> lock(g_sourcesMutex);
        g_activeSources.erase(
            std::remove(g_activeSources.begin(), g_activeSources.end(), ctx->source),
            g_activeSources.end());
    }
    delete ctx;
}

obs_source_t *acquireOrCreateMixerSource()
{
    // Reuse an existing "Music Player" source if it belongs to us so saved Audio Mixer
    // volume, mute state, filters, and track assignments persist across restarts.
    for (const char *candidate : {kPrimaryMixerName, kFallbackMixerName}) {
        obs_source_t *existing = obs_get_source_by_name(candidate);
        if (existing) {
            const char *id = obs_source_get_id(existing);
            if (id && std::strcmp(id, kAudioSourceId) == 0) {
                return existing; // caller owns reference
            }
            obs_source_release(existing);
        }
    }

    // Pick a free display name that doesn't collide with an unrelated source.
    const char *chosenName = kPrimaryMixerName;
    if (obs_source_t *collision = obs_get_source_by_name(kPrimaryMixerName)) {
        obs_source_release(collision);
        chosenName = kFallbackMixerName;
    }

    return obs_source_create(kAudioSourceId, chosenName, nullptr, nullptr);
}

int findFreeOutputChannel()
{
    for (uint32_t ch = kFirstGlobalChannel; ch < MAX_CHANNELS; ++ch) {
        obs_source_t *occ = obs_get_output_source(ch);
        if (!occ) {
            return static_cast<int>(ch);
        }
        obs_source_release(occ);
    }
    return -1;
}

} // namespace

void registerAudioSource()
{
    obsmp_set_pcm_callback(&onPcmFromRust);

    struct obs_source_info info = {};
    info.id = kAudioSourceId;
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_AUDIO;
    info.icon_type = OBS_ICON_TYPE_AUDIO_OUTPUT;
    info.get_name = sourceGetName;
    info.create = sourceCreate;
    info.destroy = sourceDestroy;

    obs_register_source(&info);
}

void ensureDedicatedMixerSource()
{
    if (g_boundChannel >= 0 && g_globalSource) {
        obs_source_t *cur = obs_get_output_source(static_cast<uint32_t>(g_boundChannel));
        const bool same = (cur == g_globalSource);
        if (cur) {
            obs_source_release(cur);
        }
        if (same && !obs_source_removed(g_globalSource)) {
            return;
        }
        detachDedicatedMixerSource();
    }

    obs_source_t *src = acquireOrCreateMixerSource();
    if (!src) {
        blog(LOG_WARNING, "[obs_music_player] Failed to create dedicated Music Player mixer source.");
        return;
    }

    const int ch = findFreeOutputChannel();
    if (ch < 0) {
        blog(LOG_WARNING, "[obs_music_player] No free OBS global output channel for Music Player.");
        obs_source_release(src);
        return;
    }

    // Bind to global output channel so "Music Player" automatically appears in OBS Audio Mixer
    // across all scenes without needing manual scene source setup.
    obs_set_output_source(static_cast<uint32_t>(ch), src);
    g_boundChannel = ch;
    g_globalSource = src;

    blog(LOG_INFO, "[obs_music_player] Mounted dedicated Audio Mixer track '%s' on channel %d.",
         obs_source_get_name(src), ch);
}

void disableObsMixerMonitoring()
{
    if (!g_globalSource)
        return;

    bool changed = false;

    // OBS 33+ introduced obs_source_{get,set}_monitoring_enabled. Resolve dynamically so the same
    // DLL loads cleanly on OBS Studio 30, 31, 32, and 33.
    using GetMonEnabledFn = bool (*)(const obs_source_t *);
    using SetMonEnabledFn = void (*)(obs_source_t *, bool);
    static HMODULE obsMod = GetModuleHandleW(L"obs.dll");
    static auto getMonEnabled = obsMod
        ? reinterpret_cast<GetMonEnabledFn>(GetProcAddress(obsMod, "obs_source_get_monitoring_enabled"))
        : nullptr;
    static auto setMonEnabled = obsMod
        ? reinterpret_cast<SetMonEnabledFn>(GetProcAddress(obsMod, "obs_source_set_monitoring_enabled"))
        : nullptr;

    if (getMonEnabled && setMonEnabled && getMonEnabled(g_globalSource)) {
        setMonEnabled(g_globalSource, false);
        changed = true;
    }

    // OBS 30-32 (and legacy monitoring mode on OBS 33)
    if (obs_source_get_monitoring_type(g_globalSource) != OBS_MONITORING_TYPE_NONE) {
        obs_source_set_monitoring_type(g_globalSource, OBS_MONITORING_TYPE_NONE);
        changed = true;
    }

    if (changed) {
        blog(LOG_INFO,
             "[obs_music_player] Disabled OBS Audio Monitoring on 'Music Player' so dock Output device controls local listening.");
    }
}

void detachDedicatedMixerSource()
{
    const bool wasBound = (g_boundChannel >= 0 || g_globalSource != nullptr);
    const int prevCh = g_boundChannel;

    if (g_boundChannel >= 0) {
        obs_source_t *cur = obs_get_output_source(static_cast<uint32_t>(g_boundChannel));
        if (cur == g_globalSource) {
            obs_set_output_source(static_cast<uint32_t>(g_boundChannel), nullptr);
        }
        if (cur) {
            obs_source_release(cur);
        }
        g_boundChannel = -1;
    }

    if (g_globalSource) {
        obs_source_release(g_globalSource);
        g_globalSource = nullptr;
    }

    if (wasBound) {
        blog(LOG_INFO,
             "[obs_music_player] Detached dedicated Audio Mixer track from channel %d.", prevCh);
    }
}

void shutdownAudioSource()
{
    obsmp_set_pcm_callback(nullptr);
    detachDedicatedMixerSource();
    std::lock_guard<std::mutex> lock(g_sourcesMutex);
    g_activeSources.clear();
}

} // namespace obsmp
