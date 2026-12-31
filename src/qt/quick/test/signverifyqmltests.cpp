// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "signverifyqmltests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"
#include "signingfakes.h"
#include "windowtestutil.h"

#include <chainparams.h>
#include <interfaces/wallet.h>
#include <pubkey.h>
#include <qt/guiipcworker.h>
#include <qt/quick/addressbookadapter.h>
#include <qt/quick/addresslistmodel.h>
#include <qt/quick/clientstatus.h>
#include <qt/quick/clipboard.h>
#include <qt/quick/messagesigner.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/securityadapter.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/walletopgate.h>
#include <qt/test/modelfakes.h>

#include <QByteArray>
#include <QColor>
#include <QCoreApplication>
#include <QDebug>
#include <QFile>
#include <QFont>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QInputMethodEvent>
#include <QMetaMethod>
#include <QMetaObject>
#include <QModelIndex>
#include <QPoint>
#include <QPointF>
#include <QPointer>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QSize>
#include <QSizeF>
#include <QString>
#include <QStringList>
#include <QStyleHints>
#include <QTest>
#include <QTimer>
#include <QTranslator>
#include <QUrl>
#include <QVariant>
#include <QWindow>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using qml_test::Child;
using qml_test::Click;
using qml_test::EvaluateIn;
using qml_test::MarkingTranslator;
using qml_test::NoQuitOnLastWindow;
using qml_test::SigningFakeWallet;
using qml_test::Visible;

//! The carried root, as gridcoinresearch-qml loads it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};
const std::string PASSPHRASE = "correct horse";

QString Address(unsigned char b)
{
    return QString::fromStdString(qml_test::BookAddress(b));
}

QString Marker()
{
    return QString::fromLatin1(SigningFakeWallet::MARKER);
}

//! A signature of the right size, in Base64.
QString SignatureText()
{
    return QString::fromLatin1(QByteArray(static_cast<int>(CPubKey::COMPACT_SIGNATURE_SIZE), 'x').toBase64());
}

//! The text of an object. One that is not there gives a text of its own, so it
//! does not pass for an empty one.
QString Text(QObject* object)
{
    return object ? object->property("text").toString() : QStringLiteral("(no such item)");
}

bool Flag(QObject* object, const char* property)
{
    return object && object->property(property).toBool();
}

//! Pumps until the object has the keyboard.
bool GetsFocus(QObject* object)
{
    return object && qml_test::PumpUntil([object] { return Flag(object, "activeFocus"); }, qml_test::WAIT_BOUND);
}

bool Opened(QObject* popup)
{
    return popup && qml_test::PumpUntil([popup] { return Visible(popup); }, qml_test::WAIT_BOUND);
}

bool Closed(QObject* popup)
{
    return popup && qml_test::PumpUntil([popup] { return !Visible(popup); }, qml_test::WAIT_BOUND);
}

//! Processes events until a timer of `span`, started now, has fired. PumpFor
//! goes by the clock: when the event loop stands still meanwhile, it can end
//! before a shorter timer that is overdue has fired.
bool PumpPast(std::chrono::milliseconds span)
{
    const auto fired = std::make_shared<bool>(false);
    QTimer::singleShot(span, Qt::PreciseTimer, qApp, [fired] { *fired = true; });
    return qml_test::PumpUntil([&] { return *fired; }, qml_test::WAIT_BOUND);
}

//! Closes a window and waits until it is gone.
bool Closes(const QPointer<QWindow>& window)
{
    if (window) window->close();
    return qml_test::PumpUntil([&window] { return !window || !window->isVisible(); }, qml_test::WAIT_BOUND);
}

//! Chooses a menu entry by emitting its triggered signal.
bool Trigger(QObject* entry)
{
    return entry && QMetaObject::invokeMethod(entry, "triggered");
}

//! True if `point` of the item's window is in the window, and in every item above
//! `item` that clips what it holds.
bool Reachable(const QQuickItem* item, const QPoint& point)
{
    for (const QQuickItem* up = item->parentItem(); up; up = up->parentItem()) {
        const bool bounds = up->clip() || !up->parentItem();
        if (bounds && !up->contains(up->mapFromScene(QPointF(point)))) return false;
    }
    return true;
}

//! Clicks the centre of an item with a real mouse press and release on its
//! window, once the layout has settled: the item is on show, has a size, and
//! has its centre at the same place, inside the window, on two looks a frame
//! apart. False without an item, or when that does not come. The item may be
//! disabled.
bool MouseClick(QObject* object, Qt::MouseButton button = Qt::LeftButton)
{
    const QPointer<QQuickItem> item = qobject_cast<QQuickItem*>(object);
    if (!item) return false;
    QPoint centre;
    const auto look = [&item, &centre] {
        if (!item || !item->window() || !item->isVisible() || item->width() <= 0 || item->height() <= 0) return false;
        centre = item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
        return Reachable(item, centre);
    };
    const bool settled = qml_test::PumpUntil(
        [&] {
            if (!look()) return false;
            const QPoint before = centre;
            qml_test::PumpFor(20ms);
            return look() && centre == before;
        },
        qml_test::WAIT_BOUND);
    if (!settled) return false;
    QTest::mouseClick(item->window(), button, Qt::NoModifier, centre);
    return true;
}

//! The colour a field or a text is drawn in.
QColor Colour(QObject* object)
{
    return object ? object->property("color").value<QColor>() : QColor();
}

//! How many popups are on show in the tree of `item`, tooltips too.
int PopupsShown(const QQuickItem* item)
{
    if (!item || !item->isVisible()) return 0;
    int count = item->inherits("QQuickPopupItem") ? 1 : 0;
    for (const QQuickItem* child : item->childItems()) count += PopupsShown(child);
    return count;
}

//! True if a visible item in the tree of `item` draws `text`.
bool Draws(const QQuickItem* item, const QString& text)
{
    if (!item || !item->isVisible()) return false;
    if (item->property("text").toString() == text) return true;
    for (const QQuickItem* child : item->childItems()) {
        if (Draws(child, text)) return true;
    }
    return false;
}

//! The delegate of `row` in a ListView, once it exists; null if none comes. The view
//! is laid out first: until then it has the delegates in their places from before
//! the last change of the list.
QQuickItem* Delegate(QObject* list, int row)
{
    if (!list) return nullptr;
    QQuickItem* item = nullptr;
    qml_test::PumpUntil(
        [&] {
            item = nullptr;
            if (!QMetaObject::invokeMethod(list, "forceLayout")) return false;
            QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, item), Q_ARG(int, row));
            return item != nullptr;
        },
        qml_test::WAIT_BOUND);
    return item;
}

QStringList Addresses(const AddressListModel& list)
{
    QStringList values;
    for (int row = 0; row < list.rowCount(); ++row) {
        values.append(list.data(list.index(row, 0), AddressListModel::AddressRole).toString());
    }
    return values;
}

//! The window named `name` that is on show, once it is; null if none comes.
QWindow* WaitWindow(const char* name)
{
    QWindow* found = nullptr;
    qml_test::PumpUntil(
        [&] {
            for (QWindow* window : QGuiApplication::allWindows()) {
                if (window->isVisible() && window->objectName() == QLatin1String(name)) found = window;
            }
            return found != nullptr;
        },
        qml_test::WAIT_BOUND);
    return found;
}

//! A translator for the dialog's labels and the row menu's, with the mnemonic
//! form other locales use: a "(&X)" group, once after a space. "&&" is an
//! ampersand.
class MnemonicTranslator : public QTranslator
{
public:
    QString translate(const char* context, const char* source_text, const char* disambiguation = nullptr,
                      int n = -1) const override
    {
        Q_UNUSED(disambiguation);
        Q_UNUSED(n);
        const QByteArray name(context);
        if (name != "SignVerifyMessageDialog" && name != "AddressBookPage") return QString();
        const QByteArray source(source_text);
        if (source == "&Sign Message") return QStringLiteral("tab one(&S)");
        if (source == "Sign &Message") return QStringLiteral("sign it (&M)");
        if (source == "&Verify Message") return QStringLiteral("verify it (&V)");
        if (source == "Clear &All") return QStringLiteral("clear && it(&A)");
        return QString();
    }

    bool isEmpty() const override { return false; }
};

//! The real root over the model harness, as GuiMain builds it, with a scripted
//! wallet: 1 to 3 are receiving addresses, 5 to 7 sending ones.
struct RootFixture {
    explicit RootFixture(bool show = true) : harness(Filled())
    {
        wallet.setPassphrase(PASSPHRASE);
        fe.createSplash();
        try {
            bridge = fe.construct();
        } catch (const std::exception& e) {
            qWarning().noquote() << "construct() threw:" << e.what();
            return;
        }
        if (!fe.rootObject()) return;
        fe.attachModels(harness.bundle());
        if (show) fe.showMain(false);
    }
    RootFixture(const RootFixture&) = delete;
    RootFixture& operator=(const RootFixture&) = delete;

    static std::unique_ptr<qt_test::QmlFakeWallet> Filled()
    {
        auto filled = std::make_unique<SigningFakeWallet>();
        for (const unsigned char b : {1, 2, 3}) {
            filled->fill(qml_test::BookAddress(b), "mine", true);
        }
        for (const unsigned char b : {5, 6, 7}) {
            filled->fill(qml_test::BookAddress(b), "theirs", false);
        }
        return filled;
    }

    QObject* main() const
    {
        QObject* root = fe.rootObject();
        return root ? root->property("mainWindow").value<QObject*>() : nullptr;
    }
    QQuickWindow* window() const { return qobject_cast<QQuickWindow*>(main()); }
    //! The object named `name` in the main window.
    QObject* item(const char* name) const { return Child(main(), name); }
    //! The object named `name` that is on show in the main window, or null. Each
    //! tab of the dialog holds both buttons beside the signature, and shows one of
    //! them.
    QObject* onShow(const char* name) const
    {
        if (!main()) return nullptr;
        for (QObject* object : main()->findChildren<QObject*>(QString::fromLatin1(name))) {
            if (Visible(object)) return object;
        }
        return nullptr;
    }
    //! The object named `name` anywhere under the root.
    QObject* entry(const char* name) const { return Child(fe.rootObject(), name); }
    QObject* dialog() const { return item("signVerifyDialog"); }
    int tab() const { return item("signVerifyTabs")->property("currentIndex").toInt(); }

