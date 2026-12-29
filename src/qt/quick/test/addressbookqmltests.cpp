// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "addressbookqmltests.h"

#include "addressbookfakes.h"
#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"

#include <chainparams.h>
#include <interfaces/wallet.h>
#include <qt/quick/addressbookadapter.h>
#include <qt/quick/addresslistmodel.h>
#include <qt/quick/clipboard.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/sendadapter.h>
#include <qt/quick/walletopgate.h>
#include <qt/test/modelfakes.h>
#include <util.h>

#include <QApplication>
#include <QByteArray>
#include <QCoreApplication>
#include <QEvent>
#include <QMetaMethod>
#include <QMetaObject>
#include <QPoint>
#include <QPointF>
#include <QPointer>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRectF>
#include <QSettings>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTest>
#include <QThreadPool>
#include <QUrl>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using qml_test::AddressFakeWallet;
using Method = AddressFakeWallet::Method;
using Fill = std::function<void(AddressFakeWallet&)>;

//! The carried root, as gridcoinresearch-qml loads it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

std::string Std(unsigned char b)
{
    return qml_test::BookAddress(b);
}

QString Address(unsigned char b)
{
    return QString::fromStdString(Std(b));
}

QString DuplicateText(const QString& address)
{
    return QCoreApplication::translate("EditAddressDialog", "The entered address \"%1\" is already in the address book.")
        .arg(address);
}

//! Keeps a closed QML window from quitting the application for the life of a
//! test.
class NoQuitOnLastWindow
{
public:
    NoQuitOnLastWindow() : m_old(qApp->quitOnLastWindowClosed()) { qApp->setQuitOnLastWindowClosed(false); }
    ~NoQuitOnLastWindow() { qApp->setQuitOnLastWindowClosed(m_old); }
    NoQuitOnLastWindow(const NoQuitOnLastWindow&) = delete;
    NoQuitOnLastWindow& operator=(const NoQuitOnLastWindow&) = delete;

private:
    bool m_old;
};

//! Joins the global pool, so no pooled read outlives the harness's fakes.
void ReapPool()
{
    QThreadPool::globalInstance()->waitForDone();
}

//! Posts a no-op on the serial lane and pumps until it is delivered.
bool SerialProbe(QmlCallRunner& runner)
{
    auto delivered = std::make_shared<bool>(false);
    if (!runner.postSerial([] {}, [delivered] { *delivered = true; })) return false;
    return qml_test::PumpUntil([delivered] { return *delivered; }, qml_test::WAIT_BOUND);
}

//! The object named `name` under `parent`, or null.
QObject* Child(QObject* parent, const char* name)
{
    return parent ? parent->findChild<QObject*>(QString::fromLatin1(name)) : nullptr;
}

QString Text(QObject* object)
{
    return object ? object->property("text").toString() : QString();
}

bool Visible(QObject* object)
{
    return object && object->property("visible").toBool();
}

bool Enabled(QObject* object)
{
    return object && object->property("enabled").toBool();
}

bool HasFocus(QObject* object)
{
    return object && object->property("activeFocus").toBool();
}

//! Clicks a button by emitting its clicked signal through its meta-object.
bool Click(QObject* button)
{
    return button && QMetaObject::invokeMethod(button, "clicked");
}

//! Chooses a menu entry by emitting its triggered signal.
bool Trigger(QObject* entry)
{
    return entry && QMetaObject::invokeMethod(entry, "triggered");
}

//! Clicks the centre of an item with a real mouse press and release on its
//! window.
bool MouseClick(QObject* object, Qt::MouseButton button = Qt::LeftButton, bool twice = false)
{
    QQuickItem* item = qobject_cast<QQuickItem*>(object);
    if (!item || !item->window()) return false;
    const QPoint centre = item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
    if (twice) {
        QTest::mouseDClick(item->window(), button, Qt::NoModifier, centre);
    } else {
        QTest::mouseClick(item->window(), button, Qt::NoModifier, centre);
    }
    return true;
}

//! The delegate of `row` in a ListView, once it exists; null after 2 s.
QQuickItem* Delegate(QObject* list, int row)
{
    if (!list) return nullptr;
    QQuickItem* item = nullptr;
    qml_test::PumpUntil(
        [&] {
            item = nullptr;
            // The list applies a change of its model only when it is laid out.
            QMetaObject::invokeMethod(list, "forceLayout");
            QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, item), Q_ARG(int, row));
            return item != nullptr;
        },
        qml_test::WAIT_BOUND);
    return item;
}

//! Adds the column headers of a TableHeader under `item` to `cells`, left to
//! right. The Repeater's items are found as visual children only.
void HeaderCells(QQuickItem* item, std::vector<QQuickItem*>& cells)
{
    if (!item) return;
    for (QQuickItem* child : item->childItems()) {
        if (child->metaObject()->indexOfProperty("ascending") >= 0 && child->metaObject()->indexOfProperty("active") >= 0) {
            cells.push_back(child);
        }
        HeaderCells(child, cells);
    }
}

std::vector<QQuickItem*> HeaderCells(QObject* page)
{
    std::vector<QQuickItem*> cells;
    HeaderCells(qobject_cast<QQuickItem*>(page), cells);
    return cells;
}

bool Active(QQuickItem* cell)
{
    return cell->property("active").toBool();
}

bool Ascending(QQuickItem* cell)
{
    return cell->property("ascending").toBool();
}

QStringList Column(const AddressListModel& list, int role)
{
    QStringList values;
    for (int row = 0; row < list.rowCount(); ++row) {
        values.append(list.data(list.index(row, 0), role).toString());
    }
    return values;
}

QStringList Labels(const AddressListModel& list)
{
    return Column(list, AddressListModel::LabelRole);
}

QStringList Addresses(const AddressListModel& list)
{
    return Column(list, AddressListModel::AddressRole);
}

//! `addresses` in the order the list gives them when sorted by address.
QStringList Sorted(QStringList addresses, bool ascending)
{
    std::sort(addresses.begin(), addresses.end(), [ascending](const QString& a, const QString& b) {
        const int order = QString::compare(a, b, Qt::CaseInsensitive);
        return ascending ? order < 0 : order > 0;
    });
    return addresses;
}

std::unique_ptr<qt_test::QmlFakeWallet> Filled(const Fill& fill)
{
    auto wallet = std::make_unique<AddressFakeWallet>();
    fill(*wallet);
    return wallet;
}

//! One page in a window of its own, with the prompts the main window
//! holds, over a front end with its models attached. The page is behind a
//! Loader, so a test can destroy it and make it again as a tab switch does.
struct PageFixture {
    //! `page` is the page's type, "ReceiveView", "FavoritesView" or
    //! "SendView"; `fill` prepares the wallet before the address table reads
    //! it.
    PageFixture(const char* page, const Fill& fill) : harness(Filled(fill))
    {
        fe.attachModels(harness.bundle());
        QmlProvider::install(&fe.provider());
        engine.addImportPath(QStringLiteral("qrc:/qt/qml"));
        const QByteArray source = "import QtQuick\nimport QtQuick.Controls\nimport Gridcoin.App\n"
                                  "ApplicationWindow {\n"
                                  "    width: 900\n"
                                  "    height: 700\n"
                                  "    visible: true\n"
                                  "    WalletPrompts { }\n"
                                  "    Component { id: pageComponent; " + QByteArray(page) + " { } }\n"
                                  "    Loader { objectName: \"pageLoader\"; anchors.fill: parent; sourceComponent: pageComponent }\n"
                                  "}\n";
        QQmlComponent component(&engine);
        component.setData(source, QUrl(QStringLiteral("qrc:/qmltest/addresspagewrapper.qml")));
        window.reset(component.create());
        if (!window) errors = component.errorString();
    }
    PageFixture(const PageFixture&) = delete;
    PageFixture& operator=(const PageFixture&) = delete;

    //! True once the window is on show with its page.
    bool shown()
    {
        QQuickWindow* quick_window = qobject_cast<QQuickWindow*>(window.get());
        return quick_window && qml_test::PumpUntil([&] { return quick_window->isExposed(); }, qml_test::WAIT_BOUND) && page();
    }
    //! Makes the window the active one, so its items take the keyboard.
    bool activate()
    {
        QQuickWindow* quick_window = qobject_cast<QQuickWindow*>(window.get());
        if (!quick_window) return false;
        quick_window->requestActivate();
        return qml_test::PumpUntil([&] { return quick_window->isActive(); }, qml_test::WAIT_BOUND);
    }
    QObject* loader() const { return Child(window.get(), "pageLoader"); }
    QObject* page() const { return loader() ? loader()->property("item").value<QObject*>() : nullptr; }
    //! The object named `name` on the page.
    QObject* item(const char* name) const { return Child(page(), name); }

    //! Destroys the page.
    bool closePage()
    {
        const QPointer<QObject> old(page());
        if (!old || !loader()->setProperty("active", false)) return false;
        return qml_test::PumpUntil(
            [&old] {
                // No event loop runs, so a deferred delete is sent by hand.
                QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                return old.isNull();
            },
            qml_test::WAIT_BOUND);
    }
    //! Makes a new page after closePage().
    bool openPage()
    {
        return loader()->setProperty("active", true) && qml_test::PumpUntil([this] { return page() != nullptr; }, qml_test::WAIT_BOUND);
    }

    //! Occupies the serial lane until `latch` opens. True once it has entered.
    bool holdLane()
    {
        if (!fe.callRunner().postSerial([this] { entered = true; latch.wait(); }, {})) return false;
        return qml_test::PumpUntil([this] { return entered.load(); }, qml_test::WAIT_BOUND);
    }
    //! Waits for the answer number `count`, and then for what the serial lane
    //! would still bring. False if there was one answer more.
    bool ended(int count)
    {
        return qml_test::PumpUntil([this, count] { return finished.count() >= count; }, qml_test::WAIT_BOUND) &&
               SerialProbe(fe.callRunner()) && finished.count() == count;
    }
    bool opened(QObject* popup) const
    {
        return popup && qml_test::PumpUntil([popup] { return Visible(popup); }, qml_test::WAIT_BOUND);
    }
    bool closed(QObject* popup) const
    {
        return popup && qml_test::PumpUntil([popup] { return !Visible(popup); }, qml_test::WAIT_BOUND);
    }

    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    AddressFakeWallet& wallet{static_cast<AddressFakeWallet&>(harness.wallet())};
    qml_test::ScopeExit reap{ReapPool};
    qt_test::FakeLatch latch;
    std::atomic<bool> entered{false};
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe{ROOT_URL, qml_test::CountingCallbacks(disconnects)};
    AddressBookAdapter& adapter{fe.provider().addressBook()};
    Clipboard& clipboard{fe.provider().clipboard()};
    QSignalSpy finished{&adapter, &AddressBookAdapter::finished};
    qml_test::ScopeExit detach{[this] { fe.detachModels(); }};
    qml_test::ScopeExit uninstall{[] { QmlProvider::install(nullptr); }};
    QQmlEngine engine;
    QString errors;
    std::unique_ptr<QObject> window;
    qml_test::ScopeExit open{[this] { latch.open = true; }};
};

//! The address of the list's current row, or an empty string.
QString CurrentAddress(QObject* view, const AddressListModel& list)
{
    const int row = view->property("currentIndex").toInt();
    return row < 0 ? QString() : list.data(list.index(row, 0), AddressListModel::AddressRole).toString();
}

//! The current row's delegate, or null.
QObject* CurrentItem(QObject* view)
{
    return view->property("currentItem").value<QObject*>();
}

//! Whether the current row is on show in the list's own area, in full.
bool CurrentRowInSight(QObject* view)
{
    const QQuickItem* list = qobject_cast<QQuickItem*>(view);
    const QQuickItem* row = qobject_cast<QQuickItem*>(CurrentItem(view));
    if (!list || !row) return false;
    const QRectF place = row->mapRectToItem(list, QRectF(0, 0, row->width(), row->height()));
    return place.top() >= 0 && place.bottom() <= list->height();
}

