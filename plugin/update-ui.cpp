#include "update-ui.hpp"
#include "music-ffi.h"
#include "player-dock.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>

#include <QApplication>
#include <QDesktopServices>
#include <QDialog>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMetaObject>
#include <QPushButton>
#include <QSettings>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>
#include <atomic>
#include <string>
#include <thread>

namespace obsmp {
namespace {

std::atomic<bool> g_updateStarted{false};
std::atomic<bool> g_updateShutdown{false};

void showNativeUpdateDialog(const UpdateInfo &info)
{
    auto *parent = static_cast<QWidget *>(obs_frontend_get_main_window());
    auto *dlg = new QDialog(parent);
    dlg->setAttribute(Qt::WA_DeleteOnClose, true);
    dlg->setWindowTitle(QStringLiteral("OBS Music Player Update Available"));
    dlg->setMinimumWidth(400);

    auto *root = new QVBoxLayout(dlg);
    root->setContentsMargins(16, 14, 16, 14);
    root->setSpacing(10);

    auto *headline = new QLabel(
        QStringLiteral("<b>OBS Music Player v%1</b> is available (installed: v%2).")
            .arg(info.latestVersion, info.currentVersion),
        dlg);
    headline->setWordWrap(true);
    root->addWidget(headline);

    auto *hint = new QLabel(
        QStringLiteral("Close OBS Studio before running the new installer to update."), dlg);
    hint->setWordWrap(true);
    hint->setStyleSheet(QStringLiteral("color: #9aa4b2; font-size: 12px;"));
    root->addWidget(hint);

    if (!info.releaseNotes.trimmed().isEmpty()) {
        QString snippet = info.releaseNotes.trimmed();
        if (snippet.size() > 260) {
            snippet = snippet.left(257).trimmed() + QStringLiteral("...");
        }
        auto *notes = new QLabel(snippet, dlg);
        notes->setWordWrap(true);
        notes->setStyleSheet(QStringLiteral(
            "padding: 8px 10px; border: 1px solid rgba(255,255,255,0.12); border-radius: 4px; "
            "font-size: 11px; color: #d0d7de;"));
        root->addWidget(notes);
    }

    auto *btnRow = new QHBoxLayout();
    btnRow->setSpacing(8);

    auto *skipBtn = new QPushButton(QStringLiteral("Skip Version"), dlg);
    skipBtn->setAutoDefault(false);
    QObject::connect(skipBtn, &QPushButton::clicked, dlg, [dlg, ver = info.latestVersion]() {
        QSettings settings(QStringLiteral("sergioregar"), QStringLiteral("OBSMusicPlayer"));
        settings.setValue(QStringLiteral("skipped_update_version"), ver);
        MusicPlayerDockController::shared().clearUpdateBanner();
        dlg->close();
    });
    btnRow->addWidget(skipBtn);

    btnRow->addStretch();

    auto *laterBtn = new QPushButton(QStringLiteral("Remind Later"), dlg);
    laterBtn->setAutoDefault(false);
    QObject::connect(laterBtn, &QPushButton::clicked, dlg, &QDialog::close);
    btnRow->addWidget(laterBtn);

    auto *dlBtn = new QPushButton(QStringLiteral("Download Update"), dlg);
    dlBtn->setDefault(true);
    dlBtn->setStyleSheet(QStringLiteral("font-weight: bold;"));
    QObject::connect(dlBtn, &QPushButton::clicked, dlg, [dlg, url = info.downloadUrl]() {
        QDesktopServices::openUrl(QUrl(url));
        dlg->close();
    });
    btnRow->addWidget(dlBtn);

    root->addLayout(btnRow);
    dlg->show();
    dlg->raise();
    dlg->activateWindow();
}

} // namespace

void startBackgroundUpdateCheck()
{
    if (g_updateShutdown.load() || g_updateStarted.exchange(true))
        return;

    QSettings settings(QStringLiteral("sergioregar"), QStringLiteral("OBSMusicPlayer"));
    const QString skipped =
        settings.value(QStringLiteral("skipped_update_version"), QString()).toString();
    const QByteArray skippedUtf8 = skipped.toUtf8();
    std::string skippedStd(skippedUtf8.constData(), static_cast<size_t>(skippedUtf8.size()));

    std::thread([skippedStd = std::move(skippedStd)]() {
        char *raw = obsmp_check_update(skippedStd.c_str());
        std::string payload;
        if (raw) {
            payload.assign(raw);
            obsmp_free_string(raw);
        }

        if (g_updateShutdown.load() || payload.empty() || !QApplication::instance())
            return;

        QMetaObject::invokeMethod(
            QApplication::instance(),
            [payload = std::move(payload)]() {
                if (g_updateShutdown.load())
                    return;

                QJsonParseError pe{};
                QJsonDocument doc = QJsonDocument::fromJson(
                    QByteArray(payload.data(), static_cast<int>(payload.size())), &pe);
                if (pe.error != QJsonParseError::NoError || !doc.isObject())
                    return;

                const QJsonObject env = doc.object();
                if (!env.value(QStringLiteral("ok")).toBool(false))
                    return;

                const QJsonObject data = env.value(QStringLiteral("data")).toObject();
                if (!data.value(QStringLiteral("update_available")).toBool(false))
                    return;

                UpdateInfo info;
                info.currentVersion = data.value(QStringLiteral("current_version")).toString();
                info.latestVersion = data.value(QStringLiteral("latest_version")).toString();
                info.downloadUrl = data.value(QStringLiteral("download_url")).toString();
                info.releaseUrl = data.value(QStringLiteral("release_url")).toString();
                info.releaseNotes = data.value(QStringLiteral("release_notes")).toString();

                if (info.latestVersion.isEmpty() || info.downloadUrl.isEmpty())
                    return;

                blog(LOG_INFO,
                     "[obs_music_player] Update available: v%s -> v%s",
                     info.currentVersion.toUtf8().constData(),
                     info.latestVersion.toUtf8().constData());

                MusicPlayerDockController::shared().showUpdateBanner(info.latestVersion,
                                                                     info.downloadUrl);
                showNativeUpdateDialog(info);
            },
            Qt::QueuedConnection);
    }).detach();
}

void shutdownUpdateChecker()
{
    g_updateShutdown.store(true);
}

} // namespace obsmp
