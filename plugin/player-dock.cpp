#include "player-dock.hpp"
#include "audio-source.hpp"
#include "desktop-exclude-source.hpp"
#include "music-ffi.h"

#include <obs-frontend-api.h>
#include <obs-module.h>

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDesktopServices>
#include <QDockWidget>
#include <QDropEvent>
#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QMetaObject>
#include <QPushButton>
#include <QSettings>
#include <QShowEvent>
#include <QSlider>
#include <QTabWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <thread>

namespace obsmp {
namespace {

constexpr const char *kDockId = "obs_music_player_dock";
constexpr const char *kDockTitle = "Music Player";
constexpr const char *kMuteOutputId = "__mute__";
constexpr int kPollMs = 200;

std::mutex g_activeWidgetMutex;
MusicPlayerDockWidget *g_activeWidget = nullptr;

struct RpcResult {
    bool ok = false;
    QJsonValue data;
    QString error;
};

RpcResult parseRpcJson(const std::string &raw)
{
    RpcResult out;
    if (raw.empty()) {
        out.error = QStringLiteral("Empty response from music engine");
        return out;
    }
    QByteArray bytes(raw.data(), static_cast<int>(raw.size()));

    QJsonParseError pe{};
    QJsonDocument doc = QJsonDocument::fromJson(bytes, &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        out.error = QStringLiteral("Invalid JSON response from music engine");
        return out;
    }
    const QJsonObject obj = doc.object();
    out.ok = obj.value(QStringLiteral("ok")).toBool(false);
    out.data = obj.value(QStringLiteral("data"));
    out.error = obj.value(QStringLiteral("error")).toString();
    return out;
}

RpcResult takeRpc(char *raw)
{
    if (!raw) {
        RpcResult out;
        out.error = QStringLiteral("Empty response from music engine");
        return out;
    }
    std::string copy(raw);
    obsmp_free_string(raw);
    return parseRpcJson(copy);
}

QString listStyleSheet()
{
    return QStringLiteral(
        "QListWidget { border: 1px solid rgba(255,255,255,0.08); border-radius: 4px; }"
        "QListWidget::item { border-bottom: 1px solid rgba(255,255,255,0.05); padding: 2px; }"
        "QScrollBar:vertical { width: 6px; background: transparent; }"
        "QScrollBar::handle:vertical { background: rgba(255,255,255,0.22); border-radius: 3px; min-height: 24px; }"
        "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0px; }");
}

} // namespace

// ---------- QueueListWidget ----------

QueueListWidget::QueueListWidget(QWidget *parent) : QListWidget(parent)
{
    setUniformItemSizes(false);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setSelectionMode(QAbstractItemView::SingleSelection);
    setDragEnabled(true);
    setAcceptDrops(true);
    setDropIndicatorShown(true);
    setDefaultDropAction(Qt::MoveAction);
    setDragDropMode(QAbstractItemView::InternalMove);
    setDragDropOverwriteMode(false);
    setStyleSheet(listStyleSheet());
}

void QueueListWidget::dropEvent(QDropEvent *event)
{
    const int fromRow = currentRow();
    QListWidget::dropEvent(event);

    if (fromRow < 0)
        return;

    int toRow = -1;
    for (int r = 0; r < count(); ++r) {
        if (QListWidgetItem *it = item(r)) {
            if (it->data(Qt::UserRole).toInt() == fromRow) {
                toRow = r;
                break;
            }
        }
    }

    if (toRow >= 0) {
        // Defer one tick so Qt finishes internal drop cleanup before refreshing row widgets.
        QTimer::singleShot(0, this, [this, fromRow, toRow]() { emit itemReordered(fromRow, toRow); });
    }
}

MusicPlayerDockWidget::MusicPlayerDockWidget(QWidget *parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("obsMusicPlayerDockView"));
    setMinimumSize(220, 200);

    {
        std::lock_guard<std::mutex> lock(g_activeWidgetMutex);
        g_activeWidget = this;
    }

    buildLayout();

    QSettings settings(QStringLiteral("sergioregar"), QStringLiteral("OBSMusicPlayer"));
    const QString savedDevice = settings.value(QStringLiteral("output_device"), QString()).toString();
    const int savedVol = std::clamp(settings.value(QStringLiteral("listen_volume"), 70).toInt(), 0, 100);
    const int savedLoop = std::clamp(settings.value(QStringLiteral("loop_mode"), 0).toInt(), 0, 2);

    refreshOutputDevices(savedDevice);
    volumeSlider_->setValue(savedVol);
    volumeLabel_->setText(QStringLiteral("%1%").arg(savedVol));
    obsmp_set_volume(static_cast<float>(savedVol) / 100.0f);

    loopMode_ = static_cast<uint8_t>(savedLoop);
    obsmp_set_loop_mode(loopMode_);
    updateLoopButtonUi();

    refreshQueueList();

    pollTimer_ = new QTimer(this);
    pollTimer_->setInterval(kPollMs);
    connect(pollTimer_, &QTimer::timeout, this, &MusicPlayerDockWidget::onPollState);
    pollTimer_->start();
}

MusicPlayerDockWidget::~MusicPlayerDockWidget()
{
    ++searchGen_;
    {
        std::lock_guard<std::mutex> lock(g_activeWidgetMutex);
        if (g_activeWidget == this) {
            g_activeWidget = nullptr;
        }
    }
    if (pollTimer_) {
        pollTimer_->stop();
    }
}

QSize MusicPlayerDockWidget::sizeHint() const
{
    return QSize(330, 560);
}

void MusicPlayerDockWidget::showUpdateBanner(const QString &version, const QString &downloadUrl)
{
    updateDownloadUrl_ = downloadUrl;
    if (updateLabel_) {
        updateLabel_->setText(QStringLiteral("Update v%1 available").arg(version));
        updateLabel_->setToolTip(QStringLiteral("OBS Music Player v%1 is available").arg(version));
    }
    if (updateBanner_) {
        updateBanner_->setVisible(true);
    }
}

