/*
 * SPDX-FileCopyrightText: 2018 Hennadii Chernyshchyk <genaloner@gmail.com>
 * SPDX-FileCopyrightText: 2022 Volk Milit <javirrdar@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "waylandplasmascreengrabber.h"

#include <QCursor>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDebug>
#include <QGuiApplication>
#include <QScreen>
#include <QSystemTrayIcon>
#include <QtConcurrent>

#include <array>
#include <fcntl.h>
#include <sys/select.h>
#include <unistd.h>

WaylandPlasmaScreenGrabber::WaylandPlasmaScreenGrabber(QObject *parent)
    : DBusScreenGrabber(parent)
    , m_interface(QStringLiteral("org.kde.KWin.ScreenShot2"),
                  QStringLiteral("/org/kde/KWin/ScreenShot2"),
                  QStringLiteral("org.kde.KWin.ScreenShot2"))
{
    // Get interface version on construction
    m_version = getInterfaceVersion();
    qDebug() << "WaylandPlasmaScreenGrabber: Detected KWin ScreenShot2 interface version:" << m_version;
}

bool WaylandPlasmaScreenGrabber::isAvailable()
{
    const QDBusInterface interface(QStringLiteral("org.kde.KWin.ScreenShot2"),
                                   QStringLiteral("/org/kde/KWin/ScreenShot2"),
                                   QStringLiteral("org.kde.KWin.ScreenShot2"));
    return interface.isValid();
}

void WaylandPlasmaScreenGrabber::grab()
{
    cancel();
    if (m_version >= 4)
        capture(Capture::ActiveScreen);
    else if (m_version == 3)
        capture(Capture::Workspace);
    else
        capture(Capture::Screen);
}

void WaylandPlasmaScreenGrabber::capture(Capture mode)
{
    std::array<int, 2> pipe;
    if (pipe2(pipe.data(), O_CLOEXEC | O_NONBLOCK) != 0) {
        std::array<char, 80> tmp_buf{};
        showError(tr("Unable to create pipe: %1.").arg(strerror_r(errno, tmp_buf.data(), tmp_buf.size())));
        return;
    }

    QDBusUnixFileDescriptor reader;
    reader.giveFileDescriptor(pipe[0]);
    QDBusUnixFileDescriptor writer;
    writer.giveFileDescriptor(pipe[1]);

    QVariantMap options;
    options["include-cursor"] = false;
    options["native-resolution"] = true;

    QString screenName;
    QDBusPendingReply<QVariantMap> reply;
    switch (mode) {
    case Capture::ActiveScreen:
        reply = m_interface.asyncCall(QStringLiteral("CaptureActiveScreen"), options, QVariant::fromValue(writer));
        break;
    case Capture::Workspace:
        reply = m_interface.asyncCall(QStringLiteral("CaptureWorkspace"), options, QVariant::fromValue(writer));
        break;
    case Capture::Screen: {
        const auto *screen = QGuiApplication::screenAt(QCursor::pos());
        if (!screen) {
            showError(tr("Unable to detect active screen for screenshot"));
            return;
        }
        screenName = screen->name();
        reply = m_interface.asyncCall(QStringLiteral("CaptureScreen"), screenName, options, QVariant::fromValue(writer));
        break;
    }
    case Capture::Interactive:
        options["include-decoration"] = true;
        options["include-shadow"] = true;
        reply = m_interface.asyncCall(QStringLiteral("CaptureInteractive"), 1u, options, QVariant::fromValue(writer));
        break;
    }

    m_callWatcher = new QDBusPendingCallWatcher(reply, this);
    connect(m_callWatcher, &QDBusPendingCallWatcher::finished, this, [this, reader, mode, screenName](QDBusPendingCallWatcher *watcher) {
        if (watcher != m_callWatcher)
            return;

        const auto reply = readReply<QVariantMap>();
        if (reply.isError()) {
            if (mode != Capture::Interactive && reply.error().name() == "org.kde.KWin.ScreenShot2.Error.NoAuthorized") {
                showPermissionWarning();
                capture(Capture::Interactive);
                return;
            }
            showError(reply.error().message());
            return;
        }

        QVariantMap metadata = reply.value();
        if (mode == Capture::Screen)
            metadata.insert("screen", screenName);

        m_readImageFuture = QtConcurrent::run(&WaylandPlasmaScreenGrabber::readScreenshot, reader, metadata);
        m_readImageFuture.then(this, [this, mode, metadata](Screenshot result) {
            if (result.image.isNull()) {
                showError(result.error);
            } else if (mode == Capture::Workspace) {
                detectScreenFromWorkspace(result.image, QCursor::pos());
            } else {
                deliverScreen(result.image, metadata);
            }
        });
    });
}

void WaylandPlasmaScreenGrabber::cancel()
{
    DBusScreenGrabber::cancel();
    m_readImageFuture.cancel();
}

void WaylandPlasmaScreenGrabber::deliverScreen(QImage image, const QVariantMap &metadata)
{
    const QString name = metadata.value("screen").toString();
    QScreen *screen = nullptr;
    const auto screens = QGuiApplication::screens();
    for (auto *candidate : screens) {
        if (!name.isEmpty() && candidate->name() == name) {
            screen = candidate;
            break;
        }
    }
    if (!screen)
        screen = QGuiApplication::screenAt(QCursor::pos());
    if (!screen)
        screen = QGuiApplication::primaryScreen();
    if (!screen) {
        showError(tr("Unable to determine target screen"));
        return;
    }

    const qreal scale = metadata.value("scale").toDouble();
    image.setDevicePixelRatio(scale > 0.0 ? scale : screen->devicePixelRatio());
    emit grabbed({{screen, image}});
}

namespace
{
// ScreenShot2 supplies native pixel dimensions. QScreen::geometry() is logical.
QImage imageFromRawData(const QByteArray &data, const QVariantMap &metadata)
{
    const int width = metadata.value("width").toInt();
    const int height = metadata.value("height").toInt();
    const auto format = metadata.value("format").value<QImage::Format>();
    const qsizetype stride = metadata.value("stride").toInt();
    if (width <= 0 || height <= 0 || stride < 0)
        return {};

    // A zero stride lets Qt derive the row size from the pixel format.
    const QImage view(reinterpret_cast<const uchar *>(data.constData()), width, height, stride, format);
    if (view.isNull() || data.size() < view.sizeInBytes())
        return {};

    return view.copy();
}
} // namespace

void WaylandPlasmaScreenGrabber::readScreenshot(QPromise<Screenshot> &promise, const QDBusUnixFileDescriptor &reader, const QVariantMap &metadata)
{
    const int socketDescriptor = reader.fileDescriptor();
    QByteArray data;
    fd_set readset;
    FD_ZERO(&readset);
    FD_SET(socketDescriptor, &readset);
    timeval timeout{30, 0};
    std::array<char, 4096 * 16> buffer;

    forever {
        if (promise.isCanceled())
            return;

        const int ready = select(FD_SETSIZE, &readset, nullptr, nullptr, &timeout);
        if (ready < 0) {
            std::array<char, 80> tmp_buf{};
            promise.addResult(Screenshot{{}, tr("Unable to wait for socket readiness: %1.").arg(strerror_r(errno, tmp_buf.data(), tmp_buf.size()))});
            return;
        }

        if (ready == 0) {
            promise.addResult(Screenshot{{}, tr("Timeout reading from pipe.")});
            return;
        }

        const ssize_t bytesRead = read(socketDescriptor, buffer.data(), buffer.size());
        if (bytesRead < 0) {
            std::array<char, 80> tmp_buf{};
            promise.addResult(Screenshot{{}, tr("Unable to read data from socket: %1.").arg(strerror_r(errno, tmp_buf.data(), tmp_buf.size()))});
            return;
        }
        if (bytesRead == 0) {
            const QImage image = imageFromRawData(data, metadata);
            if (image.isNull())
                promise.addResult(Screenshot{{}, tr("Received invalid or incomplete screenshot data.")});
            else
                promise.addResult(Screenshot{image, {}});
            return;
        }

        data.append(buffer.data(), static_cast<int>(bytesRead));
    }
}

uint WaylandPlasmaScreenGrabber::getInterfaceVersion()
{
    QDBusInterface interface(QStringLiteral("org.kde.KWin.ScreenShot2"),
                             QStringLiteral("/org/kde/KWin/ScreenShot2"),
                             QStringLiteral("org.kde.KWin.ScreenShot2"));

    if (!interface.isValid()) {
        qDebug() << "WaylandPlasmaScreenGrabber: Interface not valid, assuming version 2";
        return 2;
    }

    // Try to get version property
    const QVariant versionVariant = interface.property("Version");
    if (versionVariant.isValid()) {
        bool ok = false;
        const uint version = versionVariant.toUInt(&ok);
        if (ok && version > 0) {
            return version;
        }
    }

    // Fallback: try to detect based on available methods
    const QDBusReply<QStringList> introspectReply = interface.call("Introspect");
    if (introspectReply.isValid()) {
        const QStringList methods = introspectReply.value();
        if (methods.contains("CaptureWorkspace")) {
            return 3; // Has CaptureWorkspace, so at least version 3
        }
    }

    // Default to version 2 if we can't determine
    qDebug() << "WaylandPlasmaScreenGrabber: Unable to determine version, assuming version 2";
    return 2;
}

void WaylandPlasmaScreenGrabber::detectScreenFromWorkspace(const QImage &workspaceImage, const QPoint &cursorPos)
{
    qDebug() << "WaylandPlasmaScreenGrabber: Detecting screen from workspace, cursor at:" << cursorPos;

    // Find which screen contains the cursor position
    const auto screens = QGuiApplication::screens();
    QScreen *targetScreen = nullptr;

    for (auto *screen : screens) {
        if (screen->geometry().contains(cursorPos)) {
            targetScreen = screen;
            break;
        }
    }

    if (targetScreen == nullptr) {
        qDebug() << "WaylandPlasmaScreenGrabber: No screen contains cursor, using primary screen";
        targetScreen = QGuiApplication::primaryScreen();
    }

    if (targetScreen == nullptr) {
        showError(tr("Unable to determine target screen"));
        return;
    }

    // Workspace rect in logical coordinates (screens may have negative offsets)
    QRect workspaceRect;
    for (auto *screen : screens) {
        workspaceRect = workspaceRect.united(screen->geometry());
    }

    // workspaceImage is native-resolution while workspaceRect is logical.
    // Derive the scale factor rather than assuming it matches devicePixelRatio() exactly.
    const qreal scaleX = workspaceRect.width() > 0
        ? static_cast<qreal>(workspaceImage.width()) / workspaceRect.width()
        : 1.0;
    const qreal scaleY = workspaceRect.height() > 0
        ? static_cast<qreal>(workspaceImage.height()) / workspaceRect.height()
        : 1.0;

    const QRect screenGeometry = targetScreen->geometry();
    const QRectF logicalExtractRect = screenGeometry.translated(-workspaceRect.topLeft());
    const QRect extractRect(
        qRound(logicalExtractRect.x() * scaleX),
        qRound(logicalExtractRect.y() * scaleY),
        qRound(logicalExtractRect.width() * scaleX),
        qRound(logicalExtractRect.height() * scaleY));

    qDebug() << "WaylandPlasmaScreenGrabber: workspace" << workspaceImage.size() << "scale" << scaleX << "x" << scaleY
             << "extractRect" << extractRect;

    // Extract the screen portion from the workspace image
    QImage screenImage = workspaceImage.copy(extractRect);

    if (screenImage.isNull()) {
        showError(tr("Failed to extract screen area from workspace"));
        return;
    }

    screenImage.setDevicePixelRatio(targetScreen->devicePixelRatio());

    emit grabbed({{targetScreen, screenImage}});
}

void WaylandPlasmaScreenGrabber::showPermissionWarning()
{
    // Show a system tray notification about missing permissions
    if (QSystemTrayIcon::isSystemTrayAvailable()) {
        QSystemTrayIcon trayIcon;
        trayIcon.setIcon(QIcon::fromTheme("dialog-warning"));
        trayIcon.show();
        trayIcon.showMessage(
            tr("Screenshot Permission Required"),
            tr("Crow Translate needs permission to take screenshots. Please grant permission in your system settings or use the interactive screenshot mode."),
            QSystemTrayIcon::Warning,
            5000 // 5 seconds
        );
    } else {
        // Fallback to error dialog if no system tray
        showError(tr("Screenshot permission denied. Please grant permission in system settings or try interactive mode."));
    }
}
