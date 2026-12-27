// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/test/notificatortests.h"

#include "qt/notificator.h"

#include <QColor>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusPendingCallWatcher>
#include <QElapsedTimer>
#include <QFile>
#include <QIcon>
#include <QPixmap>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTest>

#if QT_CONFIG(process)
#include <QProcess>
#else
class QProcess {}; // Lets PrivateSessionBus hold its (then always empty) pointer.
#endif

//!
//! \file notificatortests.cpp
//! \brief What Notificator sends to a desktop notification service.
//!
//! The service is a fake one on a private bus. Without dbus-daemon, or with a Qt
//! that has no QProcess (the depends build), there is no such bus and the cases
//! skip.
//!

namespace {
const char* const SERVICE = "org.freedesktop.Notifications";
const char* const SERVICE_PATH = "/org/freedesktop/Notifications";
const char* const NO_BUS = "unix:path=/nonexistent/test_gridcoin-qt";
const char* const FAKE_CONNECTION = "fake-notification-service";
const QString BODY = QStringLiteral("<b>x</b> & \"y\"\nz");

//! Whether a private bus can be had here at all.
bool HasBusDaemon()
{
#if QT_CONFIG(process) && !defined(Q_OS_WIN)
    return !QStandardPaths::findExecutable("dbus-daemon").isEmpty();
#else
    return false;
#endif
}

QDBusMessage CapabilityCall()
{
    return QDBusMessage::createMethodCall(SERVICE, SERVICE_PATH, SERVICE, "GetCapabilities");
}

//! Waits until everything sent before has been handled, by asking one more
//! question on the Notificator's connection: calls and answers keep their order.
void Settle()
{
    QDBusPendingCallWatcher probe(QDBusConnection::sessionBus().asyncCall(CapabilityCall()));
    QSignalSpy finished(&probe, &QDBusPendingCallWatcher::finished);
    QTRY_COMPARE(finished.count(), 1);
}

//! One message, sent once the Notificator has its answer, and its arrival.
void Send(FakeNotificationService& service, Notificator& notificator,
          Notificator::Class cls = Notificator::Information, const QIcon& icon = QIcon())
{
    Settle();
    if (QTest::currentTestFailed()) return;
    service.m_notifications.clear();
    notificator.notify(cls, "<i>title</i>", BODY, icon, 1234);
    Settle();
    if (QTest::currentTestFailed()) return;
    QCOMPARE(service.m_notifications.size(), 1);
}

QVariantMap Hints(const FakeNotificationService& service)
{
    return qdbus_cast<QVariantMap>(service.m_notifications.first().arguments().at(6));
}
} // anonymous namespace

PrivateSessionBus::PrivateSessionBus()
{
    qputenv("DBUS_SESSION_BUS_ADDRESS", NO_BUS);

#if QT_CONFIG(process) && !defined(Q_OS_WIN)
    if (!HasBusDaemon()) return;

    // Its own configuration, because the stock one lets the bus start the
    // services installed on this machine.
    QFile config(m_dir.filePath("bus.conf"));
    if (!m_dir.isValid() || !config.open(QIODevice::WriteOnly)) return;
    config.write("<busconfig><type>session</type><listen>unix:dir=" + QFile::encodeName(m_dir.path()) + "</listen>"
                 "<policy context=\"default\"><allow send_destination=\"*\"/><allow receive_sender=\"*\"/><allow own=\"*\"/></policy></busconfig>");
    config.close();

    // The shell ends the daemon when its input closes, which also happens when
    // this process dies without running the destructor.
    m_daemon = std::make_unique<QProcess>();
    m_daemon->start("/bin/sh", {"-c",
        "dbus-daemon --nofork --nopidfile --print-address --config-file=\"$1\" & cat > /dev/null; kill $!",
        "sh", config.fileName()});
    if (m_daemon->waitForStarted() && m_daemon->waitForReadyRead()) {
        qputenv("DBUS_SESSION_BUS_ADDRESS", m_daemon->readLine().trimmed());
    }
#endif
}

PrivateSessionBus::~PrivateSessionBus()
{
#if QT_CONFIG(process) && !defined(Q_OS_WIN)
    if (m_daemon) {
        m_daemon->closeWriteChannel();
        m_daemon->waitForFinished(5000);
    }
#endif
}

QStringList FakeNotificationService::GetCapabilities()
{
    ++m_capability_calls;
    if (!m_answers) setDelayedReply(true);
    if (m_refuses) sendErrorReply(QDBusError::NotSupported, "refused by the fake");
    return m_capabilities;
}

uint FakeNotificationService::Notify(const QString&, uint, const QString&, const QString&, const QString&,
                                     const QStringList&, const QVariantMap&, int)
{
    m_notifications.append(message());
    return m_notifications.size();
}

void NotificatorTests::initTestCase()
{
    if (!HasBusDaemon()) {
        QSKIP("needs dbus-daemon and a Qt with QProcess");
    }
    // Not reasons to skip: with a daemon at hand, no usable bus is a broken test.
    QVERIFY2(qgetenv("DBUS_SESSION_BUS_ADDRESS") != NO_BUS, "dbus-daemon gave no address");
    QVERIFY(QDBusConnection::sessionBus().isConnected());
}