    //! True once the main window is on show, has its smallest size and takes the
    //! keyboard.
    bool ready()
    {
        if (!window()) return false;
        if (!qml_test::PumpUntil([this] { return window()->isExposed(); }, qml_test::WAIT_BOUND)) return false;
        // The window sets only a minimum width. The offscreen platform does not
        // apply it and makes the window one pixel wide.
        const QSize size = window()->minimumSize();
        window()->resize(size);
        if (!qml_test::PumpUntil(
                [this, size] { return window()->size() == size && window()->contentItem()->size() == QSizeF(size); },
                qml_test::WAIT_BOUND)) {
            return false;
        }
        window()->requestActivate();
        return qml_test::PumpUntil([this] { return window()->isActive(); }, qml_test::WAIT_BOUND);
    }
    bool open(const char* function, const QString& address)
    {
        return dialog() && QMetaObject::invokeMethod(dialog(), function, Q_ARG(QVariant, QVariant(address))) &&
               Opened(dialog());
    }
    void key(Qt::Key key, Qt::KeyboardModifiers modifiers = Qt::NoModifier)
    {
        QTest::keyClick(window(), key, modifiers);
    }
    void type(const QString& text)
    {
        for (const QChar ch : text) QTest::keyClick(window(), ch.toLatin1());
    }
    bool ended(int count)
    {
        return qml_test::PumpUntil([&] { return finished.count() >= count; }, qml_test::WAIT_BOUND) && finished.count() == count;
    }
    //! Presses Sign and waits for the wallet's signature to be on show.
    bool signedNow()
    {
        return Click(item("signStart")) && ended(finished.count() + 1) &&
               Text(item("signSignature")) == Marker() && Text(item("signStatus")) == QLatin1String("Message signed.");
    }
    //! Switches the tab menu to `path` as a click on its entry does; the page.
    QObject* page(const QString& path)
    {
        QObject* menu = item("tabMenu");
        QObject* loader = item("viewLoader");
        if (!menu || !loader || !QMetaObject::invokeMethod(menu, "select", Q_ARG(QVariant, QVariant(path)))) return nullptr;
        QObject* view = nullptr;
        qml_test::PumpUntil(
            [&] {
                if (!loader->property("source").toUrl().toString().endsWith(path)) return false;
                view = loader->property("item").value<QObject*>();
                return view != nullptr;
            },
            qml_test::WAIT_BOUND);
        return view;
    }

    NoQuitOnLastWindow no_quit;
    GuiIpcWorker worker{GuiIpcWorker::Role::Modal};
    qml_test::ModelHarness harness;
    SigningFakeWallet& wallet{static_cast<SigningFakeWallet&>(harness.wallet())};
    qml_test::ScopeExit reap{[] { qml_test::ReapPool(); }};
    qt_test::FakeLatch latch;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe{ROOT_URL, qml_test::CountingCallbacks(disconnects)};
    MessageSigner& signer{fe.provider().messageSigner()};
    QSignalSpy finished{&signer, &MessageSigner::finished};
    QObject* bridge{nullptr};
    qml_test::ScopeExit detach{[this] {
        latch.open = true;
        fe.detachModels();
    }};
};

//! Chooses an entry to sign and one to verify while `top` is above the main
//! window and the dialog is closed. Empty if each brings the hidden main window
//! back below `top`, which stays the active one, and opens nothing; else what
//! was wrong.
QString NotBroughtForward(const RootFixture& f, QWindow* top)
{
    for (const char* name : {"traySignMessage", "fileVerifyMessage"}) {
        if (!qml_test::ComesBackBelow(f.window(), top, [&] { Trigger(f.entry(name)); }, qml_test::WAIT_BOUND)) {
            return QStringLiteral("%1: the main window did not come back below it").arg(QString::fromLatin1(name));
        }
        if (Visible(f.dialog())) return QStringLiteral("%1: the dialog opened").arg(QString::fromLatin1(name));
    }
    return QString();
}

} // namespace

void QmlSignVerifyTests::initTestCase()
{
    SelectParams(CBaseChainParams::REGTEST);
}

void QmlSignVerifyTests::dialogBinds()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::dialogBinds");
    RootFixture f;
    QVERIFY(f.ready());
    Clipboard& clipboard = f.fe.provider().clipboard();
    QVERIFY(Trigger(f.entry("traySignMessage")));
    QVERIFY(Opened(f.dialog()));
    QCOMPARE(f.tab(), 0);

    // Sign: typed and pressed.
    QObject* address = f.item("signAddress");
    QObject* message = f.item("signMessage");
    QObject* signature = f.item("signSignature");
    QObject* copy = f.onShow("signCopy");
    QVERIFY(copy);
    QVERIFY2(GetsFocus(address), "the empty address does not have the focus");
    f.type(Address(1));
    QCOMPARE(Text(address), Address(1));
    QVERIFY(MouseClick(message));
    QVERIFY(GetsFocus(message));
    f.type(QStringLiteral("hi there"));
    QCOMPARE(Text(message), QStringLiteral("hi there"));
    QVERIFY(!Flag(copy, "enabled"));
    QVERIFY(MouseClick(f.item("signStart")));
    QVERIFY(f.ended(1));
    QCOMPARE(f.wallet.messageLog().back().address, Address(1).toStdString());
    QCOMPARE(f.wallet.messageLog().back().message, std::string("hi there"));
    QCOMPARE(Text(signature), Marker());
    QCOMPARE(Text(f.item("signStatus")), QStringLiteral("Message signed."));
    QCOMPARE(signature->property("font").value<QFont>().family(),
             QFontDatabase::systemFont(QFontDatabase::FixedFont).family());
    QVERIFY(Flag(signature, "readOnly"));
    clipboard.setText(QStringLiteral("before"));
    QVERIFY(MouseClick(copy));
    QCOMPARE(clipboard.text(), Marker());
    QVERIFY(MouseClick(signature));
    QCOMPARE(signature->property("selectedText").toString(), Marker());
    // Also with the focus there already, and when the keyboard brings it.
    QVERIFY(QMetaObject::invokeMethod(signature, "deselect"));
    QCOMPARE(signature->property("selectedText").toString(), QString());
    QVERIFY(MouseClick(signature));
    QVERIFY(qml_test::PumpUntil([&] { return signature->property("selectedText").toString() == Marker(); },
                                qml_test::WAIT_BOUND));
    QVERIFY(MouseClick(message));
    QVERIFY(GetsFocus(message));
    QVERIFY(QMetaObject::invokeMethod(signature, "deselect"));
    qobject_cast<QQuickItem*>(signature)->forceActiveFocus(Qt::TabFocusReason);
    QCOMPARE(signature->property("selectedText").toString(), Marker());

    clipboard.setText(Address(2));
    QVERIFY(MouseClick(f.item("signPasteAddress")));
    QCOMPARE(Text(address), Address(2));
    QVERIFY2(GetsFocus(message), "the message does not have the focus after a paste");

    // Verify.
    QVERIFY(MouseClick(f.item("verifyTab")));
    QCOMPARE(f.tab(), 1);
    QObject* verify_address = f.item("verifyAddress");
    QObject* verify_message = f.item("verifyMessage");
    QObject* verify_signature = f.item("verifySignature");
    QVERIFY(GetsFocus(verify_address));
    clipboard.setText(Address(5));
    QVERIFY(MouseClick(f.item("verifyPasteAddress")));
    QCOMPARE(Text(verify_address), Address(5));
    QVERIFY(GetsFocus(verify_message));
    f.type(QStringLiteral("yours"));
    clipboard.setText(SignatureText());
    QVERIFY(MouseClick(f.onShow("verifyPasteSignature")));
    QCOMPARE(Text(verify_signature), SignatureText());
    // A paste replaces what was there.
    clipboard.setText(QStringLiteral("another"));
    QVERIFY(MouseClick(f.onShow("verifyPasteSignature")));
    QCOMPARE(Text(verify_signature), QStringLiteral("another"));
    clipboard.setText(SignatureText());
    QVERIFY(MouseClick(f.onShow("verifyPasteSignature")));
    QCOMPARE(Text(verify_signature), SignatureText());
    // A typed signature can be edited: a click selects nothing.
    QVERIFY(MouseClick(verify_signature));
    QVERIFY(GetsFocus(verify_signature));
    QCOMPARE(verify_signature->property("selectedText").toString(), QString());
    QVERIFY(MouseClick(f.item("verifyStart")));
    QVERIFY(f.ended(2));
    const SigningFakeWallet::MessageCall call = f.wallet.messageLog().back();
    QVERIFY(call.verify);
    QCOMPARE(call.address, Address(5).toStdString());
    QCOMPARE(call.message, std::string("yours"));
    QVERIFY(call.signature == std::vector<unsigned char>(CPubKey::COMPACT_SIGNATURE_SIZE, 'x'));
    QCOMPARE(Text(f.item("verifyStatus")), QStringLiteral("Message verified."));

    // The shortcuts act on the tab on show.
    clipboard.setText(Address(6));
    f.key(Qt::Key_P, Qt::AltModifier);
    QCOMPARE(Text(verify_address), Address(6));
    QCOMPARE(Text(address), Address(2));
    f.key(Qt::Key_A, Qt::AltModifier);
    QVERIFY(Opened(f.item("verifyPicker")));
    QVERIFY(!Visible(f.item("signPicker")));
    f.key(Qt::Key_Escape);
    QVERIFY(Closed(f.item("verifyPicker")));
    QVERIFY(Visible(f.dialog()));

    // Clear All, for its own tab.
    QVERIFY(MouseClick(f.item("verifyClear")));
    QCOMPARE(Text(verify_address), QString());
    QCOMPARE(Text(verify_message), QString());
    QCOMPARE(Text(verify_signature), QString());
    QCOMPARE(Text(f.item("verifyStatus")), QString());
    QVERIFY2(GetsFocus(verify_address), "the address does not have the focus after Clear All");
    QCOMPARE(Text(address), Address(2));
    QCOMPARE(Text(message), QStringLiteral("hi there"));

    QVERIFY(MouseClick(f.item("signTab")));
    QCOMPARE(f.tab(), 0);
    f.key(Qt::Key_P, Qt::AltModifier);
    QCOMPARE(Text(address), Address(6));
    QCOMPARE(Text(verify_address), QString());
    f.key(Qt::Key_A, Qt::AltModifier);
    QVERIFY(Opened(f.item("signPicker")));
    QVERIFY(!Visible(f.item("verifyPicker")));
    f.key(Qt::Key_Escape);
    QVERIFY(Closed(f.item("signPicker")));
    QVERIFY(f.signedNow());
    QVERIFY(MouseClick(f.item("signClear")));
    QCOMPARE(Text(address), QString());
    QCOMPARE(Text(message), QString());
    QCOMPARE(Text(signature), QString());
    QCOMPARE(Text(f.item("signStatus")), QString());
    QVERIFY(GetsFocus(address));

    QVERIFY(MouseClick(f.item("signVerifyClose")));
    QVERIFY(Closed(f.dialog()));
    // Closed, the shortcuts do nothing; open again, the same keys work.
    f.key(Qt::Key_P, Qt::AltModifier);
    qml_test::PumpFor(50ms);
    QCOMPARE(Text(address), QString());
    f.key(Qt::Key_A, Qt::AltModifier);
    qml_test::PumpFor(50ms);
    QVERIFY(!Visible(f.item("signPicker")));
    QVERIFY(f.open("openSign", QString()));
    QVERIFY(GetsFocus(address));
    f.key(Qt::Key_P, Qt::AltModifier);
    QCOMPARE(Text(address), Address(6));
    f.key(Qt::Key_A, Qt::AltModifier);
    QVERIFY(Opened(f.item("signPicker")));
    f.key(Qt::Key_Escape);
    QVERIFY(Closed(f.item("signPicker")));
}

