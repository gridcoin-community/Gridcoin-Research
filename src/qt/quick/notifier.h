// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_NOTIFIER_H
#define BITCOIN_QT_QUICK_NOTIFIER_H

#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QtQml/qqmlregistration.h>

#include <functional>
#include <type_traits>
#include <vector>

class ClientModel;
class QJSEngine;
class QQmlEngine;
class ShellAdapter;
class WalletModel;

namespace GRC {
struct WalletEvent;
}

//! The QML singleton `Notifier`: the desktop notices. Each notice takes one
//! route: the system's notification service, else the tray icon of the root,
//! else, for a warning or an error, a core-message window. It is owned by
//! QmlProvider, which hands QML this instance through create(). GUI thread
//! only; it calls neither the node nor the wallet.
class Notifier : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(QObject* trayIcon READ trayIcon WRITE setTrayIcon NOTIFY trayIconChanged)

public:
    enum Kind { Information, Warning, Error };
    Q_ENUM(Kind)
    //! The route a notice took. Dropped: an information notice with neither a
    //! service nor a tray to show it.
    enum Route { System, Tray, Window, Dropped };
    Q_ENUM(Route)

    //! The system's notification service.
    struct Backend
    {
        //! Whether the system has one. When empty, there is none.
        std::function<bool()> available;
        //! Shows a notice; called only while available() returns true.
        std::function<void(Kind kind, const QString& title, const QString& text)> send;
    };

    //! `marker` identifies the provider that owns this instance. `shell` shows
    //! the notices that end in a window; it must outlive the notifier.
    Notifier(int marker, ShellAdapter& shell);

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static Notifier* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! Shows a translated text by the first route that can show it, and
    //! says which one that was.
    Q_INVOKABLE Route notify(Kind kind, const QString& title, const QString& text);

    //! Sets the system's service. With none set, the default, the tray icon is
    //! the first route; qml_main.cpp sets the real one.
    void setBackend(Backend backend);

    //! Shows a notice for each new wallet transaction, as the Widgets front end
    //! does: silent during the initial block download and while the option
    //! "Disable Transaction Notifications" is on. The models must outlive the
    //! matching detach().
    void attach(ClientModel& client, WalletModel& wallet);
    //! Disconnects from the wallet. A detach() before attach() does nothing.
    void detach();

    int marker() const { return m_marker; }
    QObject* trayIcon() const { return m_tray_icon; }
    //! The root's tray icon. Its `available` and `supportsMessages` are read
    //! for each notice, because Qt does not signal their changes.
    void setTrayIcon(QObject* tray_icon);

signals:
    void trayIconChanged();
    //! A notice for the root's tray icon.
    void trayNotice(Notifier::Kind kind, const QString& title, const QString& text);

private:
    bool trayShowsMessages() const;
    void onWalletEvents(const std::vector<GRC::WalletEvent>& events);

    int m_marker;
    ShellAdapter& m_shell;
    Backend m_backend;
    QPointer<QObject> m_tray_icon;
    ClientModel* m_client{nullptr};
    WalletModel* m_wallet{nullptr};
    QMetaObject::Connection m_wallet_events;
};

static_assert(!std::is_default_constructible_v<Notifier>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

//! The system's notification service: D-Bus in a build that has it, the
//! notification centre on macOS, none on Windows, whose notices go through the
//! tray icon. The service is looked up at the first notice, so the application
//! must have its name by then.
Notifier::Backend MakeSystemNotifierBackend();

#endif // BITCOIN_QT_QUICK_NOTIFIER_H