void NotificatorTests::init()
{
    m_service = std::make_unique<FakeNotificationService>();
    QDBusConnection bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, FAKE_CONNECTION);
    QVERIFY(bus.registerObject(SERVICE_PATH, m_service.get(), QDBusConnection::ExportAllSlots));
    QVERIFY(bus.registerService(SERVICE));
}

void NotificatorTests::cleanup()
{
    QDBusConnection::disconnectFromBus(FAKE_CONNECTION);
    m_service.reset();
}

void NotificatorTests::markupServiceGetsAnEscapedBody()
{
    m_service->m_capabilities = QStringList{"actions", "body", "body-markup"};
    Notificator notificator("program", nullptr, nullptr);
    Send(*m_service, notificator);
    if (QTest::currentTestFailed()) return;

    const QDBusMessage sent = m_service->m_notifications.first();
    QCOMPARE(sent.signature(), QStringLiteral("susssasa{sv}i"));
    QCOMPARE(sent.arguments().at(0).toString(), QStringLiteral("program"));
    // The specification gives the summary no markup.
    QCOMPARE(sent.arguments().at(3).toString(), QStringLiteral("<i>title</i>"));
    QCOMPARE(sent.arguments().at(4).toString(), QStringLiteral("&lt;b&gt;x&lt;/b&gt; &amp; &quot;y&quot;\nz"));
    QCOMPARE(sent.arguments().at(7).toInt(), 1234);
}

void NotificatorTests::plainServiceGetsTheBodyUnchanged()
{
    m_service->m_capabilities = QStringList{"actions", "body"};
    Notificator notificator("program", nullptr, nullptr);
    Send(*m_service, notificator);
    if (QTest::currentTestFailed()) return;

    QCOMPARE(m_service->m_notifications.first().arguments().at(4).toString(), BODY);
}

void NotificatorTests::iconIsSentAsImageData()
{
    QPixmap pixmap(128, 128);
    pixmap.fill(QColor(0x11, 0x22, 0x33));
    Notificator notificator("program", nullptr, nullptr);
    Send(*m_service, notificator, Notificator::Information, QIcon(pixmap));
    if (QTest::currentTestFailed()) return;

    const QVariantMap hints = Hints(*m_service);
    QCOMPARE(hints.keys(), (QStringList{"image-data", "urgency"}));
    const QDBusArgument image = hints.value("image-data").value<QDBusArgument>();
    QCOMPARE(image.currentSignature(), QStringLiteral("(iiibiiay)"));

    int width, height, stride, bits_per_sample, channels;
    bool has_alpha;
    QByteArray data;
    image.beginStructure();
    image >> width >> height >> stride >> has_alpha >> bits_per_sample >> channels >> data;
    image.endStructure();
    QCOMPARE(width, 128);
    QCOMPARE(height, 128);
    QCOMPARE(stride, 128 * 4);
    QCOMPARE(has_alpha, true);
    QCOMPARE(bits_per_sample, 8);
    QCOMPARE(channels, 4);
    QCOMPARE(data.size(), 128 * 128 * 4);
    QCOMPARE(data.left(4).toHex(), QByteArray("112233ff"));
}

void NotificatorTests::urgencyFollowsTheClass()
{
    Notificator notificator("program", nullptr, nullptr);
    // Critical comes last: without a service it would open a modal dialog.
    const QList<QPair<Notificator::Class, int>> levels{
        {Notificator::Information, 0}, {Notificator::Warning, 1}, {Notificator::Critical, 2}};
    for (const auto& level : levels) {
        Send(*m_service, notificator, level.first);
        if (QTest::currentTestFailed()) return;
        const QVariant urgency = Hints(*m_service).value("urgency");
        QCOMPARE(urgency.userType(), int{QMetaType::UChar});
        QCOMPARE(urgency.toInt(), level.second);
    }
}

void NotificatorTests::silentServiceDoesNotHoldUpTheCaller()
{
    m_service->m_answers = false;
    QElapsedTimer timer;
    timer.start();
    Notificator notificator("program", nullptr, nullptr);
    // A blocking call would wait for its timeout, 25 seconds by default: the fake
    // runs in this thread and cannot answer meanwhile.
    QVERIFY2(timer.elapsed() < 10000, "the constructor waited for the service");

    QTRY_COMPARE(m_service->m_capability_calls, 1);
    notificator.notify(Notificator::Information, "title", BODY);
    // Sent after the message, so handled after it; no answer to wait for here.
    QVERIFY(QDBusConnection::sessionBus().send(CapabilityCall()));
    QTRY_COMPARE(m_service->m_capability_calls, 2);
    QCOMPARE(m_service->m_notifications.size(), 0);
}

void NotificatorTests::refusingServiceGetsNoMessage()
{
    m_service->m_refuses = true;
    Notificator notificator("program", nullptr, nullptr);
    Settle();
    if (QTest::currentTestFailed()) return;
    QCOMPARE(m_service->m_capability_calls, 2); // the Notificator's and the probe
    notificator.notify(Notificator::Information, "title", BODY);
    Settle();
    if (QTest::currentTestFailed()) return;
    QCOMPARE(m_service->m_notifications.size(), 0);
}