void QmlSignVerifyTests::promptKeepsTheKeyboard()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::promptKeepsTheKeyboard");
    RootFixture f;
    QVERIFY(f.ready());
    f.wallet.setLockState(true, true, false);
    QObject* unlock = f.item("unlockDialog");
    QObject* passphrase = f.item("unlockPassphrase");
    QObject* message = f.item("signMessage");
    QVERIFY(unlock);
    QVERIFY(passphrase);

    // The dialog's own prompt.
    QVERIFY(f.open("openSign", Address(1)));
    QVERIFY(GetsFocus(message));
    f.type(QStringLiteral("hi"));
    QVERIFY(Click(f.item("signStart")));
    QVERIFY2(Opened(unlock), "the prompt did not open");
    QVERIFY2(GetsFocus(passphrase), "the passphrase field does not have the focus");
    f.type(QStringLiteral("abc"));
    QCOMPARE(Text(passphrase), QStringLiteral("abc"));
    QCOMPARE(Text(message), QStringLiteral("hi"));
    f.key(Qt::Key_Escape);
    QVERIFY(Closed(unlock));
    QVERIFY(f.ended(1));
    QVERIFY2(Visible(f.dialog()), "Escape closed the dialog with the prompt");
    QCOMPARE(Text(f.item("signStatus")), QStringLiteral("Wallet unlock was cancelled."));
    QVERIFY2(GetsFocus(message), "the dialog did not get the focus back");
    f.key(Qt::Key_Escape);
    QVERIFY(Closed(f.dialog()));

    // Another operation's prompt is open first: the tray opens nothing over it.
    WalletOpGate& gate = f.fe.provider().walletOps();
    const quint64 id = gate.begin(CapabilityKind::Send, [](quint64) {}, [](quint64, WalletOpGate::Result) {});
    QVERIFY(id != 0);
    QVERIFY(Opened(unlock));
    QVERIFY(GetsFocus(passphrase));
    for (const char* name : {"traySignMessage", "trayVerifyMessage"}) {
        QVERIFY(Trigger(f.entry(name)));
        qml_test::PumpFor(50ms);
        QVERIFY2(!Visible(f.dialog()), name);
    }
    f.type(QStringLiteral("xyz"));
    QCOMPARE(Text(passphrase), QStringLiteral("xyz"));
    QCOMPARE(Text(message), QStringLiteral("hi"));
    f.key(Qt::Key_Escape);
    QVERIFY(Closed(unlock));

    for (const char* name : {"sendConfirmPrompt", "feePrompt", "resultPrompt", "outOfSyncPrompt"}) {
        QObject* prompt = f.item(name);
        QVERIFY2(prompt, name);
        QVERIFY(QMetaObject::invokeMethod(prompt, "open"));
        QVERIFY2(Opened(prompt), name);
        QVERIFY(Trigger(f.entry("traySignMessage")));
        qml_test::PumpFor(50ms);
        QVERIFY2(!Visible(f.dialog()), name);
        QVERIFY(QMetaObject::invokeMethod(prompt, "close"));
        QVERIFY2(Closed(prompt), name);
    }
    // Nothing was remembered for later, and the entry works again.
    qml_test::PumpFor(50ms);
    QVERIFY(!Visible(f.dialog()));
    QVERIFY(Trigger(f.entry("traySignMessage")));
    QVERIFY(Opened(f.dialog()));
}