void MusicPlayerDockWidget::clearUpdateBanner()
{
    updateDownloadUrl_.clear();
    if (updateBanner_) {
        updateBanner_->setVisible(false);
    }
}

bool MusicPlayerDockWidget::event(QEvent *ev)
{
    if (ev && ev->type() == static_cast<QEvent::Type>(QEvent::User + QEvent::Close)) {
        MusicPlayerDockController::shared().onDockClosedByUser();
    }
    return QWidget::event(ev);
}

void MusicPlayerDockWidget::showEvent(QShowEvent *ev)
{
    QWidget::showEvent(ev);
    if (ev && !ev->spontaneous()) {
        MusicPlayerDockController::shared().onDockShown();
    }
}

QString MusicPlayerDockWidget::formatTime(double seconds)
{
    if (!std::isfinite(seconds) || seconds < 0.0)
        seconds = 0.0;
    const qint64 total = static_cast<qint64>(std::floor(seconds));
    const qint64 h = total / 3600;
    const qint64 m = (total % 3600) / 60;
    const qint64 s = total % 60;
    if (h > 0) {
        return QStringLiteral("%1:%2:%3")
            .arg(h)
            .arg(m, 2, 10, QLatin1Char('0'))
            .arg(s, 2, 10, QLatin1Char('0'));
    }
    return QStringLiteral("%1:%2").arg(m).arg(s, 2, 10, QLatin1Char('0'));
}

