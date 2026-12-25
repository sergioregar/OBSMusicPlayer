#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QListWidget>
#include <QPointer>
#include <QString>
#include <QWidget>
#include <atomic>

class QComboBox;
class QDropEvent;
class QEvent;
class QFrame;
class QLabel;
class QLineEdit;
class QPushButton;
class QShowEvent;
class QSlider;
class QTabWidget;
class QTimer;

namespace obsmp {

/// QListWidget subclass supporting smooth internal drag-and-drop reordering of queued tracks.
class QueueListWidget : public QListWidget {
    Q_OBJECT
public:
    explicit QueueListWidget(QWidget *parent = nullptr);

signals:
    void itemReordered(int fromRow, int toRow);

protected:
    void dropEvent(QDropEvent *event) override;
};

class MusicPlayerDockWidget : public QWidget {
    Q_OBJECT
public:
    explicit MusicPlayerDockWidget(QWidget *parent = nullptr);
    ~MusicPlayerDockWidget() override;

    QSize sizeHint() const override;

    void showUpdateBanner(const QString &version, const QString &downloadUrl);
    void clearUpdateBanner();

protected:
    bool event(QEvent *ev) override;
    void showEvent(QShowEvent *ev) override;

private slots:
    void onSearchTriggered();
    void onResultDoubleClicked(QListWidgetItem *item);
    void onQueueDoubleClicked(QListWidgetItem *item);
    void onQueueReordered(int fromRow, int toRow);
    void onClearQueueClicked();
    void onPlayPauseClicked();
    void onStopClicked();
    void onPrevClicked();
    void onNextClicked();
    void onLoopClicked();
    void onSeekPressed();
    void onSeekReleased();
    void onSeekMoved(int value);
    void onVolumeChanged(int value);
    void onOutputDeviceChanged(int index);
    void onRefreshDevicesClicked();
    void onPollState();

private:
    void buildLayout();
    void populateResults(const QJsonArray &tracks);
    void refreshQueueList();
    void updateLoopButtonUi();
    void refreshOutputDevices(const QString &preferredId);
    void playTrackObject(const QJsonObject &track);
    void enqueueTrackObject(const QJsonObject &track);
    static QString formatTime(double seconds);

    QFrame *updateBanner_ = nullptr;
    QLabel *updateLabel_ = nullptr;
    QString updateDownloadUrl_;

    QTabWidget *tabs_ = nullptr;

    // Search tab widgets
    QLineEdit *searchInput_ = nullptr;
    QPushButton *searchBtn_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    QListWidget *resultsList_ = nullptr;

    // Queue tab widgets
    QLabel *queueHeaderLabel_ = nullptr;
    QPushButton *clearQueueBtn_ = nullptr;
    QLabel *queueEmptyLabel_ = nullptr;
    QueueListWidget *queueList_ = nullptr;

    // Now Playing & transport widgets
    QLabel *nowTitleLabel_ = nullptr;
    QLabel *nowArtistLabel_ = nullptr;
    QPushButton *queueBadgeBtn_ = nullptr;

    QSlider *seekSlider_ = nullptr;
    QLabel *elapsedLabel_ = nullptr;
    QLabel *durationLabel_ = nullptr;

    QPushButton *prevBtn_ = nullptr;
    QPushButton *playPauseBtn_ = nullptr;
    QPushButton *stopBtn_ = nullptr;
    QPushButton *nextBtn_ = nullptr;
    QPushButton *loopBtn_ = nullptr;

    QComboBox *outputDeviceCombo_ = nullptr;
    QPushButton *refreshDevicesBtn_ = nullptr;
    QSlider *volumeSlider_ = nullptr;
    QLabel *volumeLabel_ = nullptr;

    QTimer *pollTimer_ = nullptr;

    QJsonArray currentResults_;
    bool seeking_ = false;
    double knownDurationSec_ = 0.0;
    quint64 lastQueueRev_ = 0;
    uint8_t loopMode_ = 0; // 0 = Off, 1 = Loop One, 2 = Loop All
    std::atomic<uint64_t> searchGen_{0};
};

class MusicPlayerDockController {
public:
    static MusicPlayerDockController &shared();

    void registerDockOnLoad();
    void onFinishedLoading();
    void onDockShown();
    void onDockClosedByUser();
    void syncMixerForDockState();
    bool isDockActive() const;
    void showUpdateBanner(const QString &version, const QString &downloadUrl);
    void clearUpdateBanner();
    void shutdown(bool removeDockWidget);

private:
    MusicPlayerDockController() = default;

    QPointer<MusicPlayerDockWidget> view_;
    QString pendingUpdateVersion_;
    QString pendingUpdateUrl_;
    bool mounted_ = false;
    bool finishedLoading_ = false;
    bool shutdownStarted_ = false;
};

} // namespace obsmp