void QmlSignVerifyTests::resultBelongsToTheText()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::resultBelongsToTheText");
    RootFixture f;
    QVERIFY(f.ready());
    QObject* address = f.item("signAddress");
    QObject* message = f.item("signMessage");
    QObject* signature = f.item("signSignature");
    QObject* status = f.item("signStatus");
    QVERIFY(f.open("openSign", Address(1)));
    f.key(Qt::Key_Escape);
    QVERIFY2(Closed(f.dialog()), "Escape did not close the idle dialog");

    // While the call runs the text cannot change, and the dialog stays.
    QVERIFY(f.open("openSign", Address(1)));
    message->setProperty("text", QStringLiteral("hi"));
    f.wallet.m_message_latch = &f.latch;
    QVERIFY(MouseClick(f.item("signStart")));
    QVERIFY(qml_test::PumpUntil([&] { return f.wallet.messageCalls() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY2(GetsFocus(message), "no field of the dialog has the focus");
    f.type(QStringLiteral("z"));
    QCOMPARE(Text(message), QStringLiteral("hi"));
    QVERIFY(Flag(address, "readOnly"));
    QVERIFY(!Flag(f.item("signStart"), "enabled"));
    QVERIFY(!Flag(f.item("signClear"), "enabled"));
    QVERIFY(!Flag(f.item("signPasteAddress"), "enabled"));
    f.key(Qt::Key_Escape);
    qml_test::PumpFor(50ms);
    QVERIFY2(Visible(f.dialog()), "Escape closed the dialog during a call");
    f.latch.open = true;
    QVERIFY(f.ended(1));
    QCOMPARE(Text(signature), Marker());
    // The same key, with the same focus, writes again.
    QVERIFY(Flag(message, "activeFocus"));
    f.type(QStringLiteral("z"));
    QCOMPARE(Text(message), QStringLiteral("hiz"));
    message->setProperty("text", QStringLiteral("hi"));

    // An input method that is told to commit while it composes nothing sends an
    // empty event, as Wayland's does when the field loses the focus. The field
    // signals a change then, and its text is the same.
    const auto emptyCommit = [](QObject* field) {
        const QMetaObject* meta = field->metaObject();
        QSignalSpy changed(field, meta->method(meta->indexOfSignal("textChanged()")));
        const QString before = Text(field);
        QInputMethodEvent event;
        QCoreApplication::sendEvent(field, &event);
        return changed.count() > 0 && Text(field) == before;
    };
    QVERIFY(f.signedNow());
    QVERIFY2(emptyCommit(message), "no change was signalled for the message to sign");
    emptyCommit(address);
    QCOMPARE(Text(signature), Marker());
    QCOMPARE(Text(status), QStringLiteral("Message signed."));

    // Text that is still being composed is not in the message yet; once it is
    // committed it is a change like any other.
    QInputMethodEvent composing(QStringLiteral("ka"), {});
    QCoreApplication::sendEvent(message, &composing);
    QCOMPARE(message->property("preeditText").toString(), QStringLiteral("ka"));
    QCOMPARE(Text(message), QStringLiteral("hi"));
    QCOMPARE(Text(signature), Marker());
    QInputMethodEvent committed;
    committed.setCommitString(QStringLiteral("ka"));
    QCoreApplication::sendEvent(message, &committed);
    QVERIFY(Text(message) != QLatin1String("hi"));
    QVERIFY(Text(signature).isEmpty());
    QVERIFY(Text(status).isEmpty());
    message->setProperty("text", QStringLiteral("hi"));

    // Each change clears the answer and the signature.
    const std::vector<std::pair<const char*, std::function<bool()>>> changes{
        {"typing", [&] {
             message->setProperty("cursorPosition", 0);
             f.type(QStringLiteral("a"));
             return Text(message) == QLatin1String("ahi");
         }},
        {"Paste", [&] {
             f.fe.provider().clipboard().setText(Address(2));
             return Click(f.item("signPasteAddress")) && Text(address) == Address(2);
         }},
        {"the picker", [&] {
             QObject* picker = f.item("signPicker");
             if (!Click(f.item("signPickAddress")) || !Opened(picker)) return false;
             const int row = f.fe.provider().addressBook().pickerReceiving()->rowOf(Address(3));
             return row >= 0 && MouseClick(Delegate(Child(picker, "pickerList"), row)) &&
                    Click(Child(picker, "pickerOk")) && Closed(picker) && Text(address) == Address(3);
         }},
        {"an entry point", [&] { return f.open("openSign", Address(1)) && Text(address) == Address(1); }},
    };
    for (const auto& change : changes) {
        QVERIFY2(f.signedNow(), change.first);
        QVERIFY(GetsFocus(message));
        QVERIFY2(change.second(), change.first);
        QVERIFY2(Text(signature).isEmpty(), change.first);
        QVERIFY2(Text(status).isEmpty(), change.first);
    }

    // On the Verify tab the signature is one of the texts the answer is about.
    QObject* verify_signature = f.item("verifySignature");
    QObject* verify_status = f.item("verifyStatus");
    QVERIFY(f.open("openVerify", Address(5)));
    f.item("verifyMessage")->setProperty("text", QStringLiteral("hi"));
    verify_signature->setProperty("text", SignatureText());
    QVERIFY(Click(f.item("verifyStart")));
    QVERIFY(f.ended(f.finished.count() + 1));
    QVERIFY2(emptyCommit(f.item("verifyMessage")), "no change was signalled for the message to verify");
    emptyCommit(f.item("verifyAddress"));
    emptyCommit(verify_signature);
    QCOMPARE(Text(verify_status), QStringLiteral("Message verified."));
    for (const char* name : {"verifyAddress", "verifyMessage", "verifySignature"}) {
        QObject* field = f.item(name);
        const QString before = Text(field);
        QVERIFY(Click(f.item("verifyStart")));
        QVERIFY2(f.ended(f.finished.count() + 1), name);
        QCOMPARE(Text(verify_status), QStringLiteral("Message verified."));
        field->setProperty("text", before + QLatin1Char('x'));
        QVERIFY2(Text(verify_status).isEmpty(), name);
        field->setProperty("text", before);
    }
    f.latch.open = false;
    const std::size_t calls = f.wallet.messageCalls();
    QVERIFY(Click(f.item("verifyStart")));
    QVERIFY(qml_test::PumpUntil([&] { return f.wallet.messageCalls() == calls + 1; }, qml_test::WAIT_BOUND));
    QVERIFY(MouseClick(verify_signature));
    QVERIFY(GetsFocus(verify_signature));
    f.type(QStringLiteral("z"));
    QCOMPARE(Text(verify_signature), SignatureText());
    f.latch.open = true;
    QVERIFY(f.ended(f.finished.count() + 1));
    QCOMPARE(Text(verify_status), QStringLiteral("Message verified."));
    QVERIFY(Flag(verify_signature, "activeFocus"));
    f.type(QStringLiteral("z"));
    QCOMPARE(Text(verify_signature).size(), SignatureText().size() + 1);
}

void QmlSignVerifyTests::blamedFieldIsMarked()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::blamedFieldIsMarked");
    RootFixture f;
    QVERIFY(f.ready());
    QObject* address = f.item("verifyAddress");
    QObject* signature = f.item("verifySignature");
    QObject* status = f.item("verifyStatus");
    QVERIFY(f.open("openVerify", QString()));
    const auto verify = [&](const QString& address_text, const QString& signature_text, MessageSigner::Outcome outcome) {
        address->setProperty("text", address_text);
        signature->setProperty("text", signature_text);
        return Click(f.item("verifyStart")) && f.ended(f.finished.count() + 1) &&
               f.finished.last().at(1).toInt() == static_cast<int>(outcome);
    };

    QVERIFY(verify(Address(5), SignatureText(), MessageSigner::Verified));
    const QColor good = Colour(status);
    const QColor plain = Colour(f.item("verifyMessage"));
    QVERIFY(good.isValid());
    QVERIFY(plain.isValid());
    QCOMPARE(Colour(address), plain);
    QCOMPARE(Colour(signature), plain);

    QVERIFY(verify(QStringLiteral("x"), SignatureText(), MessageSigner::BadAddress));
    const QColor bad = Colour(status);
    QVERIFY2(bad != good, "a failure is shown in the colour of a success");
    QVERIFY(bad != plain);
    QCOMPARE(Colour(address), bad);
    QCOMPARE(Colour(signature), plain);
    // The mark goes with the answer, before the next one.
    address->setProperty("text", Address(5));
    QCOMPARE(Colour(address), plain);
    QCOMPARE(Text(status), QString());

    QVERIFY(verify(Address(5), QStringLiteral("!"), MessageSigner::BadSignature));
    QCOMPARE(Colour(status), bad);
    QCOMPARE(Colour(address), plain);
    QCOMPARE(Colour(signature), bad);
    signature->setProperty("text", SignatureText());
    QCOMPARE(Colour(signature), plain);
    QCOMPARE(Text(status), QString());

    // Another key's signature: neither field is wrong by itself.
    f.wallet.m_verify_status = interfaces::MessageVerifyStatus::AddressMismatch;
    QVERIFY(verify(Address(5), SignatureText(), MessageSigner::NotVerified));
    QCOMPARE(Colour(status), bad);
    QCOMPARE(Colour(address), plain);
    QCOMPARE(Colour(signature), plain);

    f.wallet.m_verify_status = interfaces::MessageVerifyStatus::OK;
    QVERIFY(verify(Address(5), SignatureText(), MessageSigner::Verified));
    QCOMPARE(Colour(status), good);

    // Clear All also takes away an answer about empty fields: no text changes.
    QVERIFY(Click(f.item("verifyClear")));
    QVERIFY(verify(QString(), QString(), MessageSigner::BadAddress));
    QVERIFY(!Text(status).isEmpty());
    QCOMPARE(Colour(address), bad);
    QVERIFY(Click(f.item("verifyClear")));
    QCOMPARE(Text(status), QString());
    QCOMPARE(Colour(address), plain);
}

void QmlSignVerifyTests::eachAnswerBlamesItsField()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::eachAnswerBlamesItsField");
    struct Tab {
        const char* open;
        const char* address;
        const char* message;
        const char* signature;
        const char* status;
        const char* start;
    };
    const Tab sign{"openSign", "signAddress", "signMessage", "signSignature", "signStatus", "signStart"};
    const Tab verify{"openVerify", "verifyAddress", "verifyMessage", "verifySignature", "verifyStatus", "verifyStart"};
    // Every answer the adapter gives on a tab, and what it says of the fields.
    struct Row {
        const char* name;
        const Tab& tab;
        MessageSigner::Outcome outcome;
        bool good;
        bool bad_address;
        bool bad_signature;
    };
    const std::vector<Row> rows{
        {"sign, signed", sign, MessageSigner::Signed, true, false, false},
        {"sign, bad address", sign, MessageSigner::BadAddress, false, true, false},
        {"sign, too long", sign, MessageSigner::TooLong, false, false, false},
        {"sign, cancelled", sign, MessageSigner::Cancelled, false, false, false},
        {"sign, busy", sign, MessageSigner::Busy, false, false, false},
        {"sign, failed", sign, MessageSigner::Failed, false, false, false},
        {"verify, verified", verify, MessageSigner::Verified, true, false, false},
        {"verify, another key", verify, MessageSigner::NotVerified, false, false, false},
        {"verify, bad address", verify, MessageSigner::BadAddress, false, true, false},
        {"verify, bad signature", verify, MessageSigner::BadSignature, false, false, true},
        {"verify, too long", verify, MessageSigner::TooLong, false, false, false},
    };
    RootFixture f;
    QVERIFY(f.ready());
    QVERIFY(f.dialog());
    QString error;
    const QColor good = EvaluateIn(f.dialog(), QStringLiteral("MMPTheme.cDullLime"), error).value<QColor>();
    QVERIFY2(error.isEmpty(), qPrintable(error));
    const QColor bad = EvaluateIn(f.dialog(), QStringLiteral("MMPTheme.cCarminePink"), error).value<QColor>();
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(good.isValid());
    QVERIFY(bad.isValid());
    QVERIFY(good != bad);

    f.wallet.m_message_latch = &f.latch;
    const QString answer = QStringLiteral("the answer");
    quint64 id = 0;
    for (const Row& row : rows) {
        QObject* address = f.item(row.tab.address);
        QObject* message = f.item(row.tab.message);
        QObject* signature = f.item(row.tab.signature);
        QObject* status = f.item(row.tab.status);
        QVERIFY2(f.open(row.tab.open, Address(1)), row.name);
        message->setProperty("text", QStringLiteral("hi"));
        const bool typed = row.tab.start == verify.start;
        if (typed) signature->setProperty("text", SignatureText());
        f.latch.open = false;
        QVERIFY2(Click(f.item(row.tab.start)), row.name);
        ++id;
        QVERIFY2(qml_test::PumpUntil([&] { return f.wallet.messageCalls() == id; }, qml_test::WAIT_BOUND), row.name);

        // The row's answer, given in place of the call that is held.
        const bool made = row.outcome == MessageSigner::Signed;
        emit f.signer.finished(id, row.outcome, answer, made ? Marker() : QString());
        const QColor plain = Colour(message);
        QVERIFY(plain != bad);
        QVERIFY2(Text(status) == answer, row.name);
        QVERIFY2(Colour(status) == (row.good ? good : bad), row.name);
        QVERIFY2(Colour(address) == (row.bad_address ? bad : plain), row.name);
        QVERIFY2(Colour(signature) == (row.bad_signature ? bad : plain), row.name);
        QCOMPARE(Text(signature), typed ? SignatureText() : made ? Marker() : QString());

        // The request had its answer: the held call's own changes nothing.
        f.latch.open = true;
        QVERIFY2(f.ended(static_cast<int>(2 * id)), row.name);
        QCOMPARE(f.finished.last().at(0).toULongLong(), id);
        QVERIFY(f.finished.last().at(2).toString() != answer);
        QVERIFY2(Text(status) == answer, row.name);
        QCOMPARE(Text(signature), typed ? SignatureText() : made ? Marker() : QString());
        QVERIFY2(Colour(status) == (row.good ? good : bad), row.name);
        QVERIFY2(Colour(address) == (row.bad_address ? bad : plain), row.name);
        QVERIFY2(Colour(signature) == (row.bad_signature ? bad : plain), row.name);
    }
}

void QmlSignVerifyTests::untrustedTextIsPlain()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::untrustedTextIsPlain");
    RootFixture f;
    QVERIFY(f.ready());
    const QString markup = QStringLiteral("<b>x</b><img src=\"http://127.0.0.1/x.png\">");
    for (const char* tab : {"sign", "verify"}) {
        const std::string message_name = std::string(tab) + "Message";
        QObject* message = f.item(message_name.c_str());
        QVERIFY(message);
        message->setProperty("text", markup);
        QCOMPARE(Text(message), markup);
        // What the document holds, not what it was made from.
        QCOMPARE(message->property("length").toInt(), static_cast<int>(markup.size()));
    }
    QObject* signature = f.item("verifySignature");
    signature->setProperty("text", markup);
    QCOMPARE(Text(signature), markup);
    QCOMPARE(signature->property("displayText").toString(), markup);

    QVERIFY(f.open("openSign", Address(1)));
    QVERIFY(f.signedNow());
    QCOMPARE(f.wallet.messageLog().back().message, markup.toStdString());

    // What is verified is the text as it is too, with the white space around it.
    const QString spaced = QStringLiteral(" \t") + markup + QStringLiteral("\n\n ");
    f.item("verifyMessage")->setProperty("text", spaced);
    signature->setProperty("text", SignatureText());
    QVERIFY(f.open("openVerify", Address(5)));
    QVERIFY(Click(f.item("verifyStart")));
    QVERIFY(f.ended(2));
    QVERIFY(f.wallet.messageLog().back().verify);
    QCOMPARE(f.wallet.messageLog().back().message, spaced.toStdString());
}

void QmlSignVerifyTests::pagesOpenTheRightTab()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::pagesOpenTheRightTab");
    struct Row {
        QString path;
        const char* list;
        const char* button;
        const char* entry;
        const char* other_entry;
        const char* field;
        int tab;
        bool receiving;
    };
    const std::vector<Row> rows{
        {QStringLiteral("ReceiveView.qml"), "receiveList", "signMessageButton", "menuSign", "menuVerify",
         "signAddress", 0, true},
        {QStringLiteral("FavoritesView.qml"), "favouritesList", "verifyMessageButton", "menuVerify", "menuSign",
         "verifyAddress", 1, false},
    };
    RootFixture f;
    QVERIFY(f.ready());
    for (const Row& row : rows) {
        QObject* page = f.page(row.path);
        QVERIFY2(page, qPrintable(row.path));
        AddressBookAdapter& book = f.fe.provider().addressBook();
        AddressListModel* model = row.receiving ? book.receiving() : book.sending();
        QObject* list = Child(page, row.list);
        QObject* button = Child(page, row.button);
        QObject* menu = Child(page, "addressMenu");
        QVERIFY(list);
        QVERIFY(button);
        QVERIFY(menu);
        const QStringList addresses = Addresses(*model);
        QCOMPARE(addresses.size(), qsizetype(3));

        QVERIFY(Delegate(list, 1));
        list->setProperty("currentIndex", 1);
        QVERIFY(Flag(button, "enabled"));
        QVERIFY(MouseClick(button));
        QVERIFY2(Opened(f.dialog()), qPrintable(row.path));
        QCOMPARE(f.tab(), row.tab);
        QCOMPARE(Text(f.item(row.field)), addresses.at(1));
        f.key(Qt::Key_Escape);
        QVERIFY(Closed(f.dialog()));

        QVERIFY(MouseClick(Delegate(list, 2), Qt::RightButton));
        QVERIFY(Opened(menu));
        QObject* entry = Child(menu, row.entry);
        QVERIFY(Visible(entry));
        QVERIFY(Flag(entry, "enabled"));
        // The entry of the other page is there, unseen, and leaves no gap.
        QObject* other_entry = Child(menu, row.other_entry);
        QVERIFY(other_entry);
        QVERIFY(!Visible(other_entry));
        QCOMPARE(other_entry->property("height").toReal(), 0.0);
        QVERIFY(MouseClick(entry));
        QVERIFY2(Opened(f.dialog()), "the row menu's entry opened nothing");
        QCOMPARE(f.tab(), row.tab);
        QCOMPARE(Text(f.item(row.field)), addresses.at(2));
        QVERIFY(Closed(menu));
        f.key(Qt::Key_Escape);
        QVERIFY(Closed(f.dialog()));

        // With nothing listed there is no address to open it with, also in a
        // menu that was open before.
        QVERIFY(MouseClick(Delegate(list, 0), Qt::RightButton));
        QVERIFY(Opened(menu));
        model->setProperty("filterText", QStringLiteral("no such entry"));
        QVERIFY(qml_test::PumpUntil([&] { return list->property("count").toInt() == 0; }, qml_test::WAIT_BOUND));
        // The count is the model's: the view lets go of its row at its layout,
        // which comes with the next frame.
        QVERIFY(QMetaObject::invokeMethod(list, "forceLayout"));
        QVERIFY2(!Flag(entry, "enabled"), "the row menu's entry can be used without a row");
        QVERIFY2(!Flag(button, "enabled"), "the page's button can be used without a row");
        QVERIFY(MouseClick(entry));
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
        QVERIFY(Closed(menu));
        QVERIFY(MouseClick(button));
        qml_test::PumpFor(50ms);
        QVERIFY(!Visible(f.dialog()));
    }
    // Nobody can sign for a favourite.
    QObject* favourites = f.page(QStringLiteral("FavoritesView.qml"));
    QVERIFY(favourites);
    QVERIFY(!Child(favourites, "signMessageButton"));
}