void MusicPlayerDockWidget::buildLayout()
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    // Subtle neutral update notification banner (hidden until a newer GitHub release is found)
    updateBanner_ = new QFrame(this);
    updateBanner_->setObjectName(QStringLiteral("obsmpUpdateBanner"));
    updateBanner_->setStyleSheet(QStringLiteral(
        "QFrame#obsmpUpdateBanner { background: rgba(255,255,255,0.04); "
        "border: 1px solid rgba(255,255,255,0.14); border-radius: 4px; }"));
    auto *updateRow = new QHBoxLayout(updateBanner_);
    updateRow->setContentsMargins(8, 5, 6, 5);
    updateRow->setSpacing(6);

    updateLabel_ = new QLabel(QStringLiteral("Update available"), updateBanner_);
    updateLabel_->setStyleSheet(QStringLiteral("font-size: 11px; font-weight: bold; border: none; background: transparent;"));
    updateLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    updateRow->addWidget(updateLabel_, 1);

    auto *updateDownloadBtn = new QPushButton(QStringLiteral("Download"), updateBanner_);
    updateDownloadBtn->setAutoDefault(false);
    updateDownloadBtn->setFixedHeight(22);
    updateDownloadBtn->setStyleSheet(QStringLiteral("padding: 0 8px; font-size: 11px;"));
    connect(updateDownloadBtn, &QPushButton::clicked, this, [this]() {
        if (!updateDownloadUrl_.isEmpty()) {
            QDesktopServices::openUrl(QUrl(updateDownloadUrl_));
        }
    });
    updateRow->addWidget(updateDownloadBtn);

    auto *updateDismissBtn = new QPushButton(QString::fromUtf8("\xC3\x97"), updateBanner_);
    updateDismissBtn->setAutoDefault(false);
    updateDismissBtn->setFixedSize(22, 22);
    updateDismissBtn->setStyleSheet(QStringLiteral("padding: 0px; font-size: 12px;"));
    updateDismissBtn->setToolTip(QStringLiteral("Dismiss"));
    connect(updateDismissBtn, &QPushButton::clicked, this, [this]() { clearUpdateBanner(); });
    updateRow->addWidget(updateDismissBtn);

    updateBanner_->setVisible(false);
    root->addWidget(updateBanner_);

    // Compact 2-tab area: Search | Queue
    tabs_ = new QTabWidget(this);
    tabs_->setDocumentMode(true);

    // --- Tab 0: Search ---
    auto *searchTab = new QWidget(tabs_);
    auto *searchTabLayout = new QVBoxLayout(searchTab);
    searchTabLayout->setContentsMargins(0, 6, 0, 0);
    searchTabLayout->setSpacing(6);

    auto *searchRow = new QHBoxLayout();
    searchRow->setContentsMargins(0, 0, 0, 0);
    searchRow->setSpacing(6);

    searchInput_ = new QLineEdit(searchTab);
    searchInput_->setPlaceholderText(QStringLiteral("Search songs or paste YouTube URL..."));
    searchInput_->setClearButtonEnabled(true);
    connect(searchInput_, &QLineEdit::returnPressed, this,
            &MusicPlayerDockWidget::onSearchTriggered);
    searchRow->addWidget(searchInput_, 1);

    searchBtn_ = new QPushButton(QStringLiteral("Search"), searchTab);
    searchBtn_->setAutoDefault(false);
    searchBtn_->setDefault(false);
    connect(searchBtn_, &QPushButton::clicked, this, &MusicPlayerDockWidget::onSearchTriggered);
    searchRow->addWidget(searchBtn_);
    searchTabLayout->addLayout(searchRow);

    statusLabel_ =
        new QLabel(QStringLiteral("Type a song name or artist above and press Enter."), searchTab);
    statusLabel_->setWordWrap(false);
    statusLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    statusLabel_->setStyleSheet(QStringLiteral("color: #9aa4b2; font-size: 11px;"));
    searchTabLayout->addWidget(statusLabel_);

    resultsList_ = new QListWidget(searchTab);
    resultsList_->setUniformItemSizes(false);
    resultsList_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    resultsList_->setSelectionMode(QAbstractItemView::SingleSelection);
    resultsList_->setStyleSheet(listStyleSheet());
    connect(resultsList_, &QListWidget::itemDoubleClicked, this,
            &MusicPlayerDockWidget::onResultDoubleClicked);
    searchTabLayout->addWidget(resultsList_, 1);

    tabs_->addTab(searchTab, QStringLiteral("Search"));

    // --- Tab 1: Queue ---
    auto *queueTab = new QWidget(tabs_);
    auto *queueTabLayout = new QVBoxLayout(queueTab);
    queueTabLayout->setContentsMargins(0, 6, 0, 0);
    queueTabLayout->setSpacing(6);

    auto *queueHeaderRow = new QHBoxLayout();
    queueHeaderRow->setContentsMargins(0, 0, 0, 0);
    queueHeaderRow->setSpacing(6);

    queueHeaderLabel_ = new QLabel(QStringLiteral("Up Next (0)"), queueTab);
    queueHeaderLabel_->setStyleSheet(QStringLiteral("color: #9aa4b2; font-size: 11px;"));
    queueHeaderRow->addWidget(queueHeaderLabel_, 1);

    clearQueueBtn_ = new QPushButton(QStringLiteral("Clear"), queueTab);
    clearQueueBtn_->setAutoDefault(false);
    clearQueueBtn_->setFixedHeight(24);
    clearQueueBtn_->setStyleSheet(QStringLiteral("padding: 0 8px; font-size: 11px;"));
    clearQueueBtn_->setEnabled(false);
    connect(clearQueueBtn_, &QPushButton::clicked, this,
            &MusicPlayerDockWidget::onClearQueueClicked);
    queueHeaderRow->addWidget(clearQueueBtn_);
    queueTabLayout->addLayout(queueHeaderRow);

    queueEmptyLabel_ = new QLabel(
        QStringLiteral("Queue is empty. Click '+' on any search result to add songs."), queueTab);
    queueEmptyLabel_->setWordWrap(false);
    queueEmptyLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    queueEmptyLabel_->setStyleSheet(QStringLiteral("color: #9aa4b2; font-size: 11px;"));
    queueTabLayout->addWidget(queueEmptyLabel_);

    queueList_ = new QueueListWidget(queueTab);
    connect(queueList_, &QListWidget::itemDoubleClicked, this,
            &MusicPlayerDockWidget::onQueueDoubleClicked);
    connect(queueList_, &QueueListWidget::itemReordered, this,
            &MusicPlayerDockWidget::onQueueReordered);
    queueTabLayout->addWidget(queueList_, 1);

    tabs_->addTab(queueTab, QStringLiteral("Queue"));
    root->addWidget(tabs_, 1);

    // Divider before Now Playing panel
    auto *sep = new QFrame(this);
    sep->setFrameShape(QFrame::HLine);
    sep->setFrameShadow(QFrame::Sunken);
    root->addWidget(sep);

    // Now Playing info + clickable Queue badge
    auto *npHeader = new QHBoxLayout();
    npHeader->setContentsMargins(0, 0, 0, 0);
    npHeader->setSpacing(6);

    nowTitleLabel_ = new QLabel(QStringLiteral("Nothing playing"), this);
    nowTitleLabel_->setStyleSheet(QStringLiteral("font-weight: bold;"));
    nowTitleLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    npHeader->addWidget(nowTitleLabel_, 1);

    queueBadgeBtn_ = new QPushButton(this);
    queueBadgeBtn_->setAutoDefault(false);
    queueBadgeBtn_->setFlat(true);
    queueBadgeBtn_->setCursor(Qt::PointingHandCursor);
    queueBadgeBtn_->setStyleSheet(
        QStringLiteral("QPushButton { color: #9aa4b2; font-size: 11px; padding: 0 2px; border: none; }"
                       "QPushButton:hover { color: #ffffff; text-decoration: underline; }"));
    queueBadgeBtn_->setVisible(false);
    connect(queueBadgeBtn_, &QPushButton::clicked, this, [this]() {
        if (tabs_) {
            tabs_->setCurrentIndex(1);
        }
    });
    npHeader->addWidget(queueBadgeBtn_);
    root->addLayout(npHeader);

    nowArtistLabel_ = new QLabel(QStringLiteral("Search and click Play to start listening"), this);
    nowArtistLabel_->setStyleSheet(QStringLiteral("color: #9aa4b2; font-size: 11px;"));
    nowArtistLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    root->addWidget(nowArtistLabel_);

    // Seek bar + timestamps
    auto *seekRow = new QHBoxLayout();
    seekRow->setContentsMargins(0, 0, 0, 0);
    seekRow->setSpacing(6);

    elapsedLabel_ = new QLabel(QStringLiteral("0:00"), this);
    elapsedLabel_->setStyleSheet(QStringLiteral("font-size: 11px; color: #9aa4b2;"));
    seekRow->addWidget(elapsedLabel_);

    seekSlider_ = new QSlider(Qt::Horizontal, this);
    seekSlider_->setRange(0, 1000);
    seekSlider_->setValue(0);
    connect(seekSlider_, &QSlider::sliderPressed, this, &MusicPlayerDockWidget::onSeekPressed);
    connect(seekSlider_, &QSlider::sliderReleased, this, &MusicPlayerDockWidget::onSeekReleased);
    connect(seekSlider_, &QSlider::sliderMoved, this, &MusicPlayerDockWidget::onSeekMoved);
    seekRow->addWidget(seekSlider_, 1);

    durationLabel_ = new QLabel(QStringLiteral("0:00"), this);
    durationLabel_->setStyleSheet(QStringLiteral("font-size: 11px; color: #9aa4b2;"));
    seekRow->addWidget(durationLabel_);
    root->addLayout(seekRow);

    // Transport controls
    auto *controlsRow = new QHBoxLayout();
    controlsRow->setContentsMargins(0, 0, 0, 0);
    controlsRow->setSpacing(6);

    prevBtn_ = new QPushButton(QStringLiteral("Prev"), this);
    prevBtn_->setAutoDefault(false);
    connect(prevBtn_, &QPushButton::clicked, this, &MusicPlayerDockWidget::onPrevClicked);
    controlsRow->addWidget(prevBtn_);

    playPauseBtn_ = new QPushButton(QStringLiteral("Play"), this);
    playPauseBtn_->setAutoDefault(false);
    playPauseBtn_->setStyleSheet(QStringLiteral("font-weight: bold;"));
    connect(playPauseBtn_, &QPushButton::clicked, this,
            &MusicPlayerDockWidget::onPlayPauseClicked);
    controlsRow->addWidget(playPauseBtn_, 1);

    stopBtn_ = new QPushButton(QStringLiteral("Stop"), this);
    stopBtn_->setAutoDefault(false);
    connect(stopBtn_, &QPushButton::clicked, this, &MusicPlayerDockWidget::onStopClicked);
    controlsRow->addWidget(stopBtn_);

    nextBtn_ = new QPushButton(QStringLiteral("Next"), this);
    nextBtn_->setAutoDefault(false);
    connect(nextBtn_, &QPushButton::clicked, this, &MusicPlayerDockWidget::onNextClicked);
    controlsRow->addWidget(nextBtn_);

    loopBtn_ = new QPushButton(QStringLiteral("Loop"), this);
    loopBtn_->setAutoDefault(false);
    loopBtn_->setMinimumWidth(56);
    connect(loopBtn_, &QPushButton::clicked, this, &MusicPlayerDockWidget::onLoopClicked);
    controlsRow->addWidget(loopBtn_);
    root->addLayout(controlsRow);

    // Local listening output device selector
    auto *outRow = new QHBoxLayout();
    outRow->setContentsMargins(0, 0, 0, 0);
    outRow->setSpacing(6);

    auto *outLabel = new QLabel(QStringLiteral("Output"), this);
    outLabel->setStyleSheet(QStringLiteral("font-size: 11px; color: #9aa4b2;"));
    outLabel->setMinimumWidth(42);
    outRow->addWidget(outLabel);

    outputDeviceCombo_ = new QComboBox(this);
    outputDeviceCombo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    outputDeviceCombo_->setMinimumContentsLength(14);
    outputDeviceCombo_->setToolTip(QStringLiteral(
        "Audio device for your own listening only (headphones/speakers).\n"
        "Stream audio is sent independently to the 'Music Player' track in OBS Audio Mixer."));
    connect(outputDeviceCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &MusicPlayerDockWidget::onOutputDeviceChanged);
    outRow->addWidget(outputDeviceCombo_, 1);

    refreshDevicesBtn_ = new QPushButton(QStringLiteral("Refresh"), this);
    refreshDevicesBtn_->setAutoDefault(false);
    refreshDevicesBtn_->setFixedHeight(26);
    refreshDevicesBtn_->setStyleSheet(QStringLiteral("padding: 0 8px; font-size: 11px;"));
    refreshDevicesBtn_->setToolTip(QStringLiteral("Refresh available audio output devices"));
    connect(refreshDevicesBtn_, &QPushButton::clicked, this,
            &MusicPlayerDockWidget::onRefreshDevicesClicked);
    outRow->addWidget(refreshDevicesBtn_);
    root->addLayout(outRow);

    // Local listening volume slider
    auto *volRow = new QHBoxLayout();
    volRow->setContentsMargins(0, 0, 0, 0);
    volRow->setSpacing(6);

    auto *volText = new QLabel(QStringLiteral("Listen"), this);
    volText->setStyleSheet(QStringLiteral("font-size: 11px; color: #9aa4b2;"));
    volText->setMinimumWidth(42);
    volRow->addWidget(volText);

    volumeSlider_ = new QSlider(Qt::Horizontal, this);
    volumeSlider_->setRange(0, 100);
    volumeSlider_->setValue(70);
    volumeSlider_->setToolTip(QStringLiteral(
        "Your local headphone/speaker volume.\n"
        "Use the 'Music Player' slider in OBS Audio Mixer to adjust stream volume."));
    connect(volumeSlider_, &QSlider::valueChanged, this, &MusicPlayerDockWidget::onVolumeChanged);
    volRow->addWidget(volumeSlider_, 1);

    volumeLabel_ = new QLabel(QStringLiteral("70%"), this);
    volumeLabel_->setMinimumWidth(34);
    volumeLabel_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    volumeLabel_->setStyleSheet(QStringLiteral("font-size: 11px; color: #9aa4b2;"));
    volRow->addWidget(volumeLabel_);
    root->addLayout(volRow);
}

