#pragma once

#include <QString>

namespace obsmp {

struct UpdateInfo {
    QString currentVersion;
    QString latestVersion;
    QString downloadUrl;
    QString releaseUrl;
    QString releaseNotes;
};

/// Check GitHub Releases once in the background after OBS loads.
/// When a newer release is available (and not skipped), shows a clean native OBS
/// update dialog and displays a subtle update strip inside the Music Player dock.
void startBackgroundUpdateCheck();
void shutdownUpdateChecker();

} // namespace obsmp