void QmlSignVerifyTests::movedRowKeepsItsAddress()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::movedRowKeepsItsAddress");
    struct Row {
        QString path;
        const char* list;
        const char* button;
        const char* entry;
        const char* field;
        bool receiving;
        unsigned char first;
        unsigned char second;
        unsigned char third;
    };
    const std::vector<Row> rows{
        {QStringLiteral("ReceiveView.qml"), "receiveList", "signMessageButton", "menuSign", "signAddress", true, 3, 1, 2},
        {QStringLiteral("FavoritesView.qml"), "favouritesList", "verifyMessageButton", "menuVerify", "verifyAddress",
         false, 7, 5, 6},
    };
    RootFixture f;
    QVERIFY(f.ready());
    for (const Row& row : rows) {
        QObject* page = f.page(row.path);
        QVERIFY2(page, qPrintable(row.path));
        AddressBookAdapter& book = f.fe.provider().addressBook();
        AddressListModel* model = row.receiving ? book.receiving() : book.sending();
        QObject* list = Child(page, row.list);
        QObject* button = Child(page, row.button);
        QObject* menu = Child(page, "addressMenu");
        QVERIFY(list);
        QVERIFY(button);
        QVERIFY(menu);
        QObject* entry = Child(menu, row.entry);
        QVERIFY(entry);

        const QString chosen = Address(row.first);
        f.wallet.setAddressBook(qml_test::BookAddress(row.first), "a");
        f.wallet.setAddressBook(qml_test::BookAddress(row.second), "b");
        f.wallet.setAddressBook(qml_test::BookAddress(row.third), "c");
        const QStringList by_label{chosen, Address(row.second), Address(row.third)};
        QVERIFY(qml_test::PumpUntil([&] { return Addresses(*model) == by_label; }, qml_test::WAIT_BOUND));
        QVERIFY(MouseClick(Delegate(list, 0)));
        QCOMPARE(list->property("currentIndex").toInt(), 0);

        // Sorted the other way round, the chosen entry is the last.
        model->sortBy(0, false);
        QCOMPARE(model->rowOf(chosen), 2);
        QVERIFY(MouseClick(button));
        QVERIFY2(Opened(f.dialog()), qPrintable(row.path));
        QCOMPARE(Text(f.item(row.field)), chosen);
        f.key(Qt::Key_Escape);
        QVERIFY(Closed(f.dialog()));

        // A new label makes it the first again while its menu is open.
        QVERIFY(MouseClick(Delegate(list, 2), Qt::RightButton));
        QVERIFY(Opened(menu));
        f.wallet.setAddressBook(qml_test::BookAddress(row.first), "d");
        QVERIFY(qml_test::PumpUntil([&] { return model->rowOf(chosen) == 0; }, qml_test::WAIT_BOUND));
        QVERIFY(MouseClick(entry));
        QVERIFY2(Opened(f.dialog()), "the row menu's entry opened nothing");
        QCOMPARE(Text(f.item(row.field)), chosen);
        QVERIFY(Closed(menu));
        f.key(Qt::Key_Escape);
        QVERIFY(Closed(f.dialog()));
    }
}

void QmlSignVerifyTests::openWithoutAddressKeepsTheFields()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::openWithoutAddressKeepsTheFields");
    RootFixture f;
    QVERIFY(f.ready());
    QObject* address = f.item("signAddress");
    QObject* message = f.item("signMessage");
    QVERIFY(f.open("openSign", Address(1)));
    message->setProperty("text", QStringLiteral("hi"));
    QVERIFY(f.signedNow());
    f.key(Qt::Key_Escape);
    QVERIFY(Closed(f.dialog()));
    QVERIFY(Trigger(f.entry("traySignMessage")));
    QVERIFY(Opened(f.dialog()));
    QCOMPARE(Text(address), Address(1));
    QCOMPARE(Text(message), QStringLiteral("hi"));
    QCOMPARE(Text(f.item("signSignature")), Marker());

    // While a call runs nothing on show changes, whatever asks.
    f.wallet.m_message_latch = &f.latch;
    QVERIFY(Click(f.item("signStart")));
    QVERIFY(qml_test::PumpUntil([&] { return f.wallet.messageCalls() == 2; }, qml_test::WAIT_BOUND));
    QVERIFY(Trigger(f.entry("trayVerifyMessage")));
    QVERIFY(f.open("openSign", Address(2)));
    QVERIFY(f.open("openVerify", Address(5)));
    QCOMPARE(f.tab(), 0);
    for (const char* name : {"signTab", "verifyTab"}) {
        QVERIFY2(!Flag(f.item(name), "enabled"), name);
    }
    QVERIFY(MouseClick(f.item("verifyTab")));
    QCOMPARE(f.tab(), 0);
    QCOMPARE(Text(address), Address(1));
    QCOMPARE(Text(message), QStringLiteral("hi"));
    QCOMPARE(Text(f.item("verifyAddress")), QString());
    f.latch.open = true;
    QVERIFY(f.ended(2));
    QCOMPARE(Text(f.item("signSignature")), Marker());
    // None of them was kept for later.
    qml_test::PumpFor(50ms);
    QCOMPARE(f.tab(), 0);
    QCOMPARE(Text(address), Address(1));
    QCOMPARE(Text(f.item("verifyAddress")), QString());

    // The call has ended: each of them works again.
    QVERIFY(MouseClick(f.item("verifyTab")));
    QCOMPARE(f.tab(), 1);
    QVERIFY(f.open("openSign", Address(2)));
    QCOMPARE(f.tab(), 0);
    QCOMPARE(Text(address), Address(2));
    QVERIFY(Trigger(f.entry("trayVerifyMessage")));
    QCOMPARE(f.tab(), 1);
    QVERIFY(f.open("openVerify", Address(5)));
    QCOMPARE(Text(f.item("verifyAddress")), Address(5));

    // The fields of the Verify tab stay as they were too.
    f.key(Qt::Key_Escape);
    QVERIFY(Closed(f.dialog()));
    QVERIFY(Trigger(f.entry("trayVerifyMessage")));
    QVERIFY(Opened(f.dialog()));
    QCOMPARE(f.tab(), 1);
    QCOMPARE(Text(f.item("verifyAddress")), Address(5));
}

void QmlSignVerifyTests::pickerKeepsTheKeyboard()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::pickerKeepsTheKeyboard");
    RootFixture f;
    QVERIFY(f.ready());
    struct Row {
        const char* open;
        const char* button;
        const char* picker;
        const char* address;
        const char* other_entry;
        const char* other_address;
        int tab;
    };
    const std::vector<Row> rows{
        {"openSign", "signPickAddress", "signPicker", "signAddress", "trayVerifyMessage", "verifyAddress", 0},
        {"openVerify", "verifyPickAddress", "verifyPicker", "verifyAddress", "traySignMessage", "signAddress", 1},
    };
    for (const Row& row : rows) {
        QVERIFY(f.open(row.open, QString()));
        QVERIFY(MouseClick(f.item(row.button)));
        QObject* picker = f.item(row.picker);
        QVERIFY(Opened(picker));
        QObject* search = Child(picker, "pickerSearch");
        QVERIFY(GetsFocus(search));

        QVERIFY(Trigger(f.entry(row.other_entry)));
        qml_test::PumpFor(50ms);
        QCOMPARE(f.tab(), row.tab);
        QVERIFY2(Visible(picker), row.picker);
        f.type(QStringLiteral("abc"));
        QCOMPARE(Text(search), QStringLiteral("abc"));
        // The shortcuts of the dialog behind it do nothing either.
        f.fe.provider().clipboard().setText(Address(2));
        f.key(Qt::Key_P, Qt::AltModifier);
        qml_test::PumpFor(50ms);
        QCOMPARE(Text(f.item("signAddress")), QString());
        QCOMPARE(Text(f.item("verifyAddress")), QString());

        // With the picker closed the same key and the same entry work.
        QVERIFY(QMetaObject::invokeMethod(picker, "close"));
        QVERIFY(Closed(picker));
        f.key(Qt::Key_P, Qt::AltModifier);
        QCOMPARE(Text(f.item(row.address)), Address(2));
        f.item(row.address)->setProperty("text", QString());
        QVERIFY(Trigger(f.entry(row.other_entry)));
        QCOMPARE(f.tab(), 1 - row.tab);
        QVERIFY2(GetsFocus(f.item(row.other_address)), "the open dialog did not move the focus to its new tab");
    }
}

