#include "app/CaptureSources.hpp"

#include "app/AppWindows.hpp"
#include "app/DeviceCatalog.hpp"
#include "app/RecordingSettings.hpp"
#include "core/Pointer.hpp"
#include "core/Resolution.hpp"
#include "media/MediaBackendCheck.hpp"

#include <QCameraDevice>
#include <QCameraFormat>
#include <QCoreApplication>
#include <QCursor>
#include <QGuiApplication>
#include <QJSEngine>
#include <QScreen>

#include <algorithm>

#ifdef SCREENCAM_HAS_WINDOW_IDS
#include <QtMultimedia/private/qcapturablewindow_p.h>
#endif

namespace core = screencam::core;

namespace {

constexpr int kScreenWatchdogMs = 4000;

/// 0 when this Qt doesn't expose QCapturableWindow's private native id.
quintptr nativeWindowId(const QCapturableWindow &window) {
#ifdef SCREENCAM_HAS_WINDOW_IDS
    const QCapturableWindowPrivate *data = QCapturableWindowPrivate::handle(window);
    return data != nullptr ? static_cast<quintptr>(data->id) : 0;
#else
    Q_UNUSED(window);
    return 0;
#endif
}

QString noScreenPictureMessage() {
    return QCoreApplication::translate(
        "CaptureSources",
        "The screen capture is running but delivers no picture. On macOS, allow ScreenCam under System Settings ▸ "
        "Privacy & Security ▸ Screen & System Audio Recording, then quit and reopen it.");
}

/// Qt's macOS backend reports a missing grant as just "Permissions denied". macOS only
/// re-checks the grant when the app starts, and judges the app that *launched* it: started
/// from a terminal, it's the terminal's permission that counts.
QString screenPermissionMessage() {
    return QCoreApplication::translate(
        "CaptureSources",
        "macOS hasn't given ScreenCam access to the screen. Turn ScreenCam on under System Settings ▸ Privacy & "
        "Security ▸ Screen & System Audio Recording, then quit ScreenCam (⌘Q) and open it again with "
        "`open build/ScreenCam.app` — launched from a terminal, macOS checks the terminal's permission instead. "
        "If it keeps asking after every rebuild, run scripts/create-macos-signing-identity.sh once (see README).");
}

/// The largest mode up to 1080p at >= 24 fps: the bubble never needs more, 4K only costs CPU.
QCameraFormat pickCameraFormat(const QCameraDevice &device) {
    QCameraFormat best;
    QCameraFormat largest;
    for (const QCameraFormat &format : device.videoFormats()) {
        const QSize size = format.resolution();
        if (largest.isNull() || size.width() * size.height() > largest.resolution().width() * largest.resolution().height()) {
            largest = format;
        }
        if (size.height() > 1080 || format.maxFrameRate() < 24.0f) {
            continue;
        }
        const QSize bestSize = best.isNull() ? QSize() : best.resolution();
        const bool bigger = best.isNull() || size.width() * size.height() > bestSize.width() * bestSize.height();
        const bool sameSizeFaster =
            !best.isNull() && size == bestSize && format.maxFrameRate() > best.maxFrameRate();
        if (bigger || sameSizeFaster) {
            best = format;
        }
    }
    return best.isNull() ? largest : best;
}

void forward(const QList<QPointer<QVideoSink>> &sinks, const QVideoFrame &frame) {
    for (const QPointer<QVideoSink> &sink : sinks) {
        if (sink != nullptr) {
            sink->setVideoFrame(frame);
        }
    }
}

}  // namespace

CaptureSources *CaptureSources::instance() {
    static CaptureSources *sources = new CaptureSources(qApp);
    return sources;
}

CaptureSources *CaptureSources::create(QQmlEngine *, QJSEngine *) {
    CaptureSources *sources = instance();
    QJSEngine::setObjectOwnership(sources, QJSEngine::CppOwnership);
    return sources;
}