//! Whether the entry of `address` is the current one, in its row and in the
//! delegate the buttons and the menu act on. Waits for it, and then for a
//! change that would still come.
bool StaysSelected(QObject* view, const AddressListModel& list, const QString& address)
{
    const auto selected = [&] {
        QObject* item = CurrentItem(view);
        return CurrentAddress(view, list) == address && item && item->property("entryAddress").toString() == address;
    };
    if (!qml_test::PumpUntil(selected, qml_test::WAIT_BOUND)) return false;
    // The view applies a change of its model only when it is laid out.
    QMetaObject::invokeMethod(view, "forceLayout");
    qml_test::PumpFor(50ms);
    return selected();
}

//! Checks that the current row's buttons act on the entry of `address`, on an
//! address page that lists it with a label.
void CheckActions(PageFixture& f, QObject* view, const QString& address, const QString& label)
{
    QVERIFY(Click(Child(CurrentItem(view), "copyButton")));
    QCOMPARE(f.clipboard.text(), address);

    QObject* dialog = f.item("editAddressDialog");
    QVERIFY(dialog);
    QVERIFY(Click(Child(CurrentItem(view), "editButton")));
    QVERIFY(f.opened(dialog));
    QCOMPARE(Text(Child(dialog, "addressField")), address);
    QCOMPARE(Text(Child(dialog, "labelField")), label);
    QVERIFY(Click(Child(dialog, "cancelButton")));
    QVERIFY(f.closed(dialog));

    // Favourites only.
    QObject* remove = f.item("removeAddressButton");
    if (!remove) return;
    QObject* prompt = f.item("deletePrompt");
    QVERIFY(Click(remove));
    QVERIFY(f.opened(prompt));
    QCOMPARE(Text(Child(prompt, "promptText")), QStringLiteral("Delete \"%1\" from your favourites?").arg(label));
    QVERIFY(Click(Child(prompt, "promptYes")));
    QVERIFY(qml_test::PumpUntil([&] { return f.wallet.addressCalls(Method::Delete) == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(qml_test::PumpUntil([&] { return !f.wallet.booked(address.toStdString()); }, qml_test::WAIT_BOUND));
}

//! The text beside the number of entries, "" when it is not there.
QString RecordLabel(QObject* count)
{
    QQuickItem* item = qobject_cast<QQuickItem*>(count);
    if (!item || !item->parentItem()) return QString();
    for (QQuickItem* child : item->parentItem()->childItems()) {
        if (Text(child).contains(QStringLiteral("record"))) return Text(child);
    }
    return QString();
}

//! Whether `popup` is still open after a click on the window's corner, outside
//! of it.
bool OpenAfterClickOutside(PageFixture& f, QObject* popup)
{
    const auto open = [popup] { return popup->property("opened").toBool(); };
    if (!qml_test::PumpUntil(open, qml_test::WAIT_BOUND)) return false;
    QTest::mouseClick(qobject_cast<QQuickWindow*>(f.window.get()), Qt::LeftButton, Qt::NoModifier, QPoint(5, 5));
    qml_test::PumpFor(50ms);
    return open();
}

//! Whether the view shows the entry of `address` in the row the list has it.
bool Listed(QObject* view, const AddressListModel& list, const QString& address)
{
    return qml_test::PumpUntil(
        [&] {
            QQuickItem* item = nullptr;
            const int row = list.rowOf(address);
            if (row < 0) return false;
            // The list applies a change of its model only when it is laid out.
            QMetaObject::invokeMethod(view, "forceLayout");
            QMetaObject::invokeMethod(view, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, item), Q_ARG(int, row));
            return item && item->property("entryAddress").toString() == address;
        },
        qml_test::WAIT_BOUND);
}

//! What the page `page` shows of the book, with its own entries of the kind
//! `receiving` and one of the other kind.
void CheckBookShown(const char* page, bool receiving)
{
    PageFixture f(page, [receiving](AddressFakeWallet& wallet) {
        // Sorted in the order of the numbers, with one label that is markup.
        for (unsigned char i = 1; i <= 12; ++i) {
            wallet.fill(Std(i), i == 1 ? std::string("<b>a</b>") : std::string(1, static_cast<char>('a' + i)), receiving);
        }
        wallet.fill(Std(20), "other", !receiving);
    });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QObject* list = f.item(receiving ? "receiveList" : "favouritesList");
    QVERIFY(list);
    QCOMPARE(list->property("count").toInt(), 12);
    QObject* count = f.item(receiving ? "receiveCount" : "favouritesCount");
    QCOMPARE(Text(count), QStringLiteral("12"));
    QCOMPARE(RecordLabel(count), QStringLiteral(" record(s)"));
    QObject* qr = f.item("showQrButton");
    QVERIFY(qr);
    QVERIFY(!Visible(qr));

    QQuickItem* first = Delegate(list, 0);
    QVERIFY(first);
    QObject* label = Child(first, "labelText");
    QObject* address = Child(first, "addressText");
    QVERIFY(label);
    QVERIFY(address);
    QCOMPARE(Text(label), QStringLiteral("<b>a</b>"));
    QCOMPARE(label->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
    QCOMPARE(Text(address), Address(1));
    QCOMPARE(address->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
    QVERIFY(Click(Child(first, "copyButton")));
    QCOMPARE(f.clipboard.text(), Address(1));
    QQuickItem* second = Delegate(list, 1);
    QVERIFY(second);
    QCOMPARE(Text(Child(second, "labelText")), QStringLiteral("c"));
    QCOMPARE(Text(Child(second, "addressText")), Address(2));
    // Only the current row has the buttons.
    for (const char* button : {"copyButton", "editButton"}) {
        QVERIFY2(Visible(Child(first, button)), button);
        QVERIFY2(!Visible(Child(second, button)), button);
    }

    QObject* search = f.item(receiving ? "receiveSearch" : "favouritesSearch");
    QVERIFY(search);
    QVERIFY(search->setProperty("text", QStringLiteral("<B>")));
    QCOMPARE(list->property("count").toInt(), 1);
    QCOMPARE(Text(count), QStringLiteral("1"));

    // The adapter is the installed provider's.
    QQmlComponent component(&f.engine);
    component.setData("import QtQuick; import Gridcoin.Qml; QtObject { property int m: AddressBook.marker }",
                      QUrl(QStringLiteral("qrc:/qmltest/marker.qml")));
    std::unique_ptr<QObject> object(component.create());
    QVERIFY2(object, qPrintable(component.errorString()));
    QCOMPARE(object->property("m").toInt(), f.fe.provider().marker());
}

} // namespace

void QmlAddressBookQmlTests::initTestCase()
{
    // The tests that build OptionsModel by hand keep its settings out of the
    // user's store, as the Qt tests' OptionsModelTests does.
    m_prev_organization = QCoreApplication::organizationName();
    m_prev_application = QCoreApplication::applicationName();
    m_prev_format = QSettings::defaultFormat();

    m_settings_root = std::make_unique<QTemporaryDir>();
    QVERIFY(m_settings_root->isValid());

    QCoreApplication::setOrganizationName(QStringLiteral("GridcoinTest"));
    QCoreApplication::setApplicationName(QStringLiteral("addressbookqmltests"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_settings_root->path());

    SelectParams(CBaseChainParams::REGTEST);
}

void QmlAddressBookQmlTests::cleanupTestCase()
{
    QSettings::setDefaultFormat(m_prev_format);
    QCoreApplication::setOrganizationName(m_prev_organization);
    QCoreApplication::setApplicationName(m_prev_application);
    m_settings_root.reset();
}

void QmlAddressBookQmlTests::init()
{
    // OptionsModel::Init reaches GetDataDir(false), which creates a datadir:
    // point -datadir at a temporary directory.
    m_prev_datadir_set = gArgs.IsArgSet("-datadir");
    m_prev_datadir = gArgs.GetArg("-datadir", "");
    m_data_dir = std::make_unique<QTemporaryDir>();
    QVERIFY(m_data_dir->isValid());
    gArgs.ForceSetArg("-datadir", m_data_dir->path().toStdString());
    gArgs.ClearPathCache();
}

void QmlAddressBookQmlTests::cleanup()
{
    // A model harness points the settings at its own directory and cannot
    // put the path back (QSettings has no getter), so this class's path is
    // applied again first.
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_settings_root->path());
    QSettings().clear();
    if (m_prev_datadir_set) {
        gArgs.ForceSetArg("-datadir", m_prev_datadir);
    } else {
        gArgs.ClearForcedArg("-datadir");
    }
    gArgs.ClearPathCache();
    m_data_dir.reset();
}

void QmlAddressBookQmlTests::receivePageShowsTheBook()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::receivePageShowsTheBook");
    CheckBookShown("ReceiveView", true);
}

void QmlAddressBookQmlTests::favouritesPageShowsTheBook()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::favouritesPageShowsTheBook");
    CheckBookShown("FavoritesView", false);
}

void QmlAddressBookQmlTests::dialogWaitsForTheAnswer()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::dialogWaitsForTheAnswer");
    PageFixture f("FavoritesView", [](AddressFakeWallet& wallet) { wallet.fill(Std(1), "one", false); });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QVERIFY(f.activate());
    QObject* dialog = f.item("editAddressDialog");
    QVERIFY(Click(f.item("addAddressButton")));
    QVERIFY(f.opened(dialog));
    QObject* label = Child(dialog, "labelField");
    QObject* address = Child(dialog, "addressField");
    QObject* error = Child(dialog, "addressError");
    QObject* ok = Child(dialog, "okButton");
    QVERIFY(label);
    QVERIFY(address);
    QVERIFY(error);
    QVERIFY(ok);
    QObject* cancel = Child(dialog, "cancelButton");
    QVERIFY(cancel);
    QVERIFY(!Visible(error));
    QVERIFY(Enabled(label));
    QVERIFY(Enabled(address));
    QVERIFY2(dialog->property("modal").toBool(), "the page behind the dialog can be used");
    QVERIFY2(OpenAfterClickOutside(f, dialog), "a click outside closed the dialog");
    const qreal height = dialog->property("height").toReal();

    label->setProperty("text", QStringLiteral("two"));
    address->setProperty("text", Address(1));
    QVERIFY(MouseClick(ok));
    QVERIFY(qml_test::PumpUntil([&] { return Visible(error) || !Visible(dialog); }, qml_test::WAIT_BOUND));
    QVERIFY2(Visible(dialog), "closed after a refused address");
    QCOMPARE(Text(error), DuplicateText(Address(1)));
    QCOMPARE(error->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
    QCOMPARE(Text(label), QStringLiteral("two"));
    QCOMPARE(Text(address), Address(1));
    QVERIFY(dialog->property("height").toReal() > height);
    QVERIFY(qml_test::PumpUntil([&] { return HasFocus(label); }, qml_test::WAIT_BOUND));
    // The dialog shows the refusal, so the main window does not.
    QObject* result = Child(f.window.get(), "resultPrompt");
    QVERIFY(result);
    QVERIFY(!Visible(result));

    // A good address, held at the wallet: the dialog waits, and takes no
    // second answer.
    f.wallet.m_set_latch = &f.latch;
    address->setProperty("text", Address(2));
    QVERIFY(Enabled(ok));
    QVERIFY(Click(ok));
    QVERIFY(qml_test::PumpUntil([&] { return f.wallet.addressCalls(Method::Set) == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(Visible(dialog));
    QVERIFY(!Visible(error));
    QVERIFY(!Enabled(ok));
    QVERIFY(!Enabled(label));
    QVERIFY(!Enabled(address));
    QVERIFY2(HasFocus(cancel), "Escape does not reach the dialog");
    f.latch.open = true;
    QVERIFY2(f.closed(dialog), "still open after the address was saved");
    QVERIFY(f.wallet.booked(Std(2)) == std::optional<std::string>("two"));

    // A request that cannot start says so.
    QVERIFY(Click(f.item("addAddressButton")));
    QVERIFY(f.opened(dialog));
    f.adapter.detach();
    QVERIFY(Click(ok));
    QCOMPARE(Text(error), QCoreApplication::translate("SendCoinsDialog", "Another wallet operation is in progress. Please try again when it has finished."));
    QVERIFY(Visible(error));
    QVERIFY(Visible(dialog));

    QVERIFY(qml_test::PumpUntil([&] { return HasFocus(label); }, qml_test::WAIT_BOUND));
    QTest::keyClick(qobject_cast<QQuickWindow*>(f.window.get()), Qt::Key_Escape);
    QVERIFY2(f.closed(dialog), "Escape did not close the dialog");
}

void QmlAddressBookQmlTests::dialogUnbooked()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::dialogUnbooked");
    {
        PageFixture f("ReceiveView", [](AddressFakeWallet& wallet) {
            wallet.addUnbooked(Std(1));
            wallet.addUnbooked(Std(2));
        });
        QVERIFY2(f.window, qPrintable(f.errors));
        QVERIFY(f.shown());
        f.wallet.m_unbooked_latch = &f.latch;
        QObject* dialog = f.item("editAddressDialog");
        QVERIFY(Click(f.item("addExistingButton")));
        QVERIFY(f.opened(dialog));
        QObject* box = Child(dialog, "addressBox");
        QObject* ok = Child(dialog, "okButton");
        QVERIFY(box);
        QVERIFY(Visible(box));
        QVERIFY(!Visible(Child(dialog, "addressField")));
        QVERIFY(qml_test::PumpUntil([&] { return f.wallet.addressCalls(Method::Unbooked) == 1; }, qml_test::WAIT_BOUND));
        QVERIFY2(!Enabled(box), "enabled before the answer");
        QVERIFY(!Enabled(ok));
        f.latch.open = true;
        QVERIFY(qml_test::PumpUntil([&] { return Enabled(box); }, qml_test::WAIT_BOUND));
        QCOMPARE(box->property("count").toInt(), 2);
        QVERIFY(Enabled(ok));
        const QString chosen = box->property("currentText").toString();
        QCOMPARE(chosen, std::min(Address(1), Address(2)));

        Child(dialog, "labelField")->setProperty("text", QStringLiteral("found"));
        f.latch.open = false;
        f.wallet.m_set_latch = &f.latch;
        QVERIFY(Click(ok));
        QVERIFY(qml_test::PumpUntil([&] { return f.wallet.addressCalls(Method::Set) == 1; }, qml_test::WAIT_BOUND));
        QVERIFY(!Enabled(box));
        f.latch.open = true;
        QVERIFY(f.closed(dialog));
        QVERIFY(f.wallet.booked(chosen.toStdString()) == std::optional<std::string>("found"));
    }
    {
        PageFixture f("ReceiveView", [](AddressFakeWallet&) {});
        QVERIFY2(f.window, qPrintable(f.errors));
        QVERIFY(f.shown());
        QObject* dialog = f.item("editAddressDialog");
        QVERIFY(Click(f.item("addExistingButton")));
        QVERIFY(f.opened(dialog));
        QObject* error = Child(dialog, "addressError");
        QVERIFY(qml_test::PumpUntil([&] { return Visible(error); }, qml_test::WAIT_BOUND));
        QCOMPARE(Text(error), QStringLiteral("No unbooked addresses"));
        QVERIFY(!Enabled(Child(dialog, "addressBox")));
        QVERIFY(!Enabled(Child(dialog, "okButton")));
        // As Return in the label does.
        QVERIFY(Click(Child(dialog, "okButton")));
        QVERIFY(!f.adapter.busy());
        QVERIFY(Visible(dialog));
    }
    // An answer to a dialog that was closed does not reach the next one.
    {
        PageFixture f("ReceiveView", [](AddressFakeWallet&) {});
        QVERIFY2(f.window, qPrintable(f.errors));
        QVERIFY(f.shown());
        f.wallet.m_unbooked_latch = &f.latch;
        QObject* dialog = f.item("editAddressDialog");
        QVERIFY(Click(f.item("addExistingButton")));
        QVERIFY(f.opened(dialog));
        QVERIFY(qml_test::PumpUntil([&] { return f.wallet.addressCalls(Method::Unbooked) == 1; }, qml_test::WAIT_BOUND));
        QVERIFY(Click(Child(dialog, "cancelButton")));
        QVERIFY(f.closed(dialog));
        QVERIFY(Click(f.item("addAddressButton")));
        QVERIFY(f.opened(dialog));
        QSignalSpy ready(&f.adapter, &AddressBookAdapter::unbookedReady);
        f.latch.open = true;
        QVERIFY(qml_test::PumpUntil([&] { return ready.count() == 1; }, qml_test::WAIT_BOUND));
        QObject* error = Child(dialog, "addressError");
        QVERIFY(error);
        QVERIFY2(!Visible(error), qPrintable(Text(error)));
        // The dialog for a new address makes no such read.
        ReapPool();
        QCOMPARE(f.wallet.addressCalls(Method::Unbooked), 1);
    }
}

void QmlAddressBookQmlTests::cancelledPromptKeepsTheDialog()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::cancelledPromptKeepsTheDialog");
    // Locked, with no key in the pool: a new address needs the passphrase.
    PageFixture f("ReceiveView", [](AddressFakeWallet& wallet) { wallet.setLockState(true, true, false); });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    WalletOpGate& gate = f.fe.provider().walletOps();
    QSignalSpy prompts(&gate, &WalletOpGate::unlockRequested);
    QObject* dialog = f.item("editAddressDialog");
    QVERIFY(Click(f.item("addAddressButton")));
    QVERIFY(f.opened(dialog));
    QObject* label = Child(dialog, "labelField");
    QObject* ok = Child(dialog, "okButton");
    QVERIFY(label);
    QVERIFY(ok);
    label->setProperty("text", QStringLiteral("rent"));
    QVERIFY(Click(ok));
    QVERIFY2(qml_test::PumpUntil([&] { return prompts.count() == 1; }, qml_test::WAIT_BOUND), "no prompt");
    QVERIFY(Visible(dialog));

    QVERIFY(gate.cancelUnlock(prompts.at(0).at(0).toULongLong()));
    QVERIFY(f.ended(1));
    QCOMPARE(f.finished.at(0).at(1).value<AddressBookAdapter::Outcome>(), AddressBookAdapter::Cancelled);
    QVERIFY2(Visible(dialog), "closed by a cancelled prompt");
    QVERIFY(!Visible(Child(dialog, "addressError")));
    QCOMPARE(Text(label), QStringLiteral("rent"));
    QVERIFY(Enabled(label));
    QVERIFY(Enabled(ok));
}

void QmlAddressBookQmlTests::favouritesActions()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::favouritesActions");
    PageFixture f("FavoritesView", [](AddressFakeWallet& wallet) { wallet.fill(Std(1), "one", false); });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QObject* list = f.item("favouritesList");
    QObject* dialog = f.item("editAddressDialog");
    QVERIFY(list);
    QVERIFY(dialog);
    QObject* label = Child(dialog, "labelField");
    QObject* address = Child(dialog, "addressField");
    QObject* ok = Child(dialog, "okButton");
    QVERIFY(label);
    QVERIFY(address);

    // Add.
    QVERIFY(Click(f.item("addAddressButton")));
    QVERIFY(f.opened(dialog));
    label->setProperty("text", QStringLiteral("two"));
    address->setProperty("text", Address(2));
    QVERIFY(Click(ok));
    QVERIFY(f.closed(dialog));
    QVERIFY(f.wallet.booked(Std(2)) == std::optional<std::string>("two"));
    QVERIFY(qml_test::PumpUntil([&] { return list->property("count").toInt() == 2; }, qml_test::WAIT_BOUND));

    // Edit, by a double click on the first row.
    QQuickItem* row = Delegate(list, 0);
    QVERIFY(row);
    QVERIFY(MouseClick(row, Qt::LeftButton, true));
    QVERIFY(f.opened(dialog));
    QCOMPARE(dialog->property("title").toString(), QStringLiteral("Edit sending address"));
    QCOMPARE(Text(label), QStringLiteral("one"));
    QCOMPARE(Text(address), Address(1));
    QVERIFY(Enabled(address));
    // OK with nothing changed closes it.
    const int sets = f.wallet.addressCalls(Method::Set);
    QVERIFY(Click(ok));
    QVERIFY2(f.closed(dialog), "still open with nothing to change");
    QVERIFY(SerialProbe(f.fe.callRunner()));
    QCOMPARE(f.wallet.addressCalls(Method::Set), sets);

    // By the button: the label, and then the address.
    row = Delegate(list, f.adapter.sending()->rowOf(Address(1)));
    QVERIFY(row);
    QVERIFY(Click(Child(row, "editButton")));
    QVERIFY(f.opened(dialog));
    QCOMPARE(Text(address), Address(1));
    label->setProperty("text", QStringLiteral("first"));
    QVERIFY(Click(ok));
    QVERIFY(f.closed(dialog));
    QVERIFY(f.wallet.booked(Std(1)) == std::optional<std::string>("first"));

    QVERIFY(Listed(list, *f.adapter.sending(), Address(1)));
    row = Delegate(list, f.adapter.sending()->rowOf(Address(1)));
    QVERIFY(row);
    QVERIFY(Click(Child(row, "editButton")));
    QVERIFY(f.opened(dialog));
    address->setProperty("text", Address(3));
    QVERIFY(Click(ok));
    QVERIFY(f.closed(dialog));
    QVERIFY(f.wallet.book() == (AddressFakeWallet::Book{{Std(2), "two"}, {Std(3), "first"}}));
    QVERIFY(qml_test::PumpUntil([&] { return f.adapter.sending()->rowOf(Address(1)) < 0; }, qml_test::WAIT_BOUND));
    QVERIFY(Listed(list, *f.adapter.sending(), Address(3)));

    // The next new entry starts empty.
    QVERIFY(Click(f.item("addAddressButton")));
    QVERIFY(f.opened(dialog));
    QCOMPARE(Text(label), QString());
    QCOMPARE(Text(address), QString());
    QVERIFY(Click(Child(dialog, "cancelButton")));
    QVERIFY(f.closed(dialog));

    // Copy.
    row = Delegate(list, f.adapter.sending()->rowOf(Address(3)));
    QVERIFY(row);
    QVERIFY(Click(Child(row, "copyButton")));
    QCOMPARE(f.clipboard.text(), Address(3));

    // Delete.
    list->setProperty("currentIndex", f.adapter.sending()->rowOf(Address(2)));
    QObject* remove = f.item("removeAddressButton");
    QVERIFY(Enabled(remove));
    QVERIFY(Click(remove));
    QObject* prompt = f.item("deletePrompt");
    QVERIFY(f.opened(prompt));
    QVERIFY(Click(Child(prompt, "promptYes")));
    QVERIFY(qml_test::PumpUntil([&] { return list->property("count").toInt() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(f.wallet.book() == (AddressFakeWallet::Book{{Std(3), "first"}}));
}

void QmlAddressBookQmlTests::contextMenu()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::contextMenu");
    for (const char* page : {"ReceiveView", "FavoritesView"}) {
        const bool receiving = std::string(page) == "ReceiveView";
        PageFixture f(page, [receiving](AddressFakeWallet& wallet) {
            wallet.fill(Std(1), "", receiving);
            wallet.fill(Std(2), "two", receiving);
        });
        QVERIFY2(f.window, qPrintable(f.errors));
        QVERIFY(f.shown());
        QObject* list = f.item(receiving ? "receiveList" : "favouritesList");
        QObject* menu = f.item("addressMenu");
        QVERIFY(list);
        QVERIFY(menu);
        const AddressListModel& model = receiving ? *f.adapter.receiving() : *f.adapter.sending();
        const int unlabelled = model.rowOf(Address(1));
        QQuickItem* other = Delegate(list, 1 - unlabelled);
        QVERIFY(other);
        QVERIFY(MouseClick(other));
        QCOMPARE(list->property("currentIndex").toInt(), 1 - unlabelled);
        QVERIFY2(!Visible(menu), "a left click opened the menu");
        QQuickItem* row = Delegate(list, unlabelled);
        QVERIFY(row);
        QCOMPARE(Text(Child(row, "labelText")), QStringLiteral("(no label)"));
        QVERIFY(MouseClick(row, Qt::RightButton));
        QVERIFY(f.opened(menu));
        QCOMPARE(list->property("currentIndex").toInt(), unlabelled);
        QVERIFY(Visible(Child(menu, "menuCopyAddress")));
        QVERIFY(Visible(Child(menu, "menuCopyLabel")));
        QVERIFY(Visible(Child(menu, "menuEdit")));
        QObject* remove = Child(menu, "menuDelete");
        QVERIFY(remove);
        if (receiving) {
            QVERIFY2(!Visible(remove), "a receiving address can be deleted");
            QCOMPARE(remove->property("height").toReal(), 0.0);
        } else {
            QVERIFY(Visible(remove));
            QVERIFY(Enabled(remove));
            QVERIFY(remove->property("height").toReal() > 0.0);
        }
        QCOMPARE(Text(Child(menu, "menuCopyAddress")), QStringLiteral("Copy"));
        QCOMPARE(Text(Child(menu, "menuCopyLabel")), QStringLiteral("Copy Label"));
        QCOMPARE(Text(Child(menu, "menuEdit")), QStringLiteral("Edit"));
        QCOMPARE(Text(remove), QStringLiteral("Delete"));
        // As a translation can have it.
        QVariant plain;
        QVERIFY(QMetaObject::invokeMethod(menu, "mnemonicFree", Q_RETURN_ARG(QVariant, plain),
                                          Q_ARG(QVariant, QVariant(QStringLiteral("Copy (&C)")))));
        QCOMPARE(plain.toString(), QStringLiteral("Copy"));

        f.clipboard.setText(QStringLiteral("before"));
        QVERIFY(Trigger(Child(menu, "menuCopyLabel")));
        QCOMPARE(f.clipboard.text(), QString());
        QVERIFY(Trigger(Child(menu, "menuCopyAddress")));
        QCOMPARE(f.clipboard.text(), Address(1));
        QVERIFY(Trigger(Child(menu, "menuEdit")));
        QObject* dialog = f.item("editAddressDialog");
        QVERIFY(f.opened(dialog));
        QCOMPARE(Text(Child(dialog, "addressField")), Address(1));
        QCOMPARE(Enabled(Child(dialog, "addressField")), !receiving);
        QCOMPARE(dialog->property("title").toString(),
                 receiving ? QStringLiteral("Edit receiving address") : QStringLiteral("Edit sending address"));
        QVERIFY(Click(Child(dialog, "cancelButton")));
        QVERIFY(f.closed(dialog));

        list->setProperty("currentIndex", 1 - unlabelled);
        QVERIFY(Trigger(Child(menu, "menuCopyLabel")));
        QCOMPARE(f.clipboard.text(), QStringLiteral("two"));
    }
}

void QmlAddressBookQmlTests::headerSorts()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::headerSorts");
    for (const char* page : {"ReceiveView", "FavoritesView"}) {
        const bool receiving = std::string(page) == "ReceiveView";
        PageFixture f(page, [receiving](AddressFakeWallet& wallet) {
            wallet.fill(Std(1), "b", receiving);
            wallet.fill(Std(2), "c", receiving);
            wallet.fill(Std(3), "a", receiving);
        });
        QVERIFY2(f.window, qPrintable(f.errors));
        QVERIFY(f.shown());
        const AddressListModel& list = receiving ? *f.adapter.receiving() : *f.adapter.sending();
        const std::vector<QQuickItem*> cells = HeaderCells(f.page());
        QCOMPARE(cells.size(), std::size_t(2));
        QVERIFY(Active(cells[0]));
        QVERIFY2(Ascending(cells[0]), "the first arrow does not show the order");
        QCOMPARE(Labels(list), (QStringList{QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c")}));

        const QStringList addresses{Address(1), Address(2), Address(3)};
        QVERIFY(MouseClick(cells[1]));
        QVERIFY(qml_test::PumpUntil([&] { return Active(cells[1]); }, qml_test::WAIT_BOUND));
        const bool first = Ascending(cells[1]);
        // The header itself keeps the direction it shows.
        QQuickItem* header = cells[1]->parentItem() ? cells[1]->parentItem()->parentItem() : nullptr;
        QVERIFY(header);
        const QVariant direction = header->property("currentAscending");
        QVERIFY(direction.isValid());
        QCOMPARE(direction.toBool(), first);
        QCOMPARE(Addresses(list), Sorted(addresses, first));
        QVERIFY(MouseClick(cells[1]));
        QVERIFY(qml_test::PumpUntil([&] { return Ascending(cells[1]) != first; }, qml_test::WAIT_BOUND));
        QCOMPARE(Addresses(list), Sorted(addresses, !first));

        // A sort that was not made by a click: the arrow moves, and nothing
        // is sorted.
        const int sorted_index = header->metaObject()->indexOfSignal("columnSortOrderChanged(int,bool)");
        QVERIFY(sorted_index >= 0);
        QSignalSpy sorts(header, header->metaObject()->method(sorted_index));
        QVERIFY(sorts.isValid());
        QVERIFY(Ascending(cells[0]));
        QVERIFY(QMetaObject::invokeMethod(header, "restoreSort", Q_ARG(QVariant, 0), Q_ARG(QVariant, false)));
        QVERIFY(Active(cells[0]) && !Active(cells[1]));
        QVERIFY2(!Ascending(cells[0]), "the arrow does not show the restored order");
        QCOMPARE(header->property("currentAscending").toBool(), false);
        QCOMPARE(sorts.count(), 0);
        QCOMPARE(Addresses(list), Sorted(addresses, !first));
    }
}

void QmlAddressBookQmlTests::newRowSelected()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::newRowSelected");
    for (const char* page : {"ReceiveView", "FavoritesView"}) {
        const bool receiving = std::string(page) == "ReceiveView";
        PageFixture f(page, [receiving](AddressFakeWallet& wallet) {
            wallet.fill(Std(1), "a", receiving);
            wallet.fill(Std(2), "m", receiving);
            wallet.fill(Std(3), "z", receiving);
            wallet.addKey(Std(4));
            wallet.addKey(Std(5));
            wallet.addKey(Std(6));
        });
        QVERIFY2(f.window, qPrintable(f.errors));
        QVERIFY(f.shown());
        QVERIFY(f.activate());
        QObject* list = f.item(receiving ? "receiveList" : "favouritesList");
        QObject* dialog = f.item("editAddressDialog");
        const AddressListModel& model = receiving ? *f.adapter.receiving() : *f.adapter.sending();
        QVERIFY(list);
        QVERIFY(dialog);
        QObject* label = Child(dialog, "labelField");
        QObject* address = Child(dialog, "addressField");
        QObject* ok = Child(dialog, "okButton");
        QVERIFY(label);
        QVERIFY(address);

        // The notification comes before the answer. Return sends the last
        // field, and moves on from the one before it.
        QVERIFY(Click(f.item("addAddressButton")));
        QVERIFY(f.opened(dialog));
        QCOMPARE(dialog->property("title").toString(),
                 receiving ? QStringLiteral("New receiving address") : QStringLiteral("New sending address"));
        QVERIFY(qml_test::PumpUntil([&] { return HasFocus(label); }, qml_test::WAIT_BOUND));
        label->setProperty("text", QStringLiteral("n"));
        QQuickWindow* window = qobject_cast<QQuickWindow*>(f.window.get());
        QTest::keyClick(window, Qt::Key_Return);
        if (!receiving) {
            QVERIFY(HasFocus(address));
            QVERIFY(Visible(dialog));
            address->setProperty("text", Address(4));
            QTest::keyClick(window, Qt::Key_Return);
        }
        QVERIFY2(f.closed(dialog), "Return did not send the entry");
        QVERIFY2(qml_test::PumpUntil([&] { return CurrentAddress(list, model) == Address(4); }, qml_test::WAIT_BOUND),
                 qPrintable(CurrentAddress(list, model)));

        // The notification comes after it.
        f.wallet.holdNotifications();
        QVERIFY(Click(f.item("addAddressButton")));
        QVERIFY(f.opened(dialog));
        label->setProperty("text", QStringLiteral("b"));
        address->setProperty("text", Address(5));
        QVERIFY(Click(ok));
        QVERIFY(f.ended(2));
        QVERIFY(f.closed(dialog));
        QCOMPARE(model.rowOf(Address(5)), -1);
        QCOMPARE(CurrentAddress(list, model), Address(4));
        f.wallet.releaseNotifications();
        QVERIFY2(qml_test::PumpUntil([&] { return CurrentAddress(list, model) == Address(5); }, qml_test::WAIT_BOUND),
                 qPrintable(CurrentAddress(list, model)));

        // Once selected, it is not selected again when another entry comes.
        list->setProperty("currentIndex", 0);
        QCOMPARE(CurrentAddress(list, model), Address(1));
        if (receiving) f.wallet.addUnbooked(Std(7));
        f.wallet.setAddressBook(Std(7), "x");
        QVERIFY(Listed(list, model, Address(7)));
        qml_test::PumpFor(50ms);
        QCOMPARE(CurrentAddress(list, model), Address(1));

        // A row clicked while the new entry is on its way stays the current
        // one.
        f.wallet.holdNotifications();
        QVERIFY(Click(f.item("addAddressButton")));
        QVERIFY(f.opened(dialog));
        label->setProperty("text", QStringLiteral("y"));
        address->setProperty("text", Address(6));
        QVERIFY(Click(ok));
        QVERIFY(f.ended(3));
        QVERIFY(f.closed(dialog));
        QQuickItem* row = Delegate(list, model.rowOf(Address(2)));
        QVERIFY(row);
        QVERIFY(MouseClick(row));
        QCOMPARE(CurrentAddress(list, model), Address(2));
        f.wallet.releaseNotifications();
        QVERIFY(Listed(list, model, Address(6)));
        qml_test::PumpFor(50ms);
        QCOMPARE(CurrentAddress(list, model), Address(2));

        // Where the address cannot be changed, Return in the label sends the
        // entry. A new one does not start with the label edited last.
        if (!receiving) continue;
        QVERIFY(Click(Child(CurrentItem(list), "editButton")));
        QVERIFY(f.opened(dialog));
        QCOMPARE(Text(label), QStringLiteral("m"));
        QVERIFY(qml_test::PumpUntil([&] { return HasFocus(label); }, qml_test::WAIT_BOUND));
        label->setProperty("text", QStringLiteral("mm"));
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY2(f.closed(dialog), "Return did not send the label");
        QVERIFY(f.wallet.booked(Std(2)) == std::optional<std::string>("mm"));
        for (const char* add : {"addAddressButton", "addExistingButton"}) {
            QVERIFY2(Click(Child(CurrentItem(list), "editButton")), add);
            QVERIFY2(f.opened(dialog), add);
            QVERIFY2(Text(label).startsWith(QStringLiteral("m")), add);
            QVERIFY2(Click(Child(dialog, "cancelButton")), add);
            QVERIFY2(f.closed(dialog), add);
            QVERIFY2(Click(f.item(add)), add);
            QVERIFY2(f.opened(dialog), add);
            QCOMPARE(Text(label), QString());
            QVERIFY2(Click(Child(dialog, "cancelButton")), add);
            QVERIFY2(f.closed(dialog), add);
        }
    }

    // Below the last row on show, it is scrolled into sight at once. Without
    // that the view would glide there, which takes it seconds.
    for (const char* page : {"ReceiveView", "FavoritesView"}) {
        const bool receiving = std::string(page) == "ReceiveView";
        PageFixture f(page, [receiving](AddressFakeWallet& wallet) {
            for (unsigned char b = 1; b <= 120; ++b) wallet.fill(Std(b), "a", receiving);
            wallet.addKey(Std(200));
        });
        QVERIFY2(f.window, qPrintable(f.errors));
        QVERIFY(f.shown());
        QObject* list = f.item(receiving ? "receiveList" : "favouritesList");
        QObject* dialog = f.item("editAddressDialog");
        const AddressListModel& model = receiving ? *f.adapter.receiving() : *f.adapter.sending();
        QVERIFY(list);
        QVERIFY(dialog);
        QVERIFY(Click(f.item("addAddressButton")));
        QVERIFY(f.opened(dialog));
        Child(dialog, "labelField")->setProperty("text", QStringLiteral("z"));
        Child(dialog, "addressField")->setProperty("text", Address(200));
        QVERIFY(Click(Child(dialog, "okButton")));
        QVERIFY2(qml_test::PumpUntil([&] { return CurrentAddress(list, model) == Address(200); }, qml_test::WAIT_BOUND), page);
        QCOMPARE(model.rowOf(Address(200)), 120);
        QVERIFY2(CurrentRowInSight(list), page);
    }
}

void QmlAddressBookQmlTests::relabelledRowStaysSelected_data()
{
    QTest::addColumn<QByteArray>("page");
    QTest::addColumn<bool>("late");
    QTest::newRow("receive, notification first") << QByteArray("ReceiveView") << false;
    QTest::newRow("receive, answer first") << QByteArray("ReceiveView") << true;
    QTest::newRow("favourites, notification first") << QByteArray("FavoritesView") << false;
    QTest::newRow("favourites, answer first") << QByteArray("FavoritesView") << true;
}

void QmlAddressBookQmlTests::relabelledRowStaysSelected()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::relabelledRowStaysSelected");
    QFETCH(QByteArray, page);
    QFETCH(bool, late);
    const bool receiving = page == "ReceiveView";
    PageFixture f(page.constData(), [receiving](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "a", receiving);
        wallet.fill(Std(2), "b", receiving);
        wallet.fill(Std(3), "c", receiving);
    });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QObject* list = f.item(receiving ? "receiveList" : "favouritesList");
    QObject* dialog = f.item("editAddressDialog");
    const AddressListModel& model = receiving ? *f.adapter.receiving() : *f.adapter.sending();
    QVERIFY(list);
    QVERIFY(dialog);

    // The new label moves the entry from the first row to the last.
    QQuickItem* row = Delegate(list, 0);
    QVERIFY(row);
    QVERIFY(MouseClick(row, Qt::LeftButton, true));
    QVERIFY(f.opened(dialog));
    QCOMPARE(CurrentAddress(list, model), Address(1));
    if (late) f.wallet.holdNotifications();
    Child(dialog, "labelField")->setProperty("text", QStringLiteral("zz"));
    QVERIFY(Click(Child(dialog, "okButton")));
    QVERIFY(f.ended(1));
    QVERIFY(f.closed(dialog));
    if (late) {
        QCOMPARE(model.rowOf(Address(1)), 0);
        // With the entry's menu open.
        QVERIFY(MouseClick(Delegate(list, 0), Qt::RightButton));
        QVERIFY(f.opened(f.item("addressMenu")));
        f.wallet.releaseNotifications();
    }
    QVERIFY(qml_test::PumpUntil([&] { return model.rowOf(Address(1)) == 2; }, qml_test::WAIT_BOUND));
    QVERIFY2(StaysSelected(list, model, Address(1)), qPrintable(CurrentAddress(list, model)));
    if (late) {
        QObject* menu = f.item("addressMenu");
        QVERIFY(Trigger(Child(menu, "menuCopyAddress")));
        QCOMPARE(f.clipboard.text(), Address(1));
        f.clipboard.setText(QString());
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
        QVERIFY(f.closed(menu));
    }
    CheckActions(f, list, Address(1), QStringLiteral("zz"));
}

void QmlAddressBookQmlTests::headerKeepsTheSelection_data()
{
    QTest::addColumn<QByteArray>("page");
    QTest::newRow("receive") << QByteArray("ReceiveView");
    QTest::newRow("favourites") << QByteArray("FavoritesView");
}

void QmlAddressBookQmlTests::headerKeepsTheSelection()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::headerKeepsTheSelection");
    QFETCH(QByteArray, page);
    const bool receiving = page == "ReceiveView";
    // By label the entry of the first address is the second. The first by label
    // is in the middle by address.
    PageFixture f(page.constData(), [receiving](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "b", receiving);
        wallet.fill(Std(2), "a", receiving);
        wallet.fill(Std(3), "c", receiving);
    });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QObject* list = f.item(receiving ? "receiveList" : "favouritesList");
    const AddressListModel& model = receiving ? *f.adapter.receiving() : *f.adapter.sending();
    QVERIFY(list);
    const std::vector<QQuickItem*> cells = HeaderCells(f.page());
    QCOMPARE(cells.size(), std::size_t(2));

    const int before = model.rowOf(Address(1));
    QCOMPARE(before, 1);
    QQuickItem* row = Delegate(list, before);
    QVERIFY(row);
    QVERIFY(MouseClick(row));
    QCOMPARE(CurrentAddress(list, model), Address(1));

    // By address it is the first or the last.
    QVERIFY(MouseClick(cells[1]));
    QVERIFY(qml_test::PumpUntil([&] { return model.rowOf(Address(1)) != before; }, qml_test::WAIT_BOUND));
    QVERIFY2(StaysSelected(list, model, Address(1)), qPrintable(CurrentAddress(list, model)));
    CheckActions(f, list, Address(1), QStringLiteral("b"));
    if (QTest::currentTestFailed()) return;

    // The list outlives the page: a new one is sorted by label again, with its
    // first entry selected.
    QVERIFY(f.closePage());
    QVERIFY(f.openPage());
    list = f.item(receiving ? "receiveList" : "favouritesList");
    QVERIFY(list);
    QCOMPARE(model.rowOf(Address(2)), 0);
    QVERIFY2(StaysSelected(list, model, Address(2)), qPrintable(CurrentAddress(list, model)));
}