void QmlSignVerifyTests::trayAndFileEntries()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::trayAndFileEntries");
    const std::vector<std::pair<const char*, int>> entries{
        {"traySignMessage", 0}, {"trayVerifyMessage", 1}, {"fileSignMessage", 0}, {"fileVerifyMessage", 1}};

    RootFixture f(false);
    QVERIFY2(f.fe.rootObject(), "the root did not load");
    for (const auto& row : entries) {
        QObject* entry = f.entry(row.first);
        QVERIFY2(entry, row.first);
        QVERIFY2(!Flag(entry, "enabled"), row.first);
        QVERIFY(Trigger(entry));
        qml_test::PumpFor(20ms);
        QVERIFY2(!f.main(), "an entry made the main window before it was asked for");
    }

    f.fe.showMain(false);
    QVERIFY(f.ready());
    for (const auto& row : entries) {
        QObject* entry = f.entry(row.first);
        QVERIFY2(Flag(entry, "enabled"), row.first);
        f.window()->hide();
        QVERIFY(qml_test::PumpUntil([&] { return !f.window()->isVisible(); }, qml_test::WAIT_BOUND));
        QVERIFY(Trigger(entry));
        QVERIFY2(qml_test::PumpUntil([&] { return f.window()->isVisible(); }, qml_test::WAIT_BOUND), row.first);
        QVERIFY2(Opened(f.dialog()), row.first);
        QCOMPARE(f.tab(), row.second);
        QVERIFY(QMetaObject::invokeMethod(f.dialog(), "close"));
        QVERIFY(Closed(f.dialog()));
    }

    f.window()->hide();
    f.fe.provider().shell().setQuitRequested();
    for (const auto& row : entries) {
        QVERIFY(Trigger(f.entry(row.first)));
        qml_test::PumpFor(20ms);
        QVERIFY2(!f.window()->isVisible(), row.first);
        QVERIFY2(!Visible(f.dialog()), row.first);
    }
}

void QmlSignVerifyTests::windowAboveKeepsTheKeyboard()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::windowAboveKeepsTheKeyboard");
    RootFixture f;
    QVERIFY(f.ready());
    const auto stays_above = [&f](QWindow* top, const char* what) {
        const QString wrong = NotBroughtForward(f, top);
        QVERIFY2(wrong.isEmpty(), qPrintable(QStringLiteral("under %1: %2").arg(QString::fromLatin1(what), wrong)));
    };

    // A core message, one that blocks the main window and one that does not.
    for (const bool modal : {false, true}) {
        f.fe.provider().shell().notifyCoreMessage(QStringLiteral("c"), QStringLiteral("m"), modal);
        const QPointer<QWindow> message(WaitWindow("coreMessageWindow"));
        QVERIFY(message);
        stays_above(message, modal ? "a modal message" : "a message");
        if (QTest::currentTestFailed()) return;
        QVERIFY(Closes(message));
    }

    // The passphrase window, and then the notice that another request left.
    f.wallet.setLockState(true, true, false);
    SecurityAdapter& security = f.fe.provider().security();
    const quint64 id = security.requestStakingUnlock();
    QVERIFY(id != 0);
    const QPointer<QWindow> prompt(WaitWindow("passphraseWindow"));
    QVERIFY(prompt);
    stays_above(prompt, "the passphrase window");
    if (QTest::currentTestFailed()) return;
    QVERIFY(security.requestStakingUnlock() != 0);
    const QPointer<QWindow> notice(WaitWindow("securityNoticeWindow"));
    QVERIFY(notice);
    QVERIFY(security.cancel(id));
    QVERIFY(qml_test::PumpUntil([&prompt] { return !prompt || !prompt->isVisible(); }, qml_test::WAIT_BOUND));
    QVERIFY(notice);
    stays_above(notice, "a notice");
    if (QTest::currentTestFailed()) return;
    QVERIFY(Closes(notice));

    // With nothing above the main window the entry works again.
    qml_test::PumpFor(50ms);
    QVERIFY(!Visible(f.dialog()));
    QVERIFY(Trigger(f.entry("traySignMessage")));
    QVERIFY(Opened(f.dialog()));
}

void QmlSignVerifyTests::backupStaysAboveTheDialog()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::backupStaysAboveTheDialog");
    RootFixture f;
    QVERIFY(f.ready());
    QObject* backup = f.entry("backupMenuItem");
    QVERIFY(backup);

    // With the dialog closed the entries bring the backup's form forward.
    QVERIFY(Trigger(backup));
    QPointer<QWindow> form(WaitWindow("backupWindow"));
    QVERIFY(form);
    const QString wrong = NotBroughtForward(f, form);
    QVERIFY2(wrong.isEmpty(), qPrintable(wrong));
    QVERIFY(Closes(form));

    // With the dialog open the form comes above it, and the entries leave the
    // dialog as it is.
    QObject* address = f.item("signAddress");
    QObject* message = f.item("signMessage");
    QVERIFY(f.ready());
    QVERIFY(f.open("openSign", Address(1)));
    QVERIFY(GetsFocus(message));
    f.type(QStringLiteral("hi"));
    QVERIFY(Trigger(backup));
    form = WaitWindow("backupWindow");
    QVERIFY(form);
    const auto form_active = [&form] { return form && QGuiApplication::focusWindow() == form.data(); };
    QVERIFY2(qml_test::PumpUntil(form_active, qml_test::WAIT_BOUND), "the form does not have the keyboard");
    for (const char* name : {"traySignMessage", "trayVerifyMessage", "fileSignMessage", "fileVerifyMessage"}) {
        QVERIFY(Trigger(f.entry(name)));
        qml_test::PumpFor(50ms);
        QVERIFY2(form_active(), name);
        QVERIFY2(f.tab() == 0, name);
    }
    // Nothing that is typed now reaches the dialog, its shortcuts neither.
    f.fe.provider().clipboard().setText(Address(2));
    QTest::keyClick(form.data(), Qt::Key_Z);
    QTest::keyClick(form.data(), Qt::Key_P, Qt::AltModifier);
    qml_test::PumpFor(50ms);
    QVERIFY(Visible(f.dialog()));
    QCOMPARE(Text(message), QStringLiteral("hi"));
    QCOMPARE(Text(address), Address(1));

    // With the form closed an entry works again.
    QVERIFY(Closes(form));
    QVERIFY(Trigger(f.entry("trayVerifyMessage")));
    QCOMPARE(f.tab(), 1);
    QVERIFY2(GetsFocus(f.item("verifyAddress")), "the dialog did not get the keyboard back");
    QCOMPARE(Text(message), QStringLiteral("hi"));
}

void QmlSignVerifyTests::pageChangeKeepsTheDialog()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::pageChangeKeepsTheDialog");
    RootFixture f;
    QVERIFY(f.ready());
    // In sync, so the send page opens without its question.
    f.harness.node.m_node_count = 8;
    const int64_t now =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    f.harness.pushTip(100, now - 60);
    emit f.harness.client.numConnectionsChanged(8);
    emit f.harness.client.numBlocksChanged(100, 100);
    QVERIFY(qml_test::PumpUntil([&] { return f.fe.provider().clientStatus().inSync(); }, qml_test::WAIT_BOUND));

    QVERIFY(f.page(QStringLiteral("ReceiveView.qml")));
    QObject* button = f.item("signMessageButton");
    QVERIFY(button);
    // Once the list has its current row.
    QVERIFY(qml_test::PumpUntil([button] { return Flag(button, "enabled"); }, qml_test::WAIT_BOUND));
    QVERIFY(MouseClick(button));
    QVERIFY(Opened(f.dialog()));
    f.wallet.m_message_latch = &f.latch;
    QVERIFY(Click(f.item("signStart")));
    QVERIFY(qml_test::PumpUntil([&] { return f.wallet.messageCalls() == 1; }, qml_test::WAIT_BOUND));

    // A payment link, as the core hands it over.
    const QString uri = QStringLiteral("gridcoin:") + Address(5) + QStringLiteral("?amount=1");
    QVERIFY(QMetaObject::invokeMethod(f.bridge, "handleURI", Qt::DirectConnection, Q_ARG(QString, uri)));
    QObject* loader = f.item("viewLoader");
    QVERIFY(qml_test::PumpUntil(
        [&] { return loader->property("source").toUrl().toString().endsWith(QStringLiteral("SendView.qml")); }, qml_test::WAIT_BOUND));
    QVERIFY2(Visible(f.dialog()), "the page change closed the dialog");
    f.latch.open = true;
    QVERIFY(f.ended(1));
    QCOMPARE(Text(f.item("signSignature")), Marker());
    QCOMPARE(Text(f.item("signStatus")), QStringLiteral("Message signed."));
}

void QmlSignVerifyTests::pickerLists()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::pickerLists");
    RootFixture f;
    QVERIFY(f.ready());
    AddressBookAdapter& book = f.fe.provider().addressBook();
    struct Row {
        const char* open;
        const char* button;
        const char* picker;
        const char* field;
        const char* message;
        const char* other_field;
        AddressListModel* list;
        QStringList addresses;
    };
    const std::vector<Row> rows{
        {"openSign", "signPickAddress", "signPicker", "signAddress", "signMessage", "verifyAddress",
         book.pickerReceiving(),
         {Address(1), Address(2), Address(3)}},
        {"openVerify", "verifyPickAddress", "verifyPicker", "verifyAddress", "verifyMessage", "signAddress",
         book.picker(),
         {Address(5), Address(6), Address(7)}},
    };
    for (const Row& row : rows) {
        QVERIFY(f.open(row.open, QString()));
        const QString other = Text(f.item(row.other_field));
        QVERIFY(MouseClick(f.item(row.button)));
        QObject* picker = f.item(row.picker);
        QVERIFY(Opened(picker));
        QObject* list = Child(picker, "pickerList");
        QVERIFY(list);
        QStringList shown;
        for (int i = 0; i < list->property("count").toInt(); ++i) {
            QQuickItem* entry = Delegate(list, i);
            QVERIFY(entry);
            shown << entry->property("entryAddress").toString();
        }
        shown.sort();
        QStringList expected = row.addresses;
        expected.sort();
        QCOMPARE(shown, expected);

        const int index = row.list->rowOf(row.addresses.at(1));
        QVERIFY(index >= 0);
        QVERIFY(MouseClick(Delegate(list, index)));
        QVERIFY(Click(Child(picker, "pickerOk")));
        QVERIFY(Closed(picker));
        QCOMPARE(Text(f.item(row.field)), row.addresses.at(1));
        QVERIFY2(GetsFocus(f.item(row.message)), "the message does not have the focus after an address was picked");
        QCOMPARE(Text(f.item(row.other_field)), other);
    }
}

