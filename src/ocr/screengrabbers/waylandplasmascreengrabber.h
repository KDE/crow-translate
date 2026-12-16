/*
 * SPDX-FileCopyrightText: 2018 Hennadii Chernyshchyk <genaloner@gmail.com>
 * SPDX-FileCopyrightText: 2022 Volk Milit <javirrdar@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef WAYLANDPLASMASCREENGRABBER_H
#define WAYLANDPLASMASCREENGRABBER_H

#include "dbusscreengrabber.h"

#include <QDBusInterface>
#include <QDBusUnixFileDescriptor>
#include <QFuture>
#include <QImage>
#include <QPoint>
#include <QPromise>

class WaylandPlasmaScreenGrabber : public DBusScreenGrabber
{
    Q_OBJECT
    Q_DISABLE_COPY(WaylandPlasmaScreenGrabber)

public:
    explicit WaylandPlasmaScreenGrabber(QObject *parent = nullptr);

    static bool isAvailable();

public slots:
    void grab() override;
    void cancel() override;

private:
    enum class Capture { Screen,
                         Workspace,
                         ActiveScreen,
                         Interactive };
    struct Screenshot {
        QImage image;
        QString error;
    };

    void capture(Capture mode);
    static void readScreenshot(QPromise<Screenshot> &promise, const QDBusUnixFileDescriptor &reader, const QVariantMap &metadata);
    void deliverScreen(QImage image, const QVariantMap &metadata);
    void detectScreenFromWorkspace(const QImage &workspaceImage, const QPoint &cursorPos);
    void showPermissionWarning();
    uint getInterfaceVersion();

    QFuture<Screenshot> m_readImageFuture;
    //  https://invent.kde.org/plasma/kwin/-/blob/master/src/plugins/screenshot/org.kde.KWin.ScreenShot2.xml?ref_type=heads
    QDBusInterface m_interface;
    uint m_version = 0;
};

#endif // WAYLANDPLASMASCREENGRABBER_H