void QmlAddressBookQmlTests::lateAnswerIgnored()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::lateAnswerIgnored");
    PageFixture f("ReceiveView", [](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "a", true);
        wallet.fill(Std(2), "b", true);
    });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QObject* list = f.item("receiveList");
    QObject* dialog = f.item("editAddressDialog");
    QQuickItem* first = Delegate(list, 0);
    QQuickItem* second = Delegate(list, 1);
    QVERIFY(first);
    QVERIFY(second);
    QVERIFY(dialog);
    QObject* label = Child(dialog, "labelField");
    QObject* ok = Child(dialog, "okButton");
    f.wallet.m_set_latch = &f.latch;

    // The label keeps the entry in its place, so the second row stays the
    // second.
    QVERIFY(MouseClick(first, Qt::LeftButton, true));
    QVERIFY(f.opened(dialog));
    label->setProperty("text", QStringLiteral("aa"));
    QVERIFY(Click(ok));
    QVERIFY(qml_test::PumpUntil([&] { return f.wallet.addressCalls(Method::Set) == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(Click(Child(dialog, "cancelButton")));
    QVERIFY(f.closed(dialog));

    QVERIFY(Click(Child(second, "editButton")));
    QVERIFY(f.opened(dialog));
    QCOMPARE(Text(label), QStringLiteral("b"));
    QVERIFY2(!Enabled(ok), "a second change can be sent while the first runs");
    label->setProperty("text", QStringLiteral("typed"));

    f.latch.open = true;
    QVERIFY(f.ended(1));
    QVERIFY(qml_test::PumpUntil([&] { return Enabled(ok) || !Visible(dialog); }, qml_test::WAIT_BOUND));
    QVERIFY2(Visible(dialog), "the first answer closed the second dialog");
    QCOMPARE(Text(label), QStringLiteral("typed"));
    QCOMPARE(Text(Child(dialog, "addressField")), Address(2));
    QVERIFY(!Visible(Child(dialog, "addressError")));
    // The change that was sent went on.
    QVERIFY(f.wallet.booked(Std(1)) == std::optional<std::string>("aa"));
}

void QmlAddressBookQmlTests::failureAfterThePageWent()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::failureAfterThePageWent");
    PageFixture f("FavoritesView", [](AddressFakeWallet& wallet) { wallet.fill(Std(1), "one", false); });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QObject* prompt = Child(f.window.get(), "resultPrompt");
    QVERIFY(prompt);
    QObject* dialog = f.item("editAddressDialog");
    QVERIFY(Click(f.item("addAddressButton")));
    QVERIFY(f.opened(dialog));
    Child(dialog, "labelField")->setProperty("text", QStringLiteral("again"));
    Child(dialog, "addressField")->setProperty("text", Address(1));
    QVERIFY(f.holdLane());
    QVERIFY(Click(Child(dialog, "okButton")));
    QVERIFY(f.adapter.busy());

    QVERIFY(f.closePage());
    QCOMPARE(f.finished.count(), 0);
    QVERIFY(!Visible(prompt));
    f.latch.open = true;
    QVERIFY(f.ended(1));
    QVERIFY2(f.opened(prompt), "the failure is not shown");
    QCOMPARE(prompt->property("title").toString(), QStringLiteral("Address Book"));
    QCOMPARE(Text(Child(prompt, "promptText")), DuplicateText(Address(1)));
}

void QmlAddressBookQmlTests::pageReopensUnfiltered()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::pageReopensUnfiltered");
    struct Page {
        const char* type;
        const char* search;
        const char* count;
        const char* view;
    };
    for (const Page& page : {Page{"ReceiveView", "receiveSearch", "receiveCount", "receiveList"},
                             Page{"FavoritesView", "favouritesSearch", "favouritesCount", "favouritesList"}}) {
        const bool receiving = std::string(page.type) == "ReceiveView";
        // By address in descending order the labels are not in ascending
        // order.
        const QStringList descending = Sorted({Address(1), Address(2), Address(3)}, false);
        PageFixture f(page.type, [&descending, receiving](AddressFakeWallet& wallet) {
            wallet.fill(descending.at(0).toStdString(), "c", receiving);
            wallet.fill(descending.at(1).toStdString(), "a", receiving);
            wallet.fill(descending.at(2).toStdString(), "b", receiving);
        });
        QVERIFY2(f.window, qPrintable(f.errors));
        QVERIFY(f.shown());
        const AddressListModel& list = receiving ? *f.adapter.receiving() : *f.adapter.sending();
        std::vector<QQuickItem*> cells = HeaderCells(f.page());
        QCOMPARE(cells.size(), std::size_t(2));
        QVERIFY(MouseClick(cells[1]));
        QVERIFY(qml_test::PumpUntil([&] { return Active(cells[1]); }, qml_test::WAIT_BOUND));
        if (Ascending(cells[1])) {
            QVERIFY(MouseClick(cells[1]));
            QVERIFY(qml_test::PumpUntil([&] { return !Ascending(cells[1]); }, qml_test::WAIT_BOUND));
        }
        QCOMPARE(Addresses(list), descending);
        QObject* search = f.item(page.search);
        QVERIFY(search);
        QVERIFY(search->setProperty("text", descending.at(0)));
        QCOMPARE(list.count(), 1);

        QVERIFY(f.closePage());
        QVERIFY(f.openPage());
        QCOMPARE(Text(f.item(page.search)), QString());
        QCOMPARE(list.count(), 3);
        QCOMPARE(Text(f.item(page.count)), QStringLiteral("3"));
        QCOMPARE(Labels(list), (QStringList{QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c")}));
        cells = HeaderCells(f.page());
        QCOMPARE(cells.size(), std::size_t(2));
        QVERIFY(Active(cells[0]));
        QVERIFY(Ascending(cells[0]));
        // The first by label, which was not the first before.
        QObject* view = f.item(page.view);
        QVERIFY(view);
        QVERIFY2(StaysSelected(view, list, descending.at(1)), qPrintable(CurrentAddress(view, list)));

        // A search that finds nothing leaves no entry selected, also when the
        // list is sorted meanwhile. Cleared, it leaves the first one selected.
        search = f.item(page.search);
        QVERIFY(search);
        QVERIFY(search->setProperty("text", QStringLiteral("no such entry")));
        QCOMPARE(list.count(), 0);
        QVERIFY(qml_test::PumpUntil([&] { return !CurrentItem(view); }, qml_test::WAIT_BOUND));
        QVERIFY(MouseClick(cells[1]));
        QVERIFY(qml_test::PumpUntil([&] { return Active(cells[1]); }, qml_test::WAIT_BOUND));
        QVERIFY(!CurrentItem(view));
        QVERIFY(search->setProperty("text", QString()));
        QCOMPARE(list.count(), 3);
        QVERIFY2(StaysSelected(view, list, Addresses(list).at(0)), qPrintable(CurrentAddress(view, list)));

        // A page closed with such a search opens with its first entry too.
        QVERIFY(search->setProperty("text", QStringLiteral("no such entry")));
        QCOMPARE(list.count(), 0);
        QVERIFY(f.closePage());
        QVERIFY(f.openPage());
        view = f.item(page.view);
        QVERIFY(view);
        QCOMPARE(list.count(), 3);
        QVERIFY2(StaysSelected(view, list, descending.at(1)), qPrintable(CurrentAddress(view, list)));
    }
}

// A page opened with an empty book selects the first entry that arrives.
void QmlAddressBookQmlTests::firstEntryIsSelected()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::firstEntryIsSelected");
    for (const char* page : {"ReceiveView", "FavoritesView"}) {
        const bool receiving = std::string(page) == "ReceiveView";
        PageFixture f(page, [](AddressFakeWallet&) {});
        QVERIFY2(f.window, qPrintable(f.errors));
        QVERIFY(f.shown());
        const AddressListModel& list = receiving ? *f.adapter.receiving() : *f.adapter.sending();
        QObject* view = f.item(receiving ? "receiveList" : "favouritesList");
        QVERIFY(view);
        QCOMPARE(list.count(), 0);
        QVERIFY(!CurrentItem(view));
        if (receiving) f.wallet.addUnbooked(Std(1));
        f.wallet.setAddressBook(Std(1), "a");
        QVERIFY(Listed(view, list, Address(1)));
        QVERIFY2(StaysSelected(view, list, Address(1)), qPrintable(CurrentAddress(view, list)));
    }
}

void QmlAddressBookQmlTests::deleteAsksFirst()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::deleteAsksFirst");
    PageFixture f("FavoritesView", [](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "one", false);
        wallet.fill(Std(2), "two", false);
    });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QObject* list = f.item("favouritesList");
    QObject* prompt = f.item("deletePrompt");
    QVERIFY(list);
    QVERIFY(prompt);

    // The button, answered with Cancel.
    list->setProperty("currentIndex", 0);
    QVERIFY(Click(f.item("removeAddressButton")));
    QVERIFY(f.opened(prompt));
    QCOMPARE(prompt->property("title").toString(), QStringLiteral("Delete favourite"));
    QCOMPARE(Text(Child(prompt, "promptText")), QStringLiteral("Delete \"one\" from your favourites?"));
    QVERIFY(Click(Child(prompt, "promptNo")));
    QVERIFY(f.closed(prompt));
    QVERIFY(SerialProbe(f.fe.callRunner()));
    QCOMPARE(f.wallet.addressCalls(Method::Delete), 0);

    // The menu entry, answered with Yes after another row became current.
    QQuickItem* row = Delegate(list, 0);
    QVERIFY(row);
    QVERIFY(MouseClick(row, Qt::RightButton));
    QObject* menu = f.item("addressMenu");
    QVERIFY(f.opened(menu));
    QVERIFY(Trigger(Child(menu, "menuDelete")));
    QVERIFY(f.opened(prompt));
    list->setProperty("currentIndex", 1);
    QVERIFY(Click(Child(prompt, "promptYes")));
    QVERIFY(f.ended(1));
    QCOMPARE(f.wallet.addressCalls(Method::Delete), 1);
    QVERIFY2(f.wallet.book() == (AddressFakeWallet::Book{{Std(2), "two"}}), "the wrong entry was deleted");

    // Not offered while another change runs, since it would be refused.
    QObject* remove = f.item("removeAddressButton");
    QObject* menu_remove = Child(menu, "menuDelete");
    QVERIFY(menu_remove);
    QVERIFY(qml_test::PumpUntil([&] { return Enabled(remove); }, qml_test::WAIT_BOUND));
    QVERIFY(f.holdLane());
    QVERIFY(f.adapter.requestNewSending(QString(), Address(3)) != 0);
    QVERIFY(!Enabled(remove));
    QVERIFY(!Enabled(menu_remove));
    f.latch.open = true;
    QVERIFY(f.ended(2));
    QVERIFY(Enabled(remove));

    // An entry without a label is named by its address.
    const AddressListModel& model = *f.adapter.sending();
    QVERIFY(Listed(list, model, Address(3)));
    list->setProperty("currentIndex", model.rowOf(Address(3)));
    QVERIFY(Click(remove));
    QVERIFY(f.opened(prompt));
    QCOMPARE(Text(Child(prompt, "promptText")), QStringLiteral("Delete \"%1\" from your favourites?").arg(Address(3)));
    QVERIFY(Click(Child(prompt, "promptNo")));
    QVERIFY(f.closed(prompt));

    // Nothing to delete.
    f.wallet.delAddressBook(Std(2));
    f.wallet.delAddressBook(Std(3));
    QVERIFY(qml_test::PumpUntil([&] { return model.count() == 0 && !CurrentItem(list); }, qml_test::WAIT_BOUND));
    QVERIFY(!Enabled(remove));
}