void QmlSignVerifyTests::labelsAreTheWidgetsOnes()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::labelsAreTheWidgetsOnes");
    struct Expected {
        const char* name;
        const char* property;
        QString text;
    };
    // Loads the root with `translator` installed and compares what it shows.
    const auto check = [](QTranslator& translator, const std::vector<Expected>& window,
                          const std::vector<Expected>& menu, const std::function<void(RootFixture&, QStringList&)>& more) {
        QCoreApplication::installTranslator(&translator);
        qml_test::ScopeExit remove_translator([&translator] { QCoreApplication::removeTranslator(&translator); });
        RootFixture f;
        QVERIFY(f.ready());
        QStringList wrong;
        const auto compare = [&wrong](QObject* parent, const Expected& expected) {
            QObject* object = Child(parent, expected.name);
            const QString actual = object ? object->property(expected.property).toString() : QStringLiteral("(no such item)");
            if (actual == expected.text) return;
            wrong << QStringLiteral("%1.%2 reads \"%3\", not \"%4\"")
                         .arg(QString::fromLatin1(expected.name), QString::fromLatin1(expected.property), actual,
                              expected.text);
        };
        for (const Expected& expected : window) compare(f.fe.rootObject(), expected);
        QObject* page = f.page(QStringLiteral("ReceiveView.qml"));
        QVERIFY(page);
        for (const Expected& expected : menu) compare(page, expected);
        if (more) more(f, wrong);
        QVERIFY2(wrong.isEmpty(), qPrintable(wrong.join(QStringLiteral("; "))));
    };

    const auto dialog = [](const char* text) { return QStringLiteral("[SignVerifyMessageDialog] ") + QString::fromUtf8(text); };
    const auto gui = [](const char* text) { return QStringLiteral("[BitcoinGUI] ") + QString::fromUtf8(text); };

    MarkingTranslator marking({QStringLiteral("SignVerifyMessageDialog"), QStringLiteral("AddressBookPage"),
                               QStringLiteral("BitcoinGUI"), QStringLiteral("SendCoinsDialog"),
                               QStringLiteral("MessageSigner"), QStringLiteral("DiagnosticsDialog"),
                               QStringLiteral("SignVerifyDialog")});
    const QString address_hint = dialog("Enter a Gridcoin address (e.g. S67nL4vELWwdDVzjgtEP4MxryarTZ9a8GB)");
    check(marking,
          {{"signVerifyDialog", "title", dialog("Signatures - Sign / Verify a Message")},
           {"signVerifyClose", "tip", QStringLiteral("[DiagnosticsDialog] Close")},
           {"signTab", "text", dialog("Sign Message")},
           {"verifyTab", "text", dialog("Verify Message")},
           {"signInfo", "text",
            dialog("You can sign messages with your addresses to prove you own them. Be careful not to sign anything "
                   "vague, as phishing attacks may try to trick you into signing your identity over to them. Only sign "
                   "fully-detailed statements you agree to.")},
           {"verifyInfo", "text",
            dialog("Enter the signing address, message (ensure you copy line breaks, spaces, tabs, etc. exactly) and "
                   "signature below to verify the message. Be careful not to read more into the signature than what is in "
                   "the signed message itself, to avoid being tricked by a man-in-the-middle attack.")},
           {"signAddress", "placeholderText", address_hint},
           {"verifyAddress", "placeholderText", address_hint},
           {"signAddress", "tip", dialog("The address to sign the message with (e.g. Sjz75uKHzUQJnSdzvpiigEGxseKkDhQToX)")},
           {"verifyAddress", "tip", dialog("The address the message was signed with (e.g. Sjz75uKHzUQJnSdzvpiigEGxseKkDhQToX)")},
           {"signPickAddress", "tip", dialog("Choose an address from the address book")},
           {"verifyPickAddress", "tip", dialog("Choose an address from the address book")},
           {"signPasteAddress", "tip", dialog("Paste address from clipboard")},
           {"verifyPasteAddress", "tip", dialog("Paste address from clipboard")},
           {"signMessage", "tip", dialog("Enter the message you want to sign here")},
           {"verifyMessage", "tip", QString()},
           {"signSignature", "placeholderText", dialog("Click \"Sign Message\" to generate signature")},
           {"verifySignature", "placeholderText", dialog("Enter Gridcoin signature")},
           {"signCopy", "tip", dialog("Copy the current signature to the system clipboard")},
           {"verifyPasteSignature", "tip", QStringLiteral("[SignVerifyDialog] Paste signature from clipboard")},
           {"signStart", "text", dialog("Sign Message")},
           {"verifyStart", "text", dialog("Verify Message")},
           {"signStart", "tip", dialog("Sign the message to prove you own this Gridcoin address")},
           {"verifyStart", "tip", dialog("Verify the message to ensure it was signed with the specified Gridcoin address")},
           {"signClear", "text", dialog("Clear All")},
           {"verifyClear", "text", dialog("Clear All")},
           {"signClear", "tip", dialog("Reset all sign message fields")},
           {"verifyClear", "tip", dialog("Reset all verify message fields")},
           // A native menu shows the marker as an access key.
           {"signMenu", "title", gui("Sign &message")},
           {"fileSignMessage", "text", gui("Sign &message...")},
           {"fileVerifyMessage", "text", gui("&Verify message...")},
           {"traySignMessage", "text", gui("Sign &message...")},
           {"trayVerifyMessage", "text", gui("&Verify message...")}},
          {{"menuSign", "text", QStringLiteral("[AddressBookPage] Sign Message")},
           {"menuVerify", "text", QStringLiteral("[AddressBookPage] Verify Message")}},
          [&dialog](RootFixture& f, QStringList& wrong) {
              // The adapter's texts, one of each context.
              bool answered = true;
              const auto answer = [&](quint64 id, const QString& expected) {
                  // One wait that ran out is enough: more would reach the
                  // watchdog's bound.
                  if (!answered) return;
                  answered = id != 0 && f.ended(f.finished.count() + 1);
                  if (!answered) {
                      wrong << QStringLiteral("no answer for: ") + expected;
                      return;
                  }
                  const QString actual = f.finished.last().at(2).toString();
                  if (actual != expected) wrong << QStringLiteral("\"%1\", not \"%2\"").arg(actual, expected);
              };
              const QString again = QStringLiteral(" ") + dialog("Please check the address and try again.");
              const QString check_signature = QStringLiteral(" ") + dialog("Please check the signature and try again.");
              answer(f.signer.sign(QStringLiteral("x"), QString()), dialog("The entered address is invalid.") + again);
              answer(f.signer.verify(Address(5), QString(), QStringLiteral("!")),
                     dialog("The signature could not be decoded.") + check_signature);
              answer(f.signer.sign(Address(1), QStringLiteral("hi")), dialog("Message signed."));
              answer(f.signer.verify(Address(5), QStringLiteral("hi"), SignatureText()), dialog("Message verified."));
              answer(f.signer.sign(Address(1), QString(static_cast<int>(MessageSigner::MAX_MESSAGE_BYTES) + 1, QLatin1Char('a'))),
                     QStringLiteral("[MessageSigner] The message is too long. A message can have at most 1 MB."));
              WalletOpGate& gate = f.fe.provider().walletOps();
              if (gate.begin(CapabilityKind::Send, [](quint64) {}, [](quint64, WalletOpGate::Result) {}) == 0) {
                  wrong << QStringLiteral("the other operation did not begin");
              }
              answer(f.signer.sign(Address(1), QStringLiteral("hi")),
                     QStringLiteral("[SendCoinsDialog] Another wallet operation is in progress. Please try again when it has finished."));
          });
    if (QTest::currentTestFailed()) return;

    // A translation's "(&X)" group goes, with the space before it.
    MnemonicTranslator mnemonic;
    check(mnemonic,
          {{"signTab", "text", QStringLiteral("tab one")},
           {"verifyTab", "text", QStringLiteral("verify it")},
           {"signStart", "text", QStringLiteral("sign it")},
           {"verifyStart", "text", QStringLiteral("verify it")},
           {"signClear", "text", QStringLiteral("clear & it")},
           {"verifyClear", "text", QStringLiteral("clear & it")}},
          {{"menuSign", "text", QStringLiteral("sign it")}, {"menuVerify", "text", QStringLiteral("verify it")}}, nullptr);
}

void QmlSignVerifyTests::detachDropsTheRequest()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::detachDropsTheRequest");
    RootFixture f;
    QVERIFY(f.ready());
    f.wallet.setLockState(true, true, false);
    QVERIFY(f.open("openSign", Address(1)));
    QVERIFY(Click(f.item("signStart")));
    QVERIFY2(Opened(f.item("unlockDialog")), "the prompt did not open");
    QVERIFY(f.signer.busy());

    // The front end's own detach, as at quit and at a lost connection.
    f.fe.detachModels();
    QVERIFY2(!f.signer.busy(), "the detached signer still has its request");
    QCOMPARE(f.signer.sign(Address(1), QStringLiteral("hi")), quint64(0));
    f.fe.detachModels();
    f.signer.detach();
    QVERIFY(!f.signer.busy());
    qml_test::PumpFor(50ms);
    QVERIFY(f.finished.isEmpty());
    QCOMPARE(f.wallet.messageCalls(), std::size_t{0});
}

void QmlSignVerifyTests::nothingElseWhileACallRuns()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::nothingElseWhileACallRuns");
    struct Row {
        const char* open;
        const char* address;
        const char* message;
        const char* signature;
        const char* status;
        const char* start;
        const char* picker;
        std::vector<const char*> buttons;
        QString answer;
        bool sign;
    };
    const std::vector<Row> rows{
        {"openSign", "signAddress", "signMessage", "signSignature", "signStatus", "signStart", "signPicker",
         {"signVerifyClose", "signPickAddress", "signPasteAddress", "signStart", "signClear"},
         QStringLiteral("Message signed."), true},
        {"openVerify", "verifyAddress", "verifyMessage", "verifySignature", "verifyStatus", "verifyStart", "verifyPicker",
         {"signVerifyClose", "verifyPickAddress", "verifyPasteAddress", "verifyPasteSignature", "verifyStart", "verifyClear"},
         QStringLiteral("Message verified."), false},
    };
    RootFixture f;
    QVERIFY(f.ready());
    f.wallet.m_message_latch = &f.latch;
    int count = 0;
    std::size_t calls = 0;
    for (const Row& row : rows) {
        QVERIFY(f.open(row.open, Address(1)));
        QObject* address = f.item(row.address);
        QObject* message = f.item(row.message);
        QObject* signature = f.item(row.signature);
        QObject* status = f.item(row.status);
        QObject* start = f.item(row.start);
        message->setProperty("text", QStringLiteral("hi"));
        if (!row.sign) signature->setProperty("text", SignatureText());
        f.latch.open = true;
        QVERIFY(Click(start));
        QVERIFY(f.ended(++count));
        ++calls;
        QCOMPARE(Text(status), row.answer);

        // The same once more, held: the last answer is gone at once.
        f.latch.open = false;
        QVERIFY(Click(start));
        QVERIFY(qml_test::PumpUntil([&] { return f.wallet.messageCalls() == calls + 1; }, qml_test::WAIT_BOUND));
        ++calls;
        QCOMPARE(Text(status), QString());
        QCOMPARE(Text(signature), row.sign ? QString() : SignatureText());
        QVERIFY(Flag(address, "readOnly"));
        QVERIFY(Flag(message, "readOnly"));
        for (const char* name : row.buttons) {
            QVERIFY2(f.onShow(name), name);
            QVERIFY2(!Flag(f.onShow(name), "enabled"), name);
        }

        QVERIFY(MouseClick(f.item("signVerifyClose")));
        qml_test::PumpFor(50ms);
        QVERIFY(Visible(f.dialog()));
        // A second press that still arrives does not take the answer away.
        QVERIFY(Click(start));
        // The shortcuts, with the focus in the address: a read-only TextArea
        // takes every key before the shortcuts see it, so with the focus in the
        // message these keys would do nothing in any case.
        QVERIFY(MouseClick(address));
        QVERIFY(GetsFocus(address));
        f.fe.provider().clipboard().setText(Address(2));
        f.key(Qt::Key_P, Qt::AltModifier);
        qml_test::PumpFor(50ms);
        QCOMPARE(Text(address), Address(1));
        f.key(Qt::Key_A, Qt::AltModifier);
        qml_test::PumpFor(50ms);
        QVERIFY(!Visible(f.item("signPicker")));
        QVERIFY(!Visible(f.item("verifyPicker")));

        f.latch.open = true;
        QVERIFY(f.ended(++count));
        QCOMPARE(Text(status), row.answer);
        QCOMPARE(Text(signature), row.sign ? Marker() : SignatureText());
        QCOMPARE(f.wallet.messageCalls(), calls);
        for (const char* name : row.buttons) QVERIFY2(Flag(f.onShow(name), "enabled"), name);

        // The same keys, with the same focus, and the same click work again.
        QVERIFY(Flag(address, "activeFocus"));
        f.key(Qt::Key_P, Qt::AltModifier);
        QCOMPARE(Text(address), Address(2));
        QVERIFY(MouseClick(address));
        QVERIFY(GetsFocus(address));
        f.key(Qt::Key_A, Qt::AltModifier);
        QVERIFY(Opened(f.item(row.picker)));
        f.key(Qt::Key_Escape);
        QVERIFY(Closed(f.item(row.picker)));
        QVERIFY(MouseClick(f.item("signVerifyClose")));
        QVERIFY(Closed(f.dialog()));
    }
}