void MusicPlayerDockWidget::refreshOutputDevices(const QString &preferredId)
{
    outputDeviceCombo_->blockSignals(true);
    outputDeviceCombo_->clear();

    outputDeviceCombo_->addItem(QStringLiteral("Default Output"), QString());

    auto res = takeRpc(obsmp_list_output_devices());
    if (res.ok && res.data.isArray()) {
        const QJsonArray arr = res.data.toArray();
        for (const auto &v : arr) {
            const QString name = v.toString().trimmed();
            if (!name.isEmpty()) {
                outputDeviceCombo_->addItem(name, name);
            }
        }
    }

    outputDeviceCombo_->addItem(QStringLiteral("Off (Stream Mixer Only)"),
                                QString::fromLatin1(kMuteOutputId));

    int idx = outputDeviceCombo_->findData(preferredId);
    if (idx < 0)
        idx = 0;
    outputDeviceCombo_->setCurrentIndex(idx);
    outputDeviceCombo_->blockSignals(false);

    const QString selectedId = outputDeviceCombo_->currentData().toString();
    QByteArray utf8 = selectedId.toUtf8();
    obsmp_set_output_device(utf8.constData());
    notifyMusicOutputDevice(utf8.constData());
    if (selectedId != QLatin1String(kMuteOutputId)) {
        disableObsMixerMonitoring();
    }
}

void MusicPlayerDockWidget::onOutputDeviceChanged(int index)
{
    if (index < 0)
        return;
    const QString deviceId = outputDeviceCombo_->itemData(index).toString();
    QByteArray utf8 = deviceId.toUtf8();
    obsmp_set_output_device(utf8.constData());
    notifyMusicOutputDevice(utf8.constData());
    if (deviceId != QLatin1String(kMuteOutputId)) {
        disableObsMixerMonitoring();
    }

    QSettings settings(QStringLiteral("sergioregar"), QStringLiteral("OBSMusicPlayer"));
    settings.setValue(QStringLiteral("output_device"), deviceId);
}