CaptureSources::CaptureSources(QObject *parent)
    : QObject(parent)
    , m_backendProblem(MediaBackendCheck::currentProblem()) {
    if (!m_backendProblem.isEmpty()) {
        qWarning().noquote() << "ScreenCam:" << m_backendProblem;
    }
    m_screenSession.setScreenCapture(&m_screenCapture);
    m_screenSession.setVideoSink(&m_screenSink);
    m_cameraSession.setVideoSink(&m_cameraSink);

    // `this` as context delivers frames on the main thread, where the previews live.
    m_windowSession.setWindowCapture(&m_windowCapture);
    m_windowSession.setVideoSink(&m_windowSink);
    connect(&m_screenSink, &QVideoSink::videoFrameChanged, this, &CaptureSources::onTargetFrame);
    connect(&m_windowSink, &QVideoSink::videoFrameChanged, this, &CaptureSources::onTargetFrame);
    connect(&m_cameraSink, &QVideoSink::videoFrameChanged, this, [this](const QVideoFrame &frame) {
        forward(m_cameraPreviews, frame);
        m_lastCameraFrame = frame;
        if (frame.size() != m_cameraResolution && frame.isValid()) {
            m_cameraResolution = frame.size();  // trust real frames over the requested format
            emit cameraResolutionChanged();
            emit outputSizeChanged();
        }
        emit cameraFrameArrived(frame);
    });

    connect(&m_screenCapture, &QScreenCapture::activeChanged, this, &CaptureSources::screenActiveChanged);
    connect(&m_excludingCapture, &ExcludingScreenCapture::frameArrived, this, &CaptureSources::onTargetFrame);
    connect(&m_excludingCapture, &ExcludingScreenCapture::activeChanged, this, &CaptureSources::screenActiveChanged);
    connect(&m_excludingCapture, &ExcludingScreenCapture::errorOccurred, this,
            [this](const QString &message, bool permission) {
                if (permission) {
                    setScreenError(screenPermissionMessage());
                } else {
                    setScreenError(message.isEmpty() ? tr("Screen capture failed.") : message);
                }
            });
    connect(&m_windowCapture, &QWindowCapture::activeChanged, this, &CaptureSources::screenActiveChanged);
    connect(&m_windowCapture, &QWindowCapture::errorOccurred, this,
            [this](QWindowCapture::Error, const QString &message) {
                if (message.contains(QStringLiteral("ermission"))) {
                    setScreenError(screenPermissionMessage());
                } else {
                    setScreenError(message.isEmpty() ? tr("Window capture failed.") : message);
                }
            });

    // Without permission (macOS) some backends start "successfully" but never deliver a
    // frame; say so instead of showing an empty preview forever.
    m_screenWatchdog.setSingleShot(true);
    m_screenWatchdog.setInterval(kScreenWatchdogMs);
    connect(&m_screenWatchdog, &QTimer::timeout, this, [this] {
        if ((m_screenCapture.isActive() || m_excludingCapture.isActive()) && !m_screenFrameSeen &&
            m_screenError.isEmpty()) {
            setScreenError(noScreenPictureMessage());
        }
    });
    connect(&m_screenCapture, &QScreenCapture::errorOccurred, this,
            [this](QScreenCapture::Error, const QString &message) {
                if (message.contains(QStringLiteral("ermission"))) {
                    setScreenError(screenPermissionMessage());
                } else {
                    setScreenError(message.isEmpty() ? tr("Screen capture failed.") : message);
                }
            });

    RecordingSettings *settings = RecordingSettings::instance();
    connect(settings, &RecordingSettings::screenIdChanged, this, [this] {
        updateScreen();
        emit outputSizeChanged();
    });
    connect(settings, &RecordingSettings::captureTargetChanged, this, [this] {
        if (RecordingSettings::instance()->captureTarget() == RecordingSettings::CaptureTarget::Window &&
            m_windows.isEmpty()) {
            refreshWindows();
        }
        updateScreen();
        emit outputSizeChanged();
    });
    connect(settings, &RecordingSettings::regionChanged, this, [this] {
        updateScreen();
        emit outputSizeChanged();
    });
    connect(settings, &RecordingSettings::cameraIdChanged, this, &CaptureSources::updateCamera);
    connect(settings, &RecordingSettings::resolutionChanged, this, &CaptureSources::outputSizeChanged);
    m_excludingCapture.setFramesPerSecond(settings->frameRate());
    connect(settings, &RecordingSettings::frameRateChanged, this, [this] {
        m_excludingCapture.setFramesPerSecond(RecordingSettings::instance()->frameRate());
    });

    DeviceCatalog *devices = DeviceCatalog::instance();
    connect(devices, &DeviceCatalog::camerasChanged, this, &CaptureSources::updateCamera);
    connect(devices, &DeviceCatalog::permissionsChanged, this, &CaptureSources::updateCamera);
    connect(devices, &DeviceCatalog::screensChanged, this, [this] {
        updateScreen();
        emit outputSizeChanged();
    });
}