void QmlSignVerifyTests::tabsDoNotMix()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::tabsDoNotMix");
    RootFixture f;
    QVERIFY(f.ready());
    QVERIFY(f.open("openSign", Address(1)));
    const QString title = f.dialog()->property("title").toString();
    QVERIFY(!title.isEmpty());
    QVERIFY2(Draws(f.dialog()->property("header").value<QQuickItem*>(), title), "the title is not drawn");

    // How many of a tab head's four marks are on: its flag, its line, and its
    // heavier and its brighter label.
    const auto marks = [&f](const char* name) {
        QObject* head = f.item(name);
        if (!head) return -1;
        const QQuickItem* background = head->property("background").value<QQuickItem*>();
        const QQuickItem* label = head->property("contentItem").value<QQuickItem*>();
        if (!background || background->childItems().size() != 1 || !label) return -1;
        return (Flag(head, "current") ? 1 : 0) + (background->childItems().first()->isVisible() ? 1 : 0) +
               (label->property("font").value<QFont>().weight() == QFont::DemiBold ? 1 : 0) +
               (label->opacity() >= 1.0 ? 1 : 0);
    };
    // How many buttons named `name` are on show, over both tabs.
    const auto shown = [&f](const char* name) {
        int visible = 0;
        for (QObject* button : f.main()->findChildren<QObject*>(QString::fromLatin1(name))) {
            if (Visible(button)) ++visible;
        }
        return visible;
    };
    for (const char* name : {"signTab", "verifyTab"}) {
        QObject* head = f.item(name);
        QVERIFY(!Text(head).isEmpty());
        QVERIFY2(Draws(head->property("contentItem").value<QQuickItem*>(), Text(head)), name);
    }
    QCOMPARE(marks("signTab"), 4);
    QCOMPARE(marks("verifyTab"), 0);
    QCOMPARE(shown("signCopy"), 1);
    QCOMPARE(shown("verifyPasteSignature"), 0);
    QVERIFY(f.signedNow());
    QCOMPARE(Text(f.item("verifyStatus")), QString());
    QCOMPARE(Text(f.item("verifySignature")), QString());

    QVERIFY(MouseClick(f.item("verifyTab")));
    QVERIFY(GetsFocus(f.item("verifyAddress")));
    QCOMPARE(marks("signTab"), 0);
    QCOMPARE(marks("verifyTab"), 4);
    QCOMPARE(shown("signCopy"), 0);
    QCOMPARE(shown("verifyPasteSignature"), 1);
    f.item("verifyAddress")->setProperty("text", Address(5));
    f.item("verifyMessage")->setProperty("text", QStringLiteral("hi"));
    f.item("verifySignature")->setProperty("text", SignatureText());
    QVERIFY(Click(f.item("verifyStart")));
    QVERIFY(f.ended(2));
    QCOMPARE(Text(f.item("verifyStatus")), QStringLiteral("Message verified."));
    QCOMPARE(Text(f.item("signStatus")), QStringLiteral("Message signed."));
    QCOMPARE(Text(f.item("signSignature")), Marker());

    // Back, with an address there: the message is what comes next.
    QVERIFY(MouseClick(f.item("signTab")));
    QVERIFY2(GetsFocus(f.item("signMessage")), "the sign tab did not get the focus");
    QCOMPARE(marks("signTab"), 4);
}

void QmlSignVerifyTests::windowBehindIsOutOfReach()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::windowBehindIsOutOfReach");
    RootFixture f;
    QVERIFY(f.ready());
    const auto path = [&f] { return f.main()->property("currentPath").toString(); };
    const QString first = path();
    // The Receive entry of the tab menu, at its left edge: beside the dialog.
    const QPointer<QQuickItem> entry(Delegate(f.item("menuList"), 2));
    QVERIFY(entry);
    QVERIFY(f.open("openSign", Address(1)));
    const QPoint beside = entry->mapToScene(QPointF(10, entry->height() / 2)).toPoint();
    const QQuickItem* background = f.dialog()->property("background").value<QQuickItem*>();
    QVERIFY(background);
    QVERIFY2(background->mapToScene(QPointF(0, 0)).x() > beside.x() + 5, "the dialog covers the place to click");

    QTest::mouseClick(f.window(), Qt::LeftButton, Qt::NoModifier, beside);
    qml_test::PumpFor(50ms);
    QVERIFY2(Visible(f.dialog()), "a click beside the dialog closed it");
    QCOMPARE(path(), first);

    // The same click reaches the entry once the dialog is closed.
    f.key(Qt::Key_Escape);
    QVERIFY(Closed(f.dialog()));
    QTest::mouseClick(f.window(), Qt::LeftButton, Qt::NoModifier, beside);
    QVERIFY(qml_test::PumpUntil([&] { return path().endsWith(QLatin1String("ReceiveView.qml")); }, qml_test::WAIT_BOUND));
}

void QmlSignVerifyTests::tipsAreShown()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::tipsAreShown");
    // The offscreen platform has the hover effects off, and the controls take
    // that over when they are made: none would ever be hovered.
    QStyleHints* const hints = QGuiApplication::styleHints();
    const bool hover_effects = hints->useHoverEffects();
    hints->setUseHoverEffects(true);
    qml_test::ScopeExit restore_hints([hints, hover_effects] { hints->setUseHoverEffects(hover_effects); });
    RootFixture f;
    QVERIFY(f.ready());
    QVERIFY(f.open("openSign", Address(1)));
    QQuickWindow* window = f.window();
    const int popups = PopupsShown(window->contentItem());
    // One of each kind of control: the address, the message and a button.
    for (const char* name : {"signAddress", "signMessage", "signStart"}) {
        const QPointer<QQuickItem> item(qobject_cast<QQuickItem*>(f.item(name)));
        QVERIFY2(item, name);
        const QString tip = item->property("tip").toString();
        QVERIFY2(!tip.isEmpty(), name);
        QVERIFY2(!Draws(window->contentItem(), tip), name);
        // The click waits until the layout has settled; the move after it is what
        // hovers.
        if (item->property("readOnly").isValid()) QVERIFY2(MouseClick(item), name);
        const QPoint centre = item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
        QTest::mouseMove(window, centre - QPoint(2, 0));
        qml_test::PumpFor(20ms);
        QTest::mouseMove(window, centre);
        QVERIFY2(qml_test::PumpUntil([&] { return Draws(window->contentItem(), tip); }, qml_test::WAIT_BOUND), name);
        QCOMPARE(PopupsShown(window->contentItem()), popups + 1);
    }

    // The message to verify has no tooltip, and so no empty one either.
    QVERIFY(MouseClick(f.item("verifyTab")));
    const QPointer<QQuickItem> message(qobject_cast<QQuickItem*>(f.item("verifyMessage")));
    QVERIFY(MouseClick(message));
    const QPoint centre = message->mapToScene(QPointF(message->width() / 2, message->height() / 2)).toPoint();
    QTest::mouseMove(window, centre - QPoint(2, 0));
    qml_test::PumpFor(20ms);
    QTest::mouseMove(window, centre);
    QVERIFY(qml_test::PumpUntil([&] { return Flag(message, "hovered"); }, qml_test::WAIT_BOUND));
    // Twice the delay of a tooltip.
    QVERIFY(PumpPast(1s));
    QCOMPARE(PopupsShown(window->contentItem()), popups);
}

void QmlSignVerifyTests::iconsBelongToTheirButtons()
{
    qml_test::Watchdog watchdog("QmlSignVerifyTests::iconsBelongToTheirButtons");
    RootFixture f;
    QVERIFY(f.ready());
    QVERIFY(f.dialog());
    const std::vector<std::pair<const char*, const char*>> rows{
        {"signVerifyClose", "generic/ic_close"},
        {"signPickAddress", "buttons/ic_btn_open_menu"},
        {"verifyPickAddress", "buttons/ic_btn_open_menu"},
        {"signPasteAddress", "buttons/ic_btn_paste"},
        {"verifyPasteAddress", "buttons/ic_btn_paste"},
        {"signCopy", "generic/ic_copy"},
        {"verifyPasteSignature", "buttons/ic_btn_paste"},
        {"signStart", "buttons/ic_btn_sign"},
        {"verifyStart", "buttons/ic_btn_verify"},
        {"signClear", "buttons/ic_btn_clear_all"},
        {"verifyClear", "buttons/ic_btn_clear_all"},
    };
    QString error;
    for (const char* theme : {"dark", "light"}) {
        const QString shade = QString::fromLatin1(theme);
        EvaluateIn(f.dialog(), QStringLiteral("MMPTheme.theme = MMPTheme.%1Theme").arg(shade), error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        for (const auto& row : rows) {
            QObject* button = f.item(row.first);
            QVERIFY2(button, row.first);
            const QString path = QStringLiteral(":/icons/%1_%2.svg").arg(QString::fromLatin1(row.second), shade);
            QVERIFY2(QFile::exists(path), qPrintable(path));
            const QString source = EvaluateIn(button, QStringLiteral("icon.source.toString()"), error).toString();
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QCOMPARE(source, QStringLiteral("qrc") + path);
        }
    }
}