void QmlAddressBookQmlTests::pickerFillsTheRow()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::pickerFillsTheRow");
    PageFixture f("SendView", [](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "Alice", false);
        wallet.fill(Std(2), "Bob", false);
        wallet.fill(Std(3), "mine", true);
    });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QVERIFY(f.activate());
    QVERIFY(f.fe.provider().sendAdapter().addRecipient());
    QObject* rows = f.item("recipientList");
    QQuickItem* row0 = Delegate(rows, 0);
    QQuickItem* row1 = Delegate(rows, 1);
    QVERIFY(row0);
    QVERIFY(row1);
    QObject* recipient0 = Child(row0, "recipientField");
    QObject* recipient1 = Child(row1, "recipientField");
    QObject* amount0 = Child(row0, "amountField");
    QObject* amount1 = Child(row1, "amountField");
    QVERIFY(recipient0);
    QVERIFY(recipient1);
    QVERIFY(amount0);
    QVERIFY(amount1);
    QObject* picker = f.item("addressPicker");
    QObject* list = Child(picker, "pickerList");
    QObject* ok = Child(picker, "pickerOk");
    QVERIFY(list);
    QVERIFY(ok);

    // From the second row, with OK.
    QVERIFY(Click(Child(row1, "recipientPicker")));
    QVERIFY(f.opened(picker));
    QCOMPARE(list->property("count").toInt(), 2);
    QVERIFY2(!Enabled(ok), "OK can be used with nothing selected");
    QQuickItem* entry = Delegate(list, 0);
    QVERIFY(entry);
    QQuickItem* neighbour = Delegate(list, 1);
    QVERIFY(neighbour);
    QVERIFY(MouseClick(entry));
    QVERIFY(Enabled(ok));
    QVERIFY(entry->property("selected").toBool());
    QVERIFY(!neighbour->property("selected").toBool());
    QVERIFY(Visible(picker));
    QCOMPARE(Text(recipient1), QString());
    QVERIFY(Click(ok));
    QVERIFY(f.closed(picker));
    QCOMPARE(Text(recipient1), Address(1));
    QCOMPARE(Text(recipient0), QString());
    QVERIFY2(qml_test::PumpUntil([&] { return HasFocus(amount1); }, qml_test::WAIT_BOUND), "the amount does not have the focus");

    // From the first row, with a double click.
    QVERIFY(Click(Child(row0, "recipientPicker")));
    QVERIFY(f.opened(picker));
    entry = Delegate(list, 1);
    QVERIFY(entry);
    QVERIFY(MouseClick(entry, Qt::LeftButton, true));
    QVERIFY(f.closed(picker));
    QCOMPARE(Text(recipient0), Address(2));
    QCOMPARE(Text(recipient1), Address(1));
    QVERIFY(qml_test::PumpUntil([&] { return HasFocus(amount0); }, qml_test::WAIT_BOUND));

    // With the keyboard alone: type a search, move to the entry, Return.
    QObject* search = Child(picker, "pickerSearch");
    QVERIFY(search);
    QVERIFY(Click(Child(row1, "recipientPicker")));
    QVERIFY(f.opened(picker));
    QVERIFY(qml_test::PumpUntil([&] { return HasFocus(search); }, qml_test::WAIT_BOUND));
    QQuickWindow* window = qobject_cast<QQuickWindow*>(f.window.get());
    for (const char key : {'b', 'o', 'b'}) QTest::keyClick(window, key);
    QCOMPARE(Text(search), QStringLiteral("bob"));
    QCOMPARE(Addresses(*f.adapter.picker()), QStringList{Address(2)});
    QTest::keyClick(window, Qt::Key_Return);
    QVERIFY2(Visible(picker), "Return closed the picker with nothing selected");
    QTest::keyClick(window, Qt::Key_Down);
    QVERIFY(Enabled(ok));
    QTest::keyClick(window, Qt::Key_Return);
    QVERIFY(f.closed(picker));
    QCOMPARE(Text(recipient1), Address(2));
    QVERIFY(qml_test::PumpUntil([&] { return HasFocus(amount1); }, qml_test::WAIT_BOUND));

    // Up moves back, and the keypad's Enter picks too.
    QVERIFY(Click(Child(row1, "recipientPicker")));
    QVERIFY(f.opened(picker));
    QVERIFY(qml_test::PumpUntil([&] { return HasFocus(search); }, qml_test::WAIT_BOUND));
    for (const Qt::Key key : {Qt::Key_Down, Qt::Key_Down, Qt::Key_Up, Qt::Key_Enter}) QTest::keyClick(window, key);
    QVERIFY(f.closed(picker));
    QCOMPARE(Text(recipient1), Address(1));

    // Escape picks nothing.
    QVERIFY(Click(Child(row0, "recipientPicker")));
    QVERIFY(f.opened(picker));
    entry = Delegate(list, 0);
    QVERIFY(entry);
    QVERIFY(MouseClick(entry));
    QVERIFY(Enabled(ok));
    QTest::keyClick(window, Qt::Key_Escape);
    QVERIFY(f.closed(picker));
    QCOMPARE(Text(recipient0), Address(2));

    // Nor does Cancel.
    QVERIFY(Click(Child(row0, "recipientPicker")));
    QVERIFY(f.opened(picker));
    entry = Delegate(list, 0);
    QVERIFY(entry);
    QVERIFY(MouseClick(entry));
    QVERIFY(Enabled(ok));
    QVERIFY(Click(Child(picker, "pickerCancel")));
    QVERIFY(f.closed(picker));
    QCOMPARE(Text(recipient0), Address(2));
}