void CaptureSources::setPreviewEnabled(bool enabled) {
    if (m_previewEnabled == enabled) {
        return;
    }
    m_previewEnabled = enabled;
    emit previewEnabledChanged();
    updateScreen();
    updateCamera();
}

void CaptureSources::setBubbleVisible(bool visible) {
    if (m_bubbleVisible == visible) {
        return;
    }
    m_bubbleVisible = visible;
    emit bubbleVisibleChanged();
    updateCamera();
}

void CaptureSources::setRecordingActive(bool active) {
    if (m_recordingActive == active) {
        return;
    }
    m_recordingActive = active;
    updateScreen();
    updateCamera();
}

void CaptureSources::onTargetFrame(const QVideoFrame &frame) {
    if (!m_screenFrameSeen) {
        m_screenFrameSeen = true;
        m_screenWatchdog.stop();
        if (m_screenError == noScreenPictureMessage()) {
            setScreenError(QString());
        }
    }
    // A window's frames define its size (it can be resized while open).
    if (m_windowCapture.isActive() && frame.isValid() && frame.size() != m_windowFrameSize) {
        m_windowFrameSize = frame.size();
        emit outputSizeChanged();
    }
    forward(m_screenPreviews, frame);
    m_lastScreenFrame = frame;
    emit screenFrameArrived(frame);
}

void CaptureSources::updateScreen() {
    const RecordingSettings *settings = RecordingSettings::instance();
    const RecordingSettings::CaptureTarget target = settings->captureTarget();
    QScreen *screen = DeviceCatalog::findScreen(settings->screenId());
    if (m_useExcludingCapture) {
        if (m_excludingCapture.screen() != screen) {
            m_excludingCapture.setScreen(screen);
            m_lastScreenFrame = QVideoFrame();  // belonged to the previous screen
            emit outputSizeChanged();
        }
    } else if (m_screenCapture.screen() != screen) {
        m_screenCapture.setScreen(screen);
        m_lastScreenFrame = QVideoFrame();
        emit outputSizeChanged();
    }
    if (!m_backendProblem.isEmpty()) {
        // The native backends have no screen capture: don't pretend, explain.
        setScreenError(m_backendProblem);
        m_screenCapture.setActive(false);
        m_excludingCapture.setActive(false);
        m_windowCapture.setActive(false);
        return;
    }

    const bool live = wantsInputs();
    const bool windowChosen = m_selectedWindow >= 0 && m_selectedWindow < m_windows.size();
    const bool wantWindow = live && target == RecordingSettings::CaptureTarget::Window && windowChosen;
    const bool wantScreen = live && target != RecordingSettings::CaptureTarget::Window && screen != nullptr;

    if (live && target == RecordingSettings::CaptureTarget::Window && !windowChosen) {
        setScreenError(tr("Choose a window to record."));
    } else if (live && target == RecordingSettings::CaptureTarget::Region && sourceCrop().isEmpty()) {
        setScreenError(tr("Select the area of the screen to record."));
    } else if ((wantScreen || wantWindow) && !screenActive()) {
        setScreenError(QString());
        m_screenFrameSeen = false;
        m_screenWatchdog.start();
    } else if (m_screenError == tr("Choose a window to record.") ||
               m_screenError == tr("Select the area of the screen to record.")) {
        setScreenError(QString());
    }
    if (!wantScreen && !wantWindow) {
        m_screenWatchdog.stop();
    }

    if (wantWindow) {
        const QCapturableWindow &window = m_windows.at(m_selectedWindow);
        if (m_windowCapture.window() != window) {
            m_windowCapture.setWindow(window);
            m_windowFrameSize = QSize();
            m_lastScreenFrame = QVideoFrame();
            emit outputSizeChanged();
        }
    }
    m_screenCapture.setActive(wantScreen && !m_useExcludingCapture);
    m_excludingCapture.setActive(wantScreen && m_useExcludingCapture);
    m_windowCapture.setActive(wantWindow);
    emit targetChanged();
}

QVariantList CaptureSources::windows() const {
    QVariantList list;
    for (int i = 0; i < m_windows.size(); i++) {
        list.append(QVariantMap{{QStringLiteral("id"), i}, {QStringLiteral("name"), m_windowLabels.at(i)}});
    }
    return list;
}