void MusicPlayerDockWidget::onRefreshDevicesClicked()
{
    const QString currentId = outputDeviceCombo_->currentData().toString();
    refreshOutputDevices(currentId);
}

void MusicPlayerDockWidget::onSearchTriggered()
{
    const QString query = searchInput_->text().trimmed();
    if (query.isEmpty())
        return;

    const uint64_t gen = ++searchGen_;
    searchBtn_->setEnabled(false);
    statusLabel_->setText(QStringLiteral("Searching \"%1\"...").arg(query));

    const QByteArray qUtf8 = query.toUtf8();
    std::string queryStd(qUtf8.constData(), static_cast<size_t>(qUtf8.size()));

    std::thread([gen, queryStd = std::move(queryStd)]() {
        char *raw = obsmp_search(queryStd.c_str());
        std::string payload;
        if (raw) {
            payload.assign(raw);
            obsmp_free_string(raw);
        }

        if (!QApplication::instance())
            return;

        QMetaObject::invokeMethod(
            QApplication::instance(),
            [gen, payload = std::move(payload)]() {
                MusicPlayerDockWidget *self = nullptr;
                {
                    std::lock_guard<std::mutex> lock(g_activeWidgetMutex);
                    self = g_activeWidget;
                }
                if (!self || self->searchGen_.load() != gen)
                    return;

                self->searchBtn_->setEnabled(true);
                const RpcResult res = parseRpcJson(payload);
                if (!res.ok) {
                    self->statusLabel_->setText(
                        QStringLiteral("Search failed: %1").arg(res.error));
                    return;
                }
                const QJsonArray tracks = res.data.toArray();
                self->populateResults(tracks);
                if (tracks.isEmpty()) {
                    self->statusLabel_->setText(QStringLiteral("No songs found."));
                } else {
                    self->statusLabel_->setText(
                        QStringLiteral("Found %1 songs. Click Play or '+' to queue.")
                            .arg(tracks.size()));
                }
            },
            Qt::QueuedConnection);
    }).detach();
}

void MusicPlayerDockWidget::populateResults(const QJsonArray &tracks)
{
    resultsList_->setUpdatesEnabled(false);
    currentResults_ = tracks;
    resultsList_->clear();

    for (int i = 0; i < tracks.size(); ++i) {
        const QJsonObject obj = tracks.at(i).toObject();
        const QString title = obj.value(QStringLiteral("title")).toString();
        const QString artist = obj.value(QStringLiteral("artist")).toString();
        const QString dur = obj.value(QStringLiteral("duration_text")).toString();
        const QString subtitle =
            dur.isEmpty() ? artist : QStringLiteral("%1  •  %2").arg(artist, dur);

        auto *item = new QListWidgetItem();
        item->setData(Qt::UserRole, i);

        auto *rowWidget = new QWidget(resultsList_->viewport());
        auto *rowLayout = new QHBoxLayout(rowWidget);
        rowLayout->setContentsMargins(6, 4, 6, 4);
        rowLayout->setSpacing(6);

        auto *textCol = new QVBoxLayout();
        textCol->setContentsMargins(0, 0, 0, 0);
        textCol->setSpacing(1);

        auto *tLbl = new QLabel(title, rowWidget);
        tLbl->setStyleSheet(QStringLiteral("font-weight: bold; font-size: 12px;"));
        tLbl->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        tLbl->setToolTip(title);
        textCol->addWidget(tLbl);

        auto *sLbl = new QLabel(subtitle, rowWidget);
        sLbl->setStyleSheet(QStringLiteral("color: #9aa4b2; font-size: 11px;"));
        sLbl->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        textCol->addWidget(sLbl);

        rowLayout->addLayout(textCol, 1);

        auto *playBtn = new QPushButton(QStringLiteral("Play"), rowWidget);
        playBtn->setAutoDefault(false);
        playBtn->setFixedHeight(26);
        playBtn->setMinimumWidth(46);
        playBtn->setStyleSheet(QStringLiteral("padding: 0 8px;"));
        connect(playBtn, &QPushButton::clicked, this, [this, obj]() { playTrackObject(obj); });
        rowLayout->addWidget(playBtn);

        auto *queueBtn = new QPushButton(QStringLiteral("+"), rowWidget);
        queueBtn->setAutoDefault(false);
        queueBtn->setFixedSize(28, 26);
        queueBtn->setStyleSheet(QStringLiteral("padding: 0px; font-weight: bold; font-size: 14px;"));
        queueBtn->setToolTip(QStringLiteral("Add to queue"));
        connect(queueBtn, &QPushButton::clicked, this,
                [this, obj]() { enqueueTrackObject(obj); });
        rowLayout->addWidget(queueBtn);

        item->setSizeHint(QSize(0, 46));
        resultsList_->addItem(item);
        resultsList_->setItemWidget(item, rowWidget);
    }

    resultsList_->setUpdatesEnabled(true);
}