void QmlAddressBookQmlTests::pickerSearchIsItsOwn()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::pickerSearchIsItsOwn");
    PageFixture f("SendView", [](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "Alice", false);
        wallet.fill(Std(2), "Bob", false);
    });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QQuickItem* row = Delegate(f.item("recipientList"), 0);
    QVERIFY(row);
    QObject* open = Child(row, "recipientPicker");
    QObject* picker = f.item("addressPicker");
    QObject* list = Child(picker, "pickerList");
    QObject* search = Child(picker, "pickerSearch");
    QObject* ok = Child(picker, "pickerOk");
    QVERIFY(list);
    QVERIFY(search);
    QVERIFY(ok);

    QVERIFY(Click(open));
    QVERIFY(f.opened(picker));
    QCOMPARE(picker->property("title").toString(), QStringLiteral("Address Book"));
    QVERIFY2(picker->property("modal").toBool(), "the page behind the picker can be used");
    QVERIFY2(OpenAfterClickOutside(f, picker), "a click outside closed the picker");
    QQuickItem* entry = Delegate(list, 0);
    QVERIFY(entry);
    QVERIFY(MouseClick(entry));
    QVERIFY(Enabled(ok));

    // The favourites page shows this list's count.
    QVERIFY(search->setProperty("text", QStringLiteral("alice")));
    QCOMPARE(f.adapter.sending()->count(), 2);
    QCOMPARE(list->property("count").toInt(), 1);
    // The selected entry is still listed; the next search hides it, and
    // nothing takes its place.
    QVERIFY(Enabled(ok));
    QVERIFY(search->setProperty("text", QStringLiteral("bob")));
    QCOMPARE(list->property("count").toInt(), 1);
    QVERIFY2(!Enabled(ok), "an entry nobody selected can be picked");
    // Listed again, it is not selected again.
    QVERIFY(search->setProperty("text", QString()));
    QCOMPARE(list->property("count").toInt(), 2);
    QVERIFY(!Enabled(ok));
    QVERIFY(search->setProperty("text", QStringLiteral("bob")));

    QVERIFY(Click(Child(picker, "pickerCancel")));
    QVERIFY(f.closed(picker));
    QCOMPARE(Text(Child(row, "recipientField")), QString());

    QVERIFY(Click(open));
    QVERIFY(f.opened(picker));
    QCOMPARE(Text(search), QString());
    QCOMPARE(list->property("count").toInt(), 2);
    QVERIFY(!Enabled(ok));

    // The selected entry is deleted elsewhere: the view moves to its
    // neighbour, which nobody selected.
    entry = Delegate(list, 0);
    QVERIFY(entry);
    QVERIFY(MouseClick(entry));
    QVERIFY(Enabled(ok));
    f.wallet.delAddressBook(Std(1));
    QVERIFY(qml_test::PumpUntil(
        [&] { return Text(Child(Delegate(list, 0), "labelText")) == QStringLiteral("Bob"); }, qml_test::WAIT_BOUND));
    QVERIFY2(!Enabled(ok), "the neighbour of a deleted entry can be picked");

    // The list outlives the page: a new picker does not start with its search.
    QVERIFY(search->setProperty("text", QStringLiteral("nothing")));
    QCOMPARE(f.adapter.picker()->count(), 0);
    QVERIFY(Click(Child(picker, "pickerCancel")));
    QVERIFY(f.closed(picker));
    QVERIFY(f.closePage());
    QVERIFY(f.openPage());
    row = Delegate(f.item("recipientList"), 0);
    QVERIFY(row);
    picker = f.item("addressPicker");
    QVERIFY(Click(Child(row, "recipientPicker")));
    QVERIFY(f.opened(picker));
    QCOMPARE(Text(Child(picker, "pickerSearch")), QString());
    QCOMPARE(f.adapter.picker()->count(), 1);
}