void CaptureSources::refreshWindows() {
    const bool hadSelection = m_selectedWindow >= 0 && m_selectedWindow < m_windows.size();
    const quintptr previousId = hadSelection ? m_windowIds.at(m_selectedWindow) : 0;
    const QString previousLabel = hadSelection ? m_windowLabels.at(m_selectedWindow) : QString();

    // Keep Qt's windows that the OS's list says are app windows, matched by native id.
    bool detailsAvailable = false;
    QHash<quintptr, AppWindow> appWindows;
#ifdef SCREENCAM_HAS_WINDOW_IDS
    appWindows = listAppWindows(&detailsAvailable);
#endif

    struct Entry {
        QCapturableWindow window;
        quintptr id = 0;
        QString label;
    };
    QList<Entry> entries;
    for (const QCapturableWindow &window : QWindowCapture::capturableWindows()) {
        if (!window.isValid()) {
            continue;
        }
        const quintptr id = nativeWindowId(window);
        if (detailsAvailable) {
            const auto found = appWindows.constFind(id);
            if (found == appWindows.constEnd()) {
                continue;
            }
            entries.append({window, id, found->label});
        } else {
            // Without OS details: at least drop untitled windows and our own.
            const QString title = window.description();
            if (title.isEmpty() || title.startsWith(QCoreApplication::applicationName())) {
                continue;
            }
            entries.append({window, id, title});
        }
    }
    // Alphabetical, so an app's windows sit together.
    std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
        return QString::localeAwareCompare(a.label, b.label) < 0;
    });

    m_windows.clear();
    m_windowLabels.clear();
    m_windowIds.clear();
    m_selectedWindow = -1;
    for (const Entry &entry : entries) {
        // Keep the choice: same window id, or (without ids) the same label.
        const bool same = previousId != 0 ? entry.id == previousId
                                          : (!previousLabel.isEmpty() && entry.label == previousLabel);
        if (same && m_selectedWindow < 0) {
            m_selectedWindow = static_cast<int>(m_windows.size());
        }
        m_windows.append(entry.window);
        m_windowLabels.append(entry.label);
        m_windowIds.append(entry.id);
    }
    emit windowsChanged();
    updateScreen();
}

QString CaptureSources::targetLabel() const {
    const RecordingSettings *settings = RecordingSettings::instance();
    const QScreen *screen = DeviceCatalog::findScreen(settings->screenId());
    const QString screenName = screen != nullptr ? screen->name() : tr("no screen");
    switch (settings->captureTarget()) {
    case RecordingSettings::CaptureTarget::Window:
        if (m_selectedWindow >= 0 && m_selectedWindow < m_windowLabels.size()) {
            return m_windowLabels.at(m_selectedWindow);
        }
        return tr("No window chosen");
    case RecordingSettings::CaptureTarget::Region:
        return tr("Region %1 × %2 · %3")
            .arg(settings->region().width())
            .arg(settings->region().height())
            .arg(screenName);
    case RecordingSettings::CaptureTarget::Screen:
        break;
    }
    return tr("Entire screen · %1").arg(screenName);
}

QRect CaptureSources::targetBounds() const {
    const RecordingSettings *settings = RecordingSettings::instance();
    switch (settings->captureTarget()) {
    case RecordingSettings::CaptureTarget::Window:
        if (m_selectedWindow >= 0 && m_selectedWindow < m_windowIds.size() && m_windowIds.at(m_selectedWindow) != 0) {
            return appWindowBounds(m_windowIds.at(m_selectedWindow));
        }
        return {};
    case RecordingSettings::CaptureTarget::Region: {
        // The region is stored relative to its screen; the tag needs desktop coordinates.
        const QScreen *screen = DeviceCatalog::findScreen(settings->screenId());
        if (screen == nullptr) {
            return {};
        }
        return settings->region().translated(screen->geometry().topLeft());
    }
    case RecordingSettings::CaptureTarget::Screen: {
        const QScreen *screen = DeviceCatalog::findScreen(settings->screenId());
        return screen != nullptr ? screen->availableGeometry() : QRect();
    }
    }
    return {};
}

bool CaptureSources::captureIncludesPointer() const {
    if (RecordingSettings::instance()->captureTarget() == RecordingSettings::CaptureTarget::Window) {
#if defined(Q_OS_WIN)
        return true;  // Windows Graphics Capture adds it to window captures
#else
        return false;  // macOS window pictures and X11 window grabs have none
#endif
    }
    if (m_useExcludingCapture) {
        return false;  // our ScreenCaptureKit stream leaves it out on purpose
    }
#if defined(Q_OS_MACOS)
    return true;  // Qt's AVCaptureScreenInput (macOS before 12.3) draws it
#else
    return false;  // Windows (DXGI) and X11 screen grabs have none
#endif
}