void MusicPlayerDockWidget::refreshQueueList()
{
    auto res = takeRpc(obsmp_get_queue());
    const QJsonArray queue = (res.ok && res.data.isArray()) ? res.data.toArray() : QJsonArray();
    const int count = queue.size();

    queueHeaderLabel_->setText(QStringLiteral("Up Next (%1)").arg(count));
    clearQueueBtn_->setEnabled(count > 0);
    queueEmptyLabel_->setVisible(count == 0);
    if (tabs_) {
        tabs_->setTabText(1, count > 0 ? QStringLiteral("Queue (%1)").arg(count)
                                       : QStringLiteral("Queue"));
    }

    queueList_->setUpdatesEnabled(false);
    queueList_->clear();

    for (int i = 0; i < count; ++i) {
        const QJsonObject obj = queue.at(i).toObject();
        const QString title = obj.value(QStringLiteral("title")).toString();
        const QString artist = obj.value(QStringLiteral("artist")).toString();
        const QString dur = obj.value(QStringLiteral("duration_text")).toString();
        const QString numberedTitle = QStringLiteral("%1. %2").arg(i + 1).arg(title);
        const QString subtitle =
            dur.isEmpty() ? artist : QStringLiteral("%1  •  %2").arg(artist, dur);

        auto *item = new QListWidgetItem();
        item->setData(Qt::UserRole, i);
        // Disable drop-onto-item so drops always insert cleanly between tracks.
        item->setFlags((item->flags() | Qt::ItemIsDragEnabled) & ~Qt::ItemIsDropEnabled);

        auto *rowWidget = new QWidget(queueList_->viewport());
        auto *rowLayout = new QHBoxLayout(rowWidget);
        rowLayout->setContentsMargins(6, 4, 6, 4);
        rowLayout->setSpacing(6);

        auto *gripLbl = new QLabel(QString::fromUtf8("\xE2\x89\xA1"), rowWidget);
        gripLbl->setStyleSheet(QStringLiteral("color: #6e7781; font-size: 14px;"));
        gripLbl->setFixedWidth(14);
        gripLbl->setAlignment(Qt::AlignCenter);
        gripLbl->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        rowLayout->addWidget(gripLbl);

        auto *textCol = new QVBoxLayout();
        textCol->setContentsMargins(0, 0, 0, 0);
        textCol->setSpacing(1);

        auto *tLbl = new QLabel(numberedTitle, rowWidget);
        tLbl->setStyleSheet(QStringLiteral("font-weight: bold; font-size: 12px;"));
        tLbl->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        tLbl->setToolTip(title);
        tLbl->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        textCol->addWidget(tLbl);

        auto *sLbl = new QLabel(subtitle, rowWidget);
        sLbl->setStyleSheet(QStringLiteral("color: #9aa4b2; font-size: 11px;"));
        sLbl->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        sLbl->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        textCol->addWidget(sLbl);

        rowLayout->addLayout(textCol, 1);

        auto *upBtn = new QPushButton(QString::fromUtf8("\xE2\x86\x91"), rowWidget);
        upBtn->setAutoDefault(false);
        upBtn->setFixedSize(24, 24);
        upBtn->setStyleSheet(QStringLiteral("padding: 0px; font-weight: bold; font-size: 12px;"));
        upBtn->setToolTip(QStringLiteral("Move up in queue"));
        upBtn->setEnabled(i > 0);
        connect(upBtn, &QPushButton::clicked, this, [this, i]() {
            if (i > 0 && obsmp_queue_move(static_cast<size_t>(i), static_cast<size_t>(i - 1))) {
                refreshQueueList();
            }
        });
        rowLayout->addWidget(upBtn);

        auto *downBtn = new QPushButton(QString::fromUtf8("\xE2\x86\x93"), rowWidget);
        downBtn->setAutoDefault(false);
        downBtn->setFixedSize(24, 24);
        downBtn->setStyleSheet(QStringLiteral("padding: 0px; font-weight: bold; font-size: 12px;"));
        downBtn->setToolTip(QStringLiteral("Move down in queue"));
        downBtn->setEnabled(i + 1 < count);
        connect(downBtn, &QPushButton::clicked, this, [this, i]() {
            if (obsmp_queue_move(static_cast<size_t>(i), static_cast<size_t>(i + 1))) {
                refreshQueueList();
            }
        });
        rowLayout->addWidget(downBtn);

        auto *rmBtn = new QPushButton(QString::fromUtf8("\xC3\x97"), rowWidget);
        rmBtn->setAutoDefault(false);
        rmBtn->setFixedSize(24, 24);
        rmBtn->setStyleSheet(QStringLiteral("padding: 0px; font-weight: bold; font-size: 13px;"));
        rmBtn->setToolTip(QStringLiteral("Remove from queue"));
        connect(rmBtn, &QPushButton::clicked, this, [this, i]() {
            if (obsmp_queue_remove(static_cast<size_t>(i))) {
                refreshQueueList();
            }
        });
        rowLayout->addWidget(rmBtn);

        item->setSizeHint(QSize(0, 46));
        queueList_->addItem(item);
        queueList_->setItemWidget(item, rowWidget);
    }

    queueList_->setUpdatesEnabled(true);
}

void MusicPlayerDockWidget::onQueueReordered(int fromRow, int toRow)
{
    if (fromRow >= 0 && toRow >= 0 && fromRow != toRow) {
        obsmp_queue_move(static_cast<size_t>(fromRow), static_cast<size_t>(toRow));
    }
    refreshQueueList();
    if (toRow >= 0 && toRow < queueList_->count()) {
        queueList_->setCurrentRow(toRow);
    }
}

void MusicPlayerDockWidget::onQueueDoubleClicked(QListWidgetItem *item)
{
    if (!item)
        return;
    const int idx = item->data(Qt::UserRole).toInt();
    if (idx >= 0) {
        ensureDedicatedMixerSource();
        if (obsmp_queue_play_index(static_cast<size_t>(idx))) {
            refreshQueueList();
        }
    }
}

void MusicPlayerDockWidget::onClearQueueClicked()
{
    obsmp_queue_clear();
    refreshQueueList();
}

void MusicPlayerDockWidget::playTrackObject(const QJsonObject &track)
{
    ensureDedicatedMixerSource();
    if (outputDeviceCombo_ &&
        outputDeviceCombo_->currentData().toString() != QLatin1String(kMuteOutputId)) {
        disableObsMixerMonitoring();
    }
    const QByteArray payload = QJsonDocument(track).toJson(QJsonDocument::Compact);
    auto res = takeRpc(obsmp_play_track(payload.constData()));
    if (!res.ok) {
        statusLabel_->setText(QStringLiteral("Playback error: %1").arg(res.error));
        return;
    }
    nowTitleLabel_->setText(track.value(QStringLiteral("title")).toString());
    nowArtistLabel_->setText(QStringLiteral("Loading audio stream..."));
    playPauseBtn_->setText(QStringLiteral("Pause"));
}

