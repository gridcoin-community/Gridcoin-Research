// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_NOTIFICATORTESTS_H
#define BITCOIN_QT_TEST_NOTIFICATORTESTS_H

#include <QDBusContext>
#include <QDBusMessage>
#include <QList>
#include <QObject>
#include <QStringList>
#include <QTemporaryDir>
#include <QVariantMap>

#include <memory>

class QProcess;

//! Points this process at a session bus of its own for as long as it lives, so
//! that no test reaches the desktop of whoever runs it. Where no bus can be
//! started the address is one that nothing can connect to.
class PrivateSessionBus
{
public:
    PrivateSessionBus();
    ~PrivateSessionBus();

private:
    QTemporaryDir m_dir;
    std::unique_ptr<QProcess> m_daemon;
};

//! Stands in for the desktop's notification service.
class FakeNotificationService : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.Notifications")

public:
    QStringList m_capabilities;
    bool m_answers = true;
    bool m_refuses = false;
    int m_capability_calls = 0;
    QList<QDBusMessage> m_notifications;

public slots:
    QStringList GetCapabilities();
    uint Notify(const QString& app_name, uint replaces_id, const QString& app_icon, const QString& summary,
                const QString& body, const QStringList& actions, const QVariantMap& hints, int expire_timeout);
};

class NotificatorTests : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void init();
    void cleanup();

    void markupServiceGetsAnEscapedBody();
    void plainServiceGetsTheBodyUnchanged();
    void iconIsSentAsImageData();
    void urgencyFollowsTheClass();
    void silentServiceDoesNotHoldUpTheCaller();
    void refusingServiceGetsNoMessage();

private:
    std::unique_ptr<FakeNotificationService> m_service;
};

#endif // BITCOIN_QT_TEST_NOTIFICATORTESTS_H