void QmlAddressBookQmlTests::pickerSorts()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::pickerSorts");
    PageFixture f("SendView", [](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "b-work", false);
        wallet.fill(Std(2), "c-home", false);
        wallet.fill(Std(3), "a-work", false);
    });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QVERIFY(f.activate());
    QQuickItem* row = Delegate(f.item("recipientList"), 0);
    QVERIFY(row);
    QObject* open = Child(row, "recipientPicker");
    QObject* recipient = Child(row, "recipientField");
    QObject* picker = f.item("addressPicker");
    QQuickItem* list = qobject_cast<QQuickItem*>(Child(picker, "pickerList"));
    QObject* search = Child(picker, "pickerSearch");
    QObject* ok = Child(picker, "pickerOk");
    QVERIFY(list);
    QVERIFY(search);
    const AddressListModel& model = *f.adapter.picker();
    const QStringList addresses{Address(1), Address(2), Address(3)};
    const QStringList labels{QStringLiteral("a-work"), QStringLiteral("b-work"), QStringLiteral("c-home")};

    QVERIFY(Click(open));
    QVERIFY(f.opened(picker));
    const std::vector<QQuickItem*> cells = HeaderCells(list->parentItem());
    QCOMPARE(cells.size(), std::size_t(2));
    QCOMPARE(Labels(model), labels);
    QQuickItem* entry = Delegate(list, model.rowOf(Address(1)));
    QVERIFY(entry);
    QVERIFY(MouseClick(entry));
    QVERIFY(Enabled(ok));

    // The selected entry moves, and stays selected.
    QVERIFY(MouseClick(cells[1]));
    QVERIFY(qml_test::PumpUntil([&] { return Active(cells[1]); }, qml_test::WAIT_BOUND));
    QCOMPARE(Addresses(model), Sorted(addresses, Ascending(cells[1])));
    QVERIFY(model.rowOf(Address(1)) != 1);
    QCOMPARE(Labels(*f.adapter.sending()), labels);
    // The view applies a change of its model only when it is laid out.
    QMetaObject::invokeMethod(list, "forceLayout");
    qml_test::PumpFor(50ms);
    QVERIFY2(Enabled(ok), "the sort lost the selection");
    QVERIFY(Click(ok));
    QVERIFY(f.closed(picker));
    QCOMPARE(Text(recipient), Address(1));

    // The next opening starts with the first order, and shows it.
    QVERIFY(Click(open));
    QVERIFY(f.opened(picker));
    QCOMPARE(Labels(model), labels);
    QVERIFY(Active(cells[0]));
    QVERIFY(Ascending(cells[0]));

    // A search that hides the selected entry leaves none selected, so Down
    // goes to the first one.
    QVERIFY(qml_test::PumpUntil([&] { return HasFocus(search); }, qml_test::WAIT_BOUND));
    entry = Delegate(list, 2);
    QVERIFY(entry);
    QVERIFY(MouseClick(entry));
    QVERIFY(Enabled(ok));
    QVERIFY(search->setProperty("text", QStringLiteral("-work")));
    QCOMPARE(model.count(), 2);
    QQuickWindow* window = qobject_cast<QQuickWindow*>(f.window.get());
    QTest::keyClick(window, Qt::Key_Down);
    QTest::keyClick(window, Qt::Key_Return);
    QVERIFY(f.closed(picker));
    QCOMPARE(Text(recipient), Address(3));
}