void MusicPlayerDockWidget::enqueueTrackObject(const QJsonObject &track)
{
    ensureDedicatedMixerSource();
    const QByteArray payload = QJsonDocument(track).toJson(QJsonDocument::Compact);
    auto res = takeRpc(obsmp_enqueue_track(payload.constData()));
    if (res.ok) {
        statusLabel_->setText(
            QStringLiteral("Added \"%1\" to queue.")
                .arg(track.value(QStringLiteral("title")).toString()));
        refreshQueueList();
    }
}

void MusicPlayerDockWidget::onResultDoubleClicked(QListWidgetItem *item)
{
    if (!item)
        return;
    const int idx = item->data(Qt::UserRole).toInt();
    if (idx >= 0 && idx < currentResults_.size()) {
        playTrackObject(currentResults_.at(idx).toObject());
    }
}

void MusicPlayerDockWidget::onPlayPauseClicked()
{
    auto st = takeRpc(obsmp_get_state());
    if (st.ok && st.data.isObject()) {
        const QString state = st.data.toObject().value(QStringLiteral("state")).toString();
        if (state == QStringLiteral("idle") || state == QStringLiteral("error")) {
            if (auto *sel = resultsList_->currentItem()) {
                onResultDoubleClicked(sel);
                return;
            }
            if (!currentResults_.isEmpty()) {
                playTrackObject(currentResults_.at(0).toObject());
                return;
            }
        }
    }
    obsmp_toggle_pause();
}

void MusicPlayerDockWidget::onStopClicked()
{
    obsmp_stop();
}

void MusicPlayerDockWidget::onPrevClicked()
{
    obsmp_prev();
}

void MusicPlayerDockWidget::onNextClicked()
{
    obsmp_next();
}

void MusicPlayerDockWidget::onLoopClicked()
{
    loopMode_ = static_cast<uint8_t>((loopMode_ + 1) % 3);
    obsmp_set_loop_mode(loopMode_);
    updateLoopButtonUi();

    QSettings settings(QStringLiteral("sergioregar"), QStringLiteral("OBSMusicPlayer"));
    settings.setValue(QStringLiteral("loop_mode"), static_cast<int>(loopMode_));
}

void MusicPlayerDockWidget::updateLoopButtonUi()
{
    if (!loopBtn_)
        return;

    if (loopMode_ == 1) {
        loopBtn_->setText(QStringLiteral("Loop 1"));
        loopBtn_->setStyleSheet(QStringLiteral(
            "QPushButton { background-color: #2b6cb0; color: #ffffff; font-weight: bold; padding: 0 8px; }"
            "QPushButton:hover { background-color: #3182ce; }"));
        loopBtn_->setToolTip(QStringLiteral("Looping current song continuously (click for Loop All)"));
    } else if (loopMode_ == 2) {
        loopBtn_->setText(QStringLiteral("Loop All"));
        loopBtn_->setStyleSheet(QStringLiteral(
            "QPushButton { background-color: #2f855a; color: #ffffff; font-weight: bold; padding: 0 8px; }"
            "QPushButton:hover { background-color: #38a169; }"));
        loopBtn_->setToolTip(QStringLiteral("Looping entire queue continuously (click to turn Loop Off)"));
    } else {
        loopBtn_->setText(QStringLiteral("Loop"));
        loopBtn_->setStyleSheet(QStringLiteral("padding: 0 8px;"));
        loopBtn_->setToolTip(QStringLiteral("Loop: Off (click to repeat current song)"));
    }
}

void MusicPlayerDockWidget::onSeekPressed()
{
    seeking_ = true;
}

void MusicPlayerDockWidget::onSeekMoved(int value)
{
    if (knownDurationSec_ > 0.0) {
        const double previewSec = (static_cast<double>(value) / 1000.0) * knownDurationSec_;
        elapsedLabel_->setText(formatTime(previewSec));
    }
}

void MusicPlayerDockWidget::onSeekReleased()
{
    seeking_ = false;
    if (knownDurationSec_ > 0.0) {
        const double target =
            (static_cast<double>(seekSlider_->value()) / 1000.0) * knownDurationSec_;
        obsmp_seek(target);
    }
}

void MusicPlayerDockWidget::onVolumeChanged(int value)
{
    volumeLabel_->setText(QStringLiteral("%1%").arg(value));
    obsmp_set_volume(static_cast<float>(value) / 100.0f);

    QSettings settings(QStringLiteral("sergioregar"), QStringLiteral("OBSMusicPlayer"));
    settings.setValue(QStringLiteral("listen_volume"), value);
}

void MusicPlayerDockWidget::onPollState()
{
    auto res = takeRpc(obsmp_get_state());
    if (!res.ok || !res.data.isObject())
        return;

    const QJsonObject obj = res.data.toObject();
    const QString state = obj.value(QStringLiteral("state")).toString();
    const double posSec = obj.value(QStringLiteral("position_sec")).toDouble(0.0);
    const double durSec = obj.value(QStringLiteral("duration_sec")).toDouble(0.0);
    const int queueLen = obj.value(QStringLiteral("queue_len")).toInt(0);
    const quint64 queueRev =
        static_cast<quint64>(obj.value(QStringLiteral("queue_rev")).toInteger(0));
    const QString err = obj.value(QStringLiteral("last_error")).toString();

    knownDurationSec_ = durSec;

    if (queueLen > 0) {
        queueBadgeBtn_->setText(QStringLiteral("Queue: %1").arg(queueLen));
        queueBadgeBtn_->setVisible(true);
    } else {
        queueBadgeBtn_->setVisible(false);
    }

    if (queueRev != lastQueueRev_) {
        lastQueueRev_ = queueRev;
        refreshQueueList();
    }

    const QJsonValue trackVal = obj.value(QStringLiteral("track"));
    if (trackVal.isObject() && state != QStringLiteral("idle")) {
        const QJsonObject tr = trackVal.toObject();
        const QString title = tr.value(QStringLiteral("title")).toString();
        const QString artist = tr.value(QStringLiteral("artist")).toString();
        nowTitleLabel_->setText(title);
        if (state == QStringLiteral("loading")) {
            nowArtistLabel_->setText(QStringLiteral("%1  •  Loading...").arg(artist));
        } else if (state == QStringLiteral("error")) {
            nowArtistLabel_->setText(err.isEmpty() ? QStringLiteral("Playback error") : err);
        } else {
            nowArtistLabel_->setText(artist);
        }
    } else if (state == QStringLiteral("idle")) {
        nowTitleLabel_->setText(QStringLiteral("Nothing playing"));
        nowArtistLabel_->setText(QStringLiteral("Search and click Play to start listening"));
    }

    if (state == QStringLiteral("playing")) {
        playPauseBtn_->setText(QStringLiteral("Pause"));
    } else if (state == QStringLiteral("loading")) {
        playPauseBtn_->setText(QStringLiteral("Loading..."));
    } else {
        playPauseBtn_->setText(QStringLiteral("Play"));
    }

    durationLabel_->setText(formatTime(durSec));
    if (!seeking_) {
        elapsedLabel_->setText(formatTime(posSec));
        if (durSec > 0.0) {
            const int v = std::clamp(static_cast<int>((posSec / durSec) * 1000.0), 0, 1000);
            seekSlider_->setValue(v);
        } else {
            seekSlider_->setValue(0);
        }
    }
}

