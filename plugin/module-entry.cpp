#include "audio-source.hpp"
#include "desktop-exclude-source.hpp"
#include "music-ffi.h"
#include "player-dock.hpp"
#include "update-ui.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs_music_player", "en-US")

MODULE_EXPORT const char *obs_module_name(void)
{
    return "OBS Music Player";
}

MODULE_EXPORT const char *obs_module_description(void)
{
    return "Built-in YouTube Music search and playback panel for OBS Studio 30-33";
}

namespace {

void onFrontendEvent(enum obs_frontend_event event, void *)
{
    switch (event) {
    case OBS_FRONTEND_EVENT_FINISHED_LOADING:
        obsmp::MusicPlayerDockController::shared().onFinishedLoading();
        obsmp::startBackgroundUpdateCheck();
        break;
    case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
        obsmp::detachDedicatedMixerSource();
        break;
    case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
        obsmp::MusicPlayerDockController::shared().syncMixerForDockState();
        break;
    case OBS_FRONTEND_EVENT_EXIT:
        obsmp::shutdownUpdateChecker();
        obsmp::MusicPlayerDockController::shared().shutdown(false);
        obsmp::shutdownAudioSource();
        obsmp_shutdown();
        break;
    default:
        break;
    }
}

} // namespace

bool obs_module_load(void)
{
    if (!obsmp_init()) {
        blog(LOG_ERROR, "[obs_music_player] Failed to initialize Rust music engine.");
        return false;
    }

    obsmp::registerAudioSource();
    obsmp::registerDesktopExcludeSource();
    // Register dock during module load so OBS Studio's native RestoreDocks() properly saves
    // and restores its docked position and open/closed state across launches.
    obsmp::MusicPlayerDockController::shared().registerDockOnLoad();
    obs_frontend_add_event_callback(onFrontendEvent, nullptr);
    blog(LOG_INFO, "[obs_music_player] Loaded OBS Music Player v0.8.1");
    return true;
}

void obs_module_unload(void)
{
    obs_frontend_remove_event_callback(onFrontendEvent, nullptr);
    obsmp::shutdownUpdateChecker();
    obsmp::MusicPlayerDockController::shared().shutdown(true);
    obsmp::shutdownAudioSource();
    obsmp_shutdown();
}