void QmlAddressBookQmlTests::pickerKeysAfterAChange()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::pickerKeysAfterAChange");
    PageFixture f("SendView", [](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "Alice", false);
        wallet.fill(Std(2), "Bob", false);
        wallet.fill(Std(3), "Carol", false);
        wallet.fill(Std(4), "Dave", false);
    });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QVERIFY(f.activate());
    QQuickItem* row = Delegate(f.item("recipientList"), 0);
    QVERIFY(row);
    QObject* picker = f.item("addressPicker");
    QObject* list = Child(picker, "pickerList");
    QObject* search = Child(picker, "pickerSearch");
    QVERIFY(list);
    QVERIFY(search);
    const AddressListModel& model = *f.adapter.picker();
    QQuickWindow* window = qobject_cast<QQuickWindow*>(f.window.get());
    // The address of the selected row, or empty.
    const auto selected = [&] {
        QObject* item = picker->property("selectedRow").value<QObject*>();
        return item ? item->property("entryAddress").toString() : QString();
    };
    // Waits until the list, and the view on it, have the entry in this row.
    const auto listed = [&](int address, int at, const char* label) {
        return qml_test::PumpUntil(
            [&] {
                return model.rowOf(Address(address)) == at &&
                       Text(Child(Delegate(list, at), "labelText")) == QLatin1String(label);
            },
            qml_test::WAIT_BOUND);
    };

    QVERIFY(Click(Child(row, "recipientPicker")));
    QVERIFY(f.opened(picker));
    QVERIFY(qml_test::PumpUntil([&] { return HasFocus(search); }, qml_test::WAIT_BOUND));
    QTest::keyClick(window, Qt::Key_Down);
    QCOMPARE(selected(), Address(1));

    // The selected entry gets another label elsewhere, and is the last one
    // now: Down stays on it.
    f.wallet.setAddressBook(Std(1), "Zed");
    QVERIFY(listed(1, 3, "Zed"));
    QTest::keyClick(window, Qt::Key_Down);
    QCOMPARE(selected(), Address(1));

    // The first one again: Up stays on it.
    f.wallet.setAddressBook(Std(1), "Alice");
    QVERIFY(listed(1, 0, "Alice"));
    QTest::keyClick(window, Qt::Key_Up);
    QCOMPARE(selected(), Address(1));

    // Deleted elsewhere: Down goes to the first entry, as after an opening.
    f.wallet.delAddressBook(Std(1));
    QVERIFY(listed(2, 0, "Bob"));
    QCOMPARE(model.count(), 3);
    QCOMPARE(selected(), QString());
    QTest::keyClick(window, Qt::Key_Down);
    QCOMPARE(selected(), Address(2));

    // Up selects nothing then, as after an opening.
    f.wallet.delAddressBook(Std(2));
    QVERIFY(listed(3, 0, "Carol"));
    QCOMPARE(model.count(), 2);
    QTest::keyClick(window, Qt::Key_Up);
    QCOMPARE(selected(), QString());
}

void QmlAddressBookQmlTests::pickerOpensAtTheTop()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::pickerOpensAtTheTop");
    // More entries than the list has room for, labelled in the order of their
    // addresses' numbers.
    PageFixture f("SendView", [](AddressFakeWallet& wallet) {
        for (unsigned char i = 1; i <= 60; ++i) wallet.fill(Std(i), QString::number(100 + i).toStdString(), false);
    });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QVERIFY(f.activate());
    QQuickItem* row = Delegate(f.item("recipientList"), 0);
    QVERIFY(row);
    QObject* open = Child(row, "recipientPicker");
    QObject* picker = f.item("addressPicker");
    QObject* list = Child(picker, "pickerList");
    QObject* search = Child(picker, "pickerSearch");
    QVERIFY(list);
    QVERIFY(search);
    QQuickWindow* window = qobject_cast<QQuickWindow*>(f.window.get());

    // The keyboard's row stays in sight.
    QVERIFY(Click(open));
    QVERIFY(f.opened(picker));
    QVERIFY(qml_test::PumpUntil([&] { return HasFocus(search); }, qml_test::WAIT_BOUND));
    for (int i = 0; i < 40; ++i) QTest::keyClick(window, Qt::Key_Down);
    QCOMPARE(CurrentAddress(list, *f.adapter.picker()), Address(40));
    QVERIFY(qml_test::PumpUntil([&] { return CurrentRowInSight(list); }, qml_test::WAIT_BOUND));
    QVERIFY(list->property("contentY").toDouble() > list->property("originY").toDouble());

    // The next opening shows the first entries, and none is selected.
    QVERIFY(Click(Child(picker, "pickerCancel")));
    QVERIFY(f.closed(picker));
    QVERIFY(Click(open));
    QVERIFY(f.opened(picker));
    QMetaObject::invokeMethod(list, "forceLayout");
    qml_test::PumpFor(50ms);
    QCOMPARE(list->property("contentY").toDouble(), list->property("originY").toDouble());
    QCOMPARE(CurrentAddress(list, *f.adapter.picker()), QString());
}

void QmlAddressBookQmlTests::pickAfterAPaymentLink_data()
{
    QTest::addColumn<QString>("saved");
    QTest::addColumn<QString>("shown");
    QTest::newRow("entry with a label") << QStringLiteral("Alice") << QStringLiteral("Alice");
    QTest::newRow("entry without one") << QString() << QStringLiteral("Shop");
}