// A region is cropped later from the full-screen picture, so it maps like its screen.
QRect CaptureSources::pointerTargetBounds() const {
    const RecordingSettings *settings = RecordingSettings::instance();
    if (settings->captureTarget() == RecordingSettings::CaptureTarget::Window) {
        if (!m_pointerWindowBoundsAge.isValid() || m_pointerWindowBoundsAge.elapsed() > 150) {
            m_pointerWindowBounds = targetBounds();
            m_pointerWindowBoundsAge.start();
        }
        return m_pointerWindowBounds;
    }
    const QScreen *screen = DeviceCatalog::findScreen(settings->screenId());
    return screen != nullptr ? screen->geometry() : QRect();
}

// What ends up in the video, on the desktop: unlike targetBounds(), all of a screen.
QRect CaptureSources::recordedArea() const {
    const RecordingSettings *settings = RecordingSettings::instance();
    if (settings->captureTarget() == RecordingSettings::CaptureTarget::Region) {
        const QScreen *screen = DeviceCatalog::findScreen(settings->screenId());
        return screen != nullptr ? settings->region().translated(screen->geometry().topLeft()) : QRect();
    }
    return pointerTargetBounds();
}

PointerOverlay CaptureSources::pointerOverlay() const {
    PointerOverlay overlay;
    const RecordingSettings *settings = RecordingSettings::instance();
    if (!settings->showPointer()) {
        return overlay;
    }
    auto toRect = [](const QRect &rect) {
        return core::RectD{static_cast<double>(rect.x()), static_cast<double>(rect.y()),
                           static_cast<double>(rect.width()), static_cast<double>(rect.height())};
    };
    const QPoint mouse = QCursor::pos();
    core::PointD at{static_cast<double>(mouse.x()), static_cast<double>(mouse.y())};
    bool mirrored = false;
    if (settings->pointerFromOtherScreens()) {
        const QRect recorded = recordedArea();
        const QScreen *mouseScreen = QGuiApplication::screenAt(mouse);
        if (!recorded.isEmpty() && mouseScreen != nullptr &&
            mouseScreen != QGuiApplication::screenAt(recorded.center())) {
            at = core::mirrorPointer(at, toRect(mouseScreen->geometry()), toRect(recorded));
            mirrored = true;
        }
    }
    // A pointer on another monitor is never in the capture, whatever the method.
    overlay.arrow = mirrored || !captureIncludesPointer();
    overlay.highlight = settings->highlightPointer();
    if (!overlay.arrow && !overlay.highlight) {
        return overlay;
    }
    const core::PointerPlacement placement = core::placePointer(at, toRect(pointerTargetBounds()));
    overlay.visible = placement.visible;
    overlay.tip = QPointF(placement.tip.x, placement.tip.y);
    overlay.height = placement.height;
    return overlay;
}

void CaptureSources::setSelectedWindow(int index) {
    if (index == m_selectedWindow) {
        return;
    }
    m_selectedWindow = index;
    emit windowsChanged();
    updateScreen();
}

void CaptureSources::releaseCamera() {
    if (m_camera == nullptr) {
        return;
    }
    m_cameraSession.setCamera(nullptr);
    m_camera.reset();  // the camera light turns off
    m_cameraDeviceId.clear();
    emit cameraActiveChanged();
}