// ---------- MusicPlayerDockController ----------

MusicPlayerDockController &MusicPlayerDockController::shared()
{
    static MusicPlayerDockController instance;
    return instance;
}

bool MusicPlayerDockController::isDockActive() const
{
    if (!mounted_ || !view_)
        return false;
    if (auto *dock = qobject_cast<QDockWidget *>(view_->parentWidget())) {
        return !dock->isHidden();
    }
    return view_->isVisible();
}

void MusicPlayerDockController::syncMixerForDockState()
{
    if (shutdownStarted_ || !finishedLoading_)
        return;

    if (isDockActive()) {
        ensureDedicatedMixerSource();
        QSettings settings(QStringLiteral("sergioregar"), QStringLiteral("OBSMusicPlayer"));
        if (settings.value(QStringLiteral("output_device"), QString()).toString() !=
            QLatin1String(kMuteOutputId)) {
            disableObsMixerMonitoring();
        }
    } else {
        obsmp_stop();
        detachDedicatedMixerSource();
    }
}

void MusicPlayerDockController::registerDockOnLoad()
{
    if (shutdownStarted_ || mounted_)
        return;

    auto *view = new MusicPlayerDockWidget();
    if (!obs_frontend_add_dock_by_id(kDockId, kDockTitle, view)) {
        blog(LOG_WARNING, "[obs_music_player] Failed to register Music Player dock.");
        delete view;
        return;
    }

    view_ = view;
    mounted_ = true;
    if (auto *dock = qobject_cast<QDockWidget *>(view_->parentWidget())) {
        if (QAction *act = dock->toggleViewAction()) {
            QObject::connect(act, &QAction::triggered, view_, [this](bool checked) {
                if (checked) {
                    onDockShown();
                } else {
                    onDockClosedByUser();
                }
            });
        }
    }
    if (!pendingUpdateVersion_.isEmpty() && !pendingUpdateUrl_.isEmpty()) {
        view_->showUpdateBanner(pendingUpdateVersion_, pendingUpdateUrl_);
    }
    blog(LOG_INFO, "[obs_music_player] Registered Pure Qt6 Music Player dock.");
}

void MusicPlayerDockController::showUpdateBanner(const QString &version, const QString &downloadUrl)
{
    if (shutdownStarted_)
        return;
    pendingUpdateVersion_ = version;
    pendingUpdateUrl_ = downloadUrl;
    if (view_) {
        view_->showUpdateBanner(version, downloadUrl);
    }
}

void MusicPlayerDockController::clearUpdateBanner()
{
    pendingUpdateVersion_.clear();
    pendingUpdateUrl_.clear();
    if (view_) {
        view_->clearUpdateBanner();
    }
}

void MusicPlayerDockController::onFinishedLoading()
{
    if (shutdownStarted_)
        return;

    if (!mounted_) {
        registerDockOnLoad();
    }
    finishedLoading_ = true;

    QSettings settings(QStringLiteral("sergioregar"), QStringLiteral("OBSMusicPlayer"));
    const bool firstRunDone = settings.value(QStringLiteral("dock_initialized_v2"), false).toBool();
    if (!firstRunDone && view_) {
        settings.setValue(QStringLiteral("dock_initialized_v2"), true);
        if (auto *dock = qobject_cast<QDockWidget *>(view_->parentWidget())) {
            if (auto *mainWin = static_cast<QMainWindow *>(obs_frontend_get_main_window())) {
                if (dock->isFloating()) {
                    dock->setFloating(false);
                    mainWin->addDockWidget(Qt::RightDockWidgetArea, dock);
                }
            }
            dock->show();
        }
    }

    syncMixerForDockState();
}

void MusicPlayerDockController::onDockShown()
{
    if (shutdownStarted_ || !finishedLoading_)
        return;
    ensureDedicatedMixerSource();
    QSettings settings(QStringLiteral("sergioregar"), QStringLiteral("OBSMusicPlayer"));
    if (settings.value(QStringLiteral("output_device"), QString()).toString() !=
        QLatin1String(kMuteOutputId)) {
        disableObsMixerMonitoring();
    }
}

void MusicPlayerDockController::onDockClosedByUser()
{
    if (shutdownStarted_)
        return;
    blog(LOG_INFO,
         "[obs_music_player] Music Player dock closed by user; stopping playback and detaching mixer track.");
    obsmp_stop();
    detachDedicatedMixerSource();
}

void MusicPlayerDockController::shutdown(bool removeDockWidget)
{
    if (shutdownStarted_)
        return;
    shutdownStarted_ = true;
    finishedLoading_ = false;
    obsmp_stop();
    detachDedicatedMixerSource();
    if (removeDockWidget && mounted_) {
        obs_frontend_remove_dock(kDockId);
        view_ = nullptr;
        mounted_ = false;
    }
}

} // namespace obsmp