void QmlAddressBookQmlTests::pickAfterAPaymentLink()
{
    QFETCH(QString, saved);
    QFETCH(QString, shown);
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::pickAfterAPaymentLink");
    QString link; // outlives the adapter that reads it
    PageFixture f("SendView", [&saved](AddressFakeWallet& wallet) { wallet.fill(Std(1), saved.toStdString(), false); });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QObject* recipients = f.item("recipientList");
    QObject* picker = f.item("addressPicker");
    QObject* list = Child(picker, "pickerList");
    QVERIFY(list);
    SendAdapter& send = f.fe.provider().sendAdapter();
    send.setUriSource([&link] { return std::exchange(link, QString()); }, [](const QString&) {});

    QVERIFY(Click(Child(Delegate(recipients, 0), "recipientPicker")));
    QVERIFY(f.opened(picker));
    QVERIFY(MouseClick(Delegate(list, 0)));

    // The link fills the empty recipient behind the picker, which stays open
    // with its selection.
    link = QStringLiteral("gridcoin:") + Address(3) + QStringLiteral("?amount=7&label=Shop");
    send.claimPendingUri();
    QCOMPARE(recipients->property("count").toInt(), 1);
    QQuickItem* row = Delegate(recipients, 0);
    QVERIFY(row);
    QCOMPARE(Text(Child(row, "recipientField")), Address(3));
    QCOMPARE(Text(Child(row, "labelField")), QStringLiteral("Shop"));
    const QString amount = Text(Child(row, "amountField"));
    QCOMPARE(amount, QStringLiteral("7.00"));
    QVERIFY(Visible(picker));

    // The pick replaces the address, and the label if the entry has one.
    QVERIFY(Click(Child(picker, "pickerOk")));
    QVERIFY(f.closed(picker));
    QCOMPARE(recipients->property("count").toInt(), 1);
    QCOMPARE(Text(Child(row, "recipientField")), Address(1));
    QCOMPARE(Text(Child(row, "labelField")), shown);
    QCOMPARE(Text(Child(row, "amountField")), amount);
}

void QmlAddressBookQmlTests::savedLabelFollowsThePick()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::savedLabelFollowsThePick");
    PageFixture f("SendView", [](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "Alice", false);
        wallet.fill(Std(2), "Bob", false);
    });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QQuickItem* row = Delegate(f.item("recipientList"), 0);
    QVERIFY(row);
    QObject* label = Child(row, "labelField");
    QObject* amount = Child(row, "amountField");
    QVERIFY(label);
    QVERIFY(amount);
    QObject* open = Child(row, "recipientPicker");
    QObject* picker = f.item("addressPicker");
    QObject* list = Child(picker, "pickerList");
    QObject* ok = Child(picker, "pickerOk");
    QVERIFY(list);

    // Alice is the first entry, Bob the second. Each pick replaces the label
    // of the one before it.
    const QStringList names{QStringLiteral("Alice"), QStringLiteral("Bob"), QStringLiteral("Alice")};
    for (const QString& name : names) {
        QVERIFY(Click(open));
        QVERIFY(f.opened(picker));
        QQuickItem* entry = Delegate(list, name == QLatin1String("Alice") ? 0 : 1);
        QVERIFY(entry);
        QCOMPARE(Text(Child(entry, "labelText")), name);
        QVERIFY(MouseClick(entry));
        QVERIFY(Click(ok));
        QVERIFY(f.closed(picker));
        QCOMPARE(Text(label), name);
    }

    // The label is the address's, not one that was typed: it goes with it.
    QVERIFY(f.fe.provider().sendAdapter().updateRecipient(0, QVariantMap{{QStringLiteral("recipient"), Address(3)}}));
    QCOMPARE(Text(label), QString());
    QVERIFY(f.fe.provider().sendAdapter().updateRecipient(0, QVariantMap{{QStringLiteral("recipient"), Address(1)}}));
    QCOMPARE(Text(label), QStringLiteral("Alice"));

    // The wallet gets the label the field shows.
    QVERIFY(amount->setProperty("text", QStringLiteral("1")));
    interfaces::SendCoinsResult sent;
    sent.status = interfaces::SendCoinsStatus::OK;
    sent.txid_hex = "abcdef0123456789";
    f.wallet.scriptSend({sent});
    SendAdapter& send = f.fe.provider().sendAdapter();
    QSignalSpy send_finished(&send, &SendAdapter::finished);
    QVERIFY(Click(f.item("sendButton")));
    QObject* prompt = Child(f.window.get(), "sendConfirmPrompt");
    QVERIFY(f.opened(prompt));
    QVERIFY(Click(Child(prompt, "promptYes")));
    QVERIFY(qml_test::PumpUntil([&] { return send_finished.count() == 1; }, qml_test::WAIT_BOUND));
    // The wallet is called on the serial lane, so a second call is counted too.
    QVERIFY(SerialProbe(f.fe.callRunner()));
    QCOMPARE(send_finished.count(), 1);
    QCOMPARE(send_finished.at(0).at(1).value<SendAdapter::Outcome>(), SendAdapter::Sent);
    int sends = 0;
    for (const qt_test::ScriptedWallet::Call& call : f.wallet.log()) {
        if (call.method != qt_test::ScriptedWallet::Method::SendCoins) continue;
        ++sends;
        QCOMPARE(call.recipients.size(), std::size_t(1));
        QCOMPARE(call.recipients[0].address, Std(1));
        QCOMPARE(call.recipients[0].label, std::string("Alice"));
    }
    QCOMPARE(sends, 1);
}

void QmlAddressBookQmlTests::pickerWhileSending()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::pickerWhileSending");
    PageFixture f("SendView", [](AddressFakeWallet& wallet) { wallet.fill(Std(1), "Alice", false); });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    SendAdapter& send = f.fe.provider().sendAdapter();
    QVERIFY(send.updateRecipient(0, QVariantMap{{QStringLiteral("recipient"), Address(1)},
                                                {QStringLiteral("amount"), QStringLiteral("1")}}));
    QQuickItem* row = Delegate(f.item("recipientList"), 0);
    QVERIFY(row);
    QObject* open = Child(row, "recipientPicker");
    QVERIFY(Enabled(open));

    QVERIFY(Click(f.item("sendButton")));
    QObject* prompt = Child(f.window.get(), "sendConfirmPrompt");
    QVERIFY(f.opened(prompt));
    QVERIFY(send.busy());
    QVERIFY2(!Enabled(open), "a recipient can be picked during a send");
    QVERIFY(Click(Child(prompt, "promptNo")));
    QVERIFY(qml_test::PumpUntil([&] { return !send.busy(); }, qml_test::WAIT_BOUND));
    QVERIFY(Enabled(open));
}

void QmlAddressBookQmlTests::pickerShowsTheListItIsGiven()
{
    qml_test::Watchdog watchdog("QmlAddressBookQmlTests::pickerShowsTheListItIsGiven");
    PageFixture f("SendView", [](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "<b>mine</b>", true);
        wallet.fill(Std(2), "zwei", true);
        wallet.fill(Std(3), "Alice", false);
        wallet.fill(Std(4), "", true);
    });
    QVERIFY2(f.window, qPrintable(f.errors));
    QVERIFY(f.shown());
    QQmlComponent component(&f.engine);
    component.setData("import QtQuick\nimport Gridcoin.App\nimport Gridcoin.Qml\n"
                      "Item {\n"
                      "    width: 900\n"
                      "    height: 700\n"
                      "    id: holder\n"
                      "    property int picks: 0\n"
                      "    property string pickedAddress\n"
                      "    property string pickedLabel\n"
                      "    property bool openAtPick: true\n"
                      "    AddressPicker {\n"
                      "        id: given\n"
                      "        objectName: \"given\"\n"
                      "        list: AddressBook.pickerReceiving\n"
                      "        onPicked: (address, label) => {\n"
                      "            holder.picks += 1\n"
                      "            holder.pickedAddress = address\n"
                      "            holder.pickedLabel = label\n"
                      "            holder.openAtPick = given.opened\n"
                      "        }\n"
                      "    }\n"
                      "}\n",
                      QUrl(QStringLiteral("qrc:/qmltest/pickerwrapper.qml")));
    std::unique_ptr<QObject> holder(component.create());
    QVERIFY2(holder, qPrintable(component.errorString()));
    QQuickItem* holder_item = qobject_cast<QQuickItem*>(holder.get());
    QVERIFY(holder_item);
    holder_item->setParentItem(qobject_cast<QQuickWindow*>(f.window.get())->contentItem());

    QObject* picker = Child(holder.get(), "given");
    QVERIFY(picker);
    QObject* list = Child(picker, "pickerList");
    QObject* search = Child(picker, "pickerSearch");
    QVERIFY(list);
    QVERIFY(search);
    // A search that was left in that list goes with the opening.
    f.adapter.pickerReceiving()->setFilterText(QStringLiteral("zwei"));
    QCOMPARE(f.adapter.pickerReceiving()->count(), 1);
    QVERIFY(QMetaObject::invokeMethod(picker, "open"));
    QVERIFY(f.opened(picker));
    QCOMPARE(list->property("count").toInt(), 3);
    const AddressListModel& model = *f.adapter.pickerReceiving();
    QQuickItem* entry = Delegate(list, model.rowOf(Address(1)));
    QVERIFY(entry);
    QObject* label = Child(entry, "labelText");
    QVERIFY(label);
    QCOMPARE(Text(label), QStringLiteral("<b>mine</b>"));
    QCOMPARE(label->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
    QObject* address = Child(entry, "addressText");
    QVERIFY(address);
    QCOMPARE(Text(address), Address(1));
    QCOMPARE(address->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));

    // The header sorts that list.
    const QStringList by_label{Address(4), Address(1), Address(2)};
    QCOMPARE(Addresses(model), by_label);
    const std::vector<QQuickItem*> cells = HeaderCells(qobject_cast<QQuickItem*>(list)->parentItem());
    QCOMPARE(cells.size(), std::size_t(2));
    QVERIFY(MouseClick(cells[1]));
    QVERIFY(qml_test::PumpUntil([&] { return Active(cells[1]); }, qml_test::WAIT_BOUND));
    QCOMPARE(Addresses(model), Sorted(by_label, Ascending(cells[1])));

    QVERIFY(search->setProperty("text", QStringLiteral("zwei")));
    QCOMPARE(f.adapter.pickerReceiving()->count(), 1);
    QCOMPARE(f.adapter.receiving()->count(), 3);
    QCOMPARE(f.adapter.sending()->count(), 1);
    QCOMPARE(f.adapter.picker()->count(), 1);

    // The label it gives is the one saved.
    QVERIFY(search->setProperty("text", QStringLiteral("mine")));
    entry = Delegate(list, 0);
    QVERIFY(entry);
    QVERIFY(MouseClick(entry));
    QVERIFY(Click(Child(picker, "pickerOk")));
    QVERIFY(f.closed(picker));
    QCOMPARE(holder->property("picks").toInt(), 1);
    QCOMPARE(holder->property("pickedAddress").toString(), Address(1));
    QCOMPARE(holder->property("pickedLabel").toString(), QStringLiteral("<b>mine</b>"));
    // It had closed before it gave them.
    QVERIFY(!holder->property("openAtPick").toBool());

    // An entry without one shows a text for it, and gives none.
    QVERIFY(QMetaObject::invokeMethod(picker, "open"));
    QVERIFY(f.opened(picker));
    // In the first order again.
    QCOMPARE(Addresses(model), by_label);
    entry = Delegate(list, model.rowOf(Address(4)));
    QVERIFY(entry);
    QCOMPARE(Text(Child(entry, "labelText")), QStringLiteral("(no label)"));
    QVERIFY(MouseClick(entry));
    QVERIFY(Click(Child(picker, "pickerOk")));
    QVERIFY(f.closed(picker));
    QCOMPARE(holder->property("pickedAddress").toString(), Address(4));
    QCOMPARE(holder->property("pickedLabel").toString(), QString());
}