void CaptureSources::updateCamera() {
    const RecordingSettings *settings = RecordingSettings::instance();
    const bool wanted = !settings->cameraId().isEmpty() && (wantsInputs() || m_bubbleVisible) &&
                        DeviceCatalog::instance()->cameraAllowed();

    // The stand-in camera goes through the same sink as a real one's frames.
    const bool demo = settings->cameraId() == QLatin1String(DeviceCatalog::kDemoCameraId);
    if (wanted && demo && !m_demoCamera.isActive()) {
        releaseCamera();
        const QImage image(DeviceCatalog::demoCameraImage());
        if (image.isNull()) {
            setCameraError(tr("The demo camera picture can't be read."));
            return;
        }
        setCameraError(QString());
        const QVideoFrame frame(image.convertToFormat(QImage::Format_RGB32));
        disconnect(&m_demoCamera, nullptr, this, nullptr);
        connect(&m_demoCamera, &QTimer::timeout, this, [this, frame] { m_cameraSink.setVideoFrame(frame); });
        m_demoCamera.start(33);
        emit cameraActiveChanged();
        return;
    }
    if (!(wanted && demo) && m_demoCamera.isActive()) {
        m_demoCamera.stop();
        emit cameraActiveChanged();
    }
    if (demo) {
        return;
    }
    const std::optional<QCameraDevice> device = DeviceCatalog::findCamera(settings->cameraId());

    if (!wanted || !device) {
        releaseCamera();
        if (wanted && !settings->cameraId().isEmpty()) {
            setCameraError(tr("The selected camera is not connected."));
        }
        return;
    }
    if (m_camera != nullptr && m_cameraDeviceId == settings->cameraId()) {
        return;
    }

    releaseCamera();
    setCameraError(QString());
    m_camera = std::make_unique<QCamera>(*device);
    m_cameraDeviceId = settings->cameraId();
    const QCameraFormat format = pickCameraFormat(*device);
    if (!format.isNull()) {
        m_camera->setCameraFormat(format);
        m_cameraResolution = format.resolution();
        emit cameraResolutionChanged();
        emit outputSizeChanged();
    }
    connect(m_camera.get(), &QCamera::activeChanged, this, &CaptureSources::cameraActiveChanged);
    connect(m_camera.get(), &QCamera::errorOccurred, this, [this](QCamera::Error, const QString &message) {
        setCameraError(message.isEmpty() ? tr("The camera stopped working.") : message);
    });
    m_cameraSession.setCamera(m_camera.get());
    m_camera->start();
}

QSize CaptureSources::screenSize() const {
    const RecordingSettings *settings = RecordingSettings::instance();
    switch (settings->captureTarget()) {
    case RecordingSettings::CaptureTarget::Window:
        return m_windowFrameSize;  // known once the first frame arrives
    case RecordingSettings::CaptureTarget::Region: {
        const QScreen *screen = DeviceCatalog::findScreen(settings->screenId());
        const QRectF crop = sourceCrop();
        const QSize full = DeviceCatalog::screenPixelSize(screen);
        return {qRound(crop.width() * full.width()), qRound(crop.height() * full.height())};
    }
    case RecordingSettings::CaptureTarget::Screen:
        break;
    }
    return DeviceCatalog::screenPixelSize(DeviceCatalog::findScreen(settings->screenId()));
}

QRectF CaptureSources::sourceCrop() const {
    const RecordingSettings *settings = RecordingSettings::instance();
    if (settings->captureTarget() != RecordingSettings::CaptureTarget::Region) {
        return {0.0, 0.0, 1.0, 1.0};
    }
    const QScreen *screen = DeviceCatalog::findScreen(settings->screenId());
    if (screen == nullptr) {
        return {};
    }
    // Region is stored in the screen's logical coordinates; normalize and keep it on screen.
    const QSizeF size = screen->geometry().size();
    const QRectF normalized(settings->region().x() / size.width(), settings->region().y() / size.height(),
                            settings->region().width() / size.width(), settings->region().height() / size.height());
    return normalized.intersected(QRectF(0.0, 0.0, 1.0, 1.0));
}

QSize CaptureSources::outputSize() const {
    const RecordingSettings *settings = RecordingSettings::instance();
    const QSize screen = screenSize();
    const core::PixelSize size = core::computeCaptureSize(core::PixelSize{screen.width(), screen.height()},
                                                          static_cast<core::ResolutionPreset>(settings->resolution()));
    return {size.width, size.height};
}

void CaptureSources::addScreenPreview(QVideoSink *sink) {
    if (sink != nullptr && !m_screenPreviews.contains(sink)) {
        m_screenPreviews.append(sink);
    }
}

void CaptureSources::removeScreenPreview(QVideoSink *sink) {
    m_screenPreviews.removeAll(sink);
}

void CaptureSources::addCameraPreview(QVideoSink *sink) {
    if (sink != nullptr && !m_cameraPreviews.contains(sink)) {
        m_cameraPreviews.append(sink);
    }
}

void CaptureSources::removeCameraPreview(QVideoSink *sink) {
    m_cameraPreviews.removeAll(sink);
}

void CaptureSources::setScreenError(const QString &error) {
    if (m_screenError != error) {
        m_screenError = error;
        emit screenErrorChanged();
    }
}

void CaptureSources::setCameraError(const QString &error) {
    if (m_cameraError != error) {
        m_cameraError = error;
        emit cameraErrorChanged();
    }
}
