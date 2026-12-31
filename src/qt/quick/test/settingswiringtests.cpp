// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "settingswiringtests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"
#include "settingsadaptertests.h"

#include <amount.h>
#include <interfaces/sidestake.h>
#include <qt/bitcoinunits.h>
#include <qt/guiipcinfo.h>
#include <qt/guiipcworker.h>
#include <qt/optionsmodel.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/settingsadapter.h>
#include <qt/quick/walletopgate.h>
#include <qt/test/modelfakes.h>

#include <QCoreApplication>
#include <QDate>
#include <QDebug>
#include <QDesktopServices>
#include <QEvent>
#include <QFile>
#include <QMetaObject>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlError>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRectF>
#include <QSettings>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QUrl>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <vector>

//! The language list reads the translations in the bitcoin_locale resource,
//! which GuiMain registers and this binary does not. Outside any namespace:
//! Q_INIT_RESOURCE declares the resource's initialiser where it is used.
static void InitLocaleResources()
{
    Q_INIT_RESOURCE(bitcoin_locale);
}

namespace {

using namespace std::chrono_literals;

//! The carried root, as gridcoinresearch-qml loads it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

//! An address the sidestake fake accepts unchecked.
const QString ADDRESS = QStringLiteral("mfiy9sc2QEZZCK3WMUMZjNfrdRA6gXzRhr");
//! An address with no sidestake yet, for the adds.
const QString NEW_ADDRESS = QStringLiteral("n1VX1Fq7SP5dstmiDURAfrvfsTmWEvWwxg");

//! Every message Qt's message handler receives while CollectMessage is
//! installed; the previous handler still gets each message.
QStringList g_messages;
QtMessageHandler g_previous_handler = nullptr;

void CollectMessage(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    g_messages << message;
    if (g_previous_handler) g_previous_handler(type, context, message);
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

//! What GuiMain does before its event loop, with the models attached: the
//! splash, the root, the models, then the main window. False when the root
//! did not load.
bool Preamble(QmlFrontEnd& fe, qml_test::ModelHarness& harness)
{
    fe.createSplash();
    try {
        fe.construct();
    } catch (const std::exception& e) {
        qWarning().noquote() << "construct() threw:" << e.what();
        return false;
    }
    if (!fe.rootObject()) return false;
    fe.attachModels(harness.bundle());
    fe.showMain(false);
    return true;
}

//! An object the root holds in the QML property `name`.
QObject* RootProperty(QmlFrontEnd& fe, const char* name)
{
    QObject* root = fe.rootObject();
    return root ? root->property(name).value<QObject*>() : nullptr;
}

//! The object named `name` under the main window.
QObject* MainItem(QmlFrontEnd& fe, const char* name)
{
    QObject* main = RootProperty(fe, "mainWindow");
    return main ? main->findChild<QObject*>(QString::fromLatin1(name)) : nullptr;
}

//! Evaluates `expression` in the main window's own context, which imports
//! MMPTheme. `error` holds the engine's message when it fails.
QVariant Evaluate(QmlFrontEnd& fe, const QString& expression, QString& error)
{
    QObject* scope = MainItem(fe, "viewLoader");
    if (!scope) {
        error = QStringLiteral("no main window");
        return QVariant();
    }
    QQmlExpression expr(QQmlEngine::contextForObject(scope), scope, expression);
    QVariant value = expr.evaluate();
    error = expr.hasError() ? expr.error().toString() : QString();
    return value;
}

//! Pumps until a seed newer than `before` has been delivered.
bool SeedAfter(SettingsAdapter& settings, int before)
{
    return qml_test::PumpUntil([&settings, before] { return settings.seedGeneration() > before; }, 2s);
}

//! Selects the settings screen in the tab menu, as a click on its entry does,
//! and returns the view once it is loaded.
QObject* LoadSettings(QmlFrontEnd& fe)
{
    QObject* menu = MainItem(fe, "tabMenu");
    QObject* loader = MainItem(fe, "viewLoader");
    if (!menu || !loader) return nullptr;
    if (!QMetaObject::invokeMethod(menu, "select", Q_ARG(QVariant, QVariant(QStringLiteral("SettingsView.qml"))))) {
        return nullptr;
    }
    QObject* view = nullptr;
    qml_test::PumpUntil(
        [&] {
            if (!loader->property("source").toUrl().toString().endsWith(QStringLiteral("SettingsView.qml"))) return false;
            view = loader->property("item").value<QObject*>();
            return view != nullptr;
        },
        2s);
    return view;
}

//! Loads the settings screen and returns the view once it has had Settings
//! read again, as it does when it opens.
QObject* OpenSettings(QmlFrontEnd& fe)
{
    SettingsAdapter& settings = fe.provider().settings();
    const int before = settings.seedGeneration();
    QObject* view = LoadSettings(fe);
    return view && SeedAfter(settings, before) ? view : nullptr;
}

//! The object named `name` under `view`, once it exists.
QObject* Find(QObject* view, const char* name)
{
    QObject* found = nullptr;
    qml_test::PumpUntil(
        [&] {
            found = view->findChild<QObject*>(QString::fromLatin1(name));
            return found != nullptr;
        },
        2s);
    return found;
}

//! Shows the tab whose button is named `tab`, as a click on it does.
bool SelectTab(QObject* view, const char* tab)
{
    QObject* row = view->findChild<QObject*>(QStringLiteral("settingsTabRow"));
    QObject* button = view->findChild<QObject*>(QString::fromLatin1(tab));
    if (!row || !button) return false;
    return row->setProperty("currentItem", QVariant::fromValue(qobject_cast<QQuickItem*>(button)));
}

//! A user's click on a check box: the toggle, then its signal.
bool Toggle(QObject* box)
{
    return QMetaObject::invokeMethod(box, "toggle") && QMetaObject::invokeMethod(box, "toggled");
}

//! A user's edit of a text field.
bool Type(QObject* field, const QString& text)
{
    return field->setProperty("text", text) && QMetaObject::invokeMethod(field, "textEdited");
}

//! A button press.
bool Press(QObject* button)
{
    return QMetaObject::invokeMethod(button, "clicked");
}

//! The delegate the list shows for `row`.
QQuickItem* Row(QObject* list, int row)
{
    QQuickItem* item = nullptr;
    QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, item), Q_ARG(int, row));
    return item;
}

//! A sidestake row as the node hands it over.
interfaces::SideStakeEntry Entry(const std::string& address, double allocation, bool mandatory)
{
    interfaces::SideStakeEntry entry;
    entry.address = address;
    entry.allocation_percent = allocation;
    entry.description = "row";
    entry.status = mandatory ? "Mandatory" : "Active";
    entry.is_mandatory = mandatory;
    return entry;
}

//! The number of recorded batches that write `name`.
int BatchesNaming(const qml_test::StatusFakeNode& node, const std::string& name)
{
    int count = 0;
    for (const auto& batch : node.changeCalls()) {
        for (const auto& setting : batch) {
            if (setting.first == name) ++count;
        }
    }
    return count;
}

//! How a control shows its value.
enum class Kind { Box, Field, List, ThemeList };

//! One control of the settings screen, and the property of Settings it shows
//! and stages.
struct Control
{
    const char* tab;       //!< The name of its tab's button; null for the tab that opens first.
    const char* neighbour; //!< The object name of a control on the same tab.
    const char* id;
    Kind kind;
    const char* property;
    QVariant stored;  //!< The value the screen opens on.
    QVariant entered; //!< The value a user enters.
    bool saved{true}; //!< Whether the entered value is saved, or set back.
};

//! The control whose QML id is `id`, beside the object named `neighbour`: most
//! controls have no object name.
QObject* FindById(QObject* view, const char* neighbour, const char* id)
{
    QObject* named = Find(view, neighbour);
    QQmlContext* context = named ? QQmlEngine::contextForObject(named) : nullptr;
    return context ? context->objectForName(QString::fromLatin1(id)) : nullptr;
}

//! A value beside its control's id, so that a failed comparison names it.
QString Line(const Control& control, const QVariant& value)
{
    return QString::fromLatin1(control.id) + QStringLiteral(": ") + value.toString();
}

//! What the control shows.
QString Shown(const Control& control, const QObject* item)
{
    switch (control.kind) {
    case Kind::Box:
        return Line(control, item->property("checked"));
    case Kind::Field:
        return Line(control, item->property("text"));
    case Kind::List:
        return Line(control, item->property("currentValue"));
    case Kind::ThemeList:
        // The list holds translated names, the light theme first.
        return Line(control, item->property("currentIndex").toInt() == 0 ? QStringLiteral("light")
                                                                         : QStringLiteral("dark"));
    }
    return QString();
}

//! What Settings holds for the control.
QString Staged(const Control& control, const SettingsAdapter& settings)
{
    return Line(control, settings.property(control.property));
}

//! A user enters `value` in the control. A box is toggled.
bool Enter(const Control& control, QObject* item, const QVariant& value)
{
    if (control.kind == Kind::Box) return Toggle(item);
    if (control.kind == Kind::Field) return Type(item, value.toString());
    int index = value.toString() == QStringLiteral("light") ? 0 : 1;
    if (control.kind == Kind::List &&
        !QMetaObject::invokeMethod(item, "indexOfValue", Q_RETURN_ARG(int, index), Q_ARG(QVariant, value))) {
        return false;
    }
    return item->setProperty("currentIndex", index) &&
           QMetaObject::invokeMethod(item, "activated", Q_ARG(int, index));
}

//! What Settings holds for every other control. The reserve is left out for
//! the unit, in which it is shown.
QStringList OthersStaged(const std::vector<Control>& controls, const Control& control, const SettingsAdapter& settings)
{
    QStringList others;
    for (const Control& other : controls) {
        if (qstrcmp(other.property, control.property) == 0) continue;
        if (qstrcmp(control.property, "displayUnit") == 0 && qstrcmp(other.property, "reserveBalance") == 0) continue;
        others << Staged(other, settings);
    }
    return others;
}

QString AllocationText()
{
    return QCoreApplication::translate("EditSideStakeDialog",
                                       "The entered allocation is not valid. Check to make sure that the "
                                       "allocation is greater than zero and when added to the other allocations "
                                       "totals less than 100.");
}

} // namespace

void QmlSettingsWiringTests::screenSaveAppliesDiscardReverts()
{
    // The first harness: the four tabs, with the message collector installed
    // before its front end is built.
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.options.setData(harness.options.index(OptionsModel::WalletStylesheet), QStringLiteral("light"),
                                Qt::EditRole);
        harness.side_stakes.m_snapshot.entries = {Entry("mandatory", 5.0, true), Entry(ADDRESS.toStdString(), 10.0, false)};
        g_messages.clear();
        g_previous_handler = qInstallMessageHandler(CollectMessage);
        qml_test::ScopeExit restore_handler([] { qInstallMessageHandler(g_previous_handler); });
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        QVERIFY2(Preamble(fe, harness), "the root did not load");
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
        // Before any control is looked up by its name: the screen that opens
        // has the stored settings read again.
        const int opened = settings.seedGeneration();
        QObject* view = LoadSettings(fe);
        QVERIFY2(view, "the settings screen did not open");
        QVERIFY2(SeedAfter(settings, opened), "opening the settings screen did not read the stored settings");

        // (c) The update-check box is hidden off mainnet, and the login item
        // is never shown.
        QObject* update_box = Find(view, "disableUpdateCheckBox");
        QVERIFY(update_box);
        QVERIFY(!update_box->property("visible").toBool());
        QObject* login_box = Find(view, "startAtLoginCheckbox");
        QVERIFY(login_box);
        QVERIFY(!login_box->property("visible").toBool());

        // (d) The mandatory row cannot be removed or edited; the local row can,
        // and no address is editable.
        QObject* list = Find(view, "sideStakeListView");
        QObject* remove = Find(view, "removeSSButton");
        QObject* edit = Find(view, "editSSButton");
        QVERIFY(list);
        QVERIFY(remove);
        QVERIFY(edit);
        QVERIFY(qml_test::PumpUntil([&] { return list->property("count").toInt() == 2; }, 2s));
        QVERIFY(list->setProperty("currentIndex", 0));
        QVERIFY(!remove->property("enabled").toBool());
        QVERIFY(!edit->property("enabled").toBool());
        QQuickItem* row0 = Row(list, 0);
        QVERIFY(row0);
        QObject* allocation0 = row0->findChild<QObject*>(QStringLiteral("allocationField"));
        QVERIFY(allocation0);
        QVERIFY(allocation0->property("readOnly").toBool());
        QVERIFY(list->setProperty("currentIndex", 1));
        QVERIFY(remove->property("enabled").toBool());
        QVERIFY(edit->property("enabled").toBool());
        QQuickItem* row1 = Row(list, 1);
        QVERIFY(row1);
        QObject* address1 = row1->findChild<QObject*>(QStringLiteral("addressField"));
        QVERIFY(address1);
        QVERIFY(address1->property("readOnly").toBool());

        // (l) Add and edit show only once 'Enable Sidestaking' is stored: the
        // node lists local rows only while the stored setting is on. Ticking
        // the box stages it and shows neither; Save shows both; unticking it
        // again, unsaved, keeps them; saving it unticked hides them. Delete
        // stays. The node stores no enablesidestaking here, so the box opens
        // unticked.
        QObject* side_staking = Find(view, "sideStakingCheckbox");
        QObject* add = Find(view, "addSSButton");
        QObject* save = Find(view, "settingsSaveButton");
        QObject* discard = Find(view, "settingsDiscardButton");
        QVERIFY(side_staking);
        QVERIFY(add);
        QVERIFY(save);
        QVERIFY(discard);
        QVERIFY(!side_staking->property("checked").toBool());
        QVERIFY(remove->property("visible").toBool());
        QVERIFY(!add->property("visible").toBool());
        QVERIFY(!edit->property("visible").toBool());
        QVERIFY(Toggle(side_staking));
        QVERIFY(settings.enableSideStaking());
        QVERIFY(!settings.sideStakingStored());
        QVERIFY(!add->property("visible").toBool());
        QVERIFY(!edit->property("visible").toBool());
        int before = settings.seedGeneration();
        QVERIFY(Press(save));
        QVERIFY2(SeedAfter(settings, before), "Save posted no seed");
        QCOMPARE(BatchesNaming(harness.node, "enablesidestaking"), 1);
        QVERIFY(settings.sideStakingStored());
        QVERIFY(add->property("visible").toBool());
        QVERIFY(edit->property("visible").toBool());
        QVERIFY(Toggle(side_staking));
        QVERIFY(!settings.enableSideStaking());
        QVERIFY(add->property("visible").toBool());
        QVERIFY(edit->property("visible").toBool());
        QVERIFY(Press(discard));
        QVERIFY(settings.enableSideStaking());

        // (h) The add row reaches the sidestake table, through the + shown
        // while the stored setting is on.
        QObject* new_address = Find(view, "newSideStakeAddressField");
        QObject* new_allocation = Find(view, "newSideStakeAllocationField");
        QObject* new_description = Find(view, "newSideStakeDescriptionField");
        QVERIFY(new_address);
        QVERIFY(new_allocation);
        QVERIFY(new_description);
        QVERIFY(Type(new_address, NEW_ADDRESS));
        QVERIFY(Type(new_allocation, QStringLiteral("5")));
        QVERIFY(Type(new_description, QStringLiteral("new")));
        QVERIFY(add->property("visible").toBool());
        QVERIFY(Press(add));
        QCOMPARE(QString::fromStdString(harness.side_stakes.m_last_add_address), NEW_ADDRESS);

        // (l, continued) Saving the box unticked hides add and edit again.
        QVERIFY(Toggle(side_staking));
        before = settings.seedGeneration();
        QVERIFY(Press(save));
        QVERIFY2(SeedAfter(settings, before), "Save posted no seed");
        QCOMPARE(BatchesNaming(harness.node, "enablesidestaking"), 2);
        QVERIFY(!settings.sideStakingStored());
        QVERIFY(!add->property("visible").toBool());
        QVERIFY(!edit->property("visible").toBool());
        QVERIFY(remove->property("visible").toBool());

        // (k) The contract-change box is saved to the node.
        QObject* contract = Find(view, "contractChangeCheckbox");
        QVERIFY(contract);
        QVERIFY(!contract->property("checked").toBool());
        QVERIFY(Toggle(contract));
        const int contract_before = settings.seedGeneration();
        QVERIFY(Press(save));
        QVERIFY2(SeedAfter(settings, contract_before), "Save posted no seed");
        QCOMPARE(BatchesNaming(harness.node, "contractchangetoinputaddress"), 1);

        // (a) Save submits the toggled box; Discard drops a second toggle.
        // Without UPnP compiled in, the box is disabled and not driven.
        QVERIFY(SelectTab(view, "networkSettingsTabButton"));
        QObject* upnp = Find(view, "upnpCheckbox");
        QVERIFY(upnp);
        before = settings.seedGeneration();
#ifdef USE_UPNP
        QVERIFY(upnp->property("enabled").toBool());
        QVERIFY(Toggle(upnp));
        QVERIFY(Press(save));
        QVERIFY2(SeedAfter(settings, before), "Save posted no seed");
        QCOMPARE(BatchesNaming(harness.node, "upnp"), 1);
        const bool saved = upnp->property("checked").toBool();
        QVERIFY(Toggle(upnp));
        QCOMPARE(upnp->property("checked").toBool(), !saved);
        QVERIFY(Press(discard));
        QCOMPARE(BatchesNaming(harness.node, "upnp"), 1);
        QCOMPARE(upnp->property("checked").toBool(), saved);
#else
        QVERIFY(!upnp->property("enabled").toBool());
#endif

        // (e) The minimise-to-tray option is saved.
        QVERIFY(SelectTab(view, "windowSettingsTabButton"));
        QObject* tray = Find(view, "minimiseToTrayCheckbox");
        QVERIFY(tray);
        QVERIFY(!harness.options.getMinimizeToTray());
        QVERIFY(Toggle(tray));
        before = settings.seedGeneration();
        QVERIFY(Press(save));
        QVERIFY2(SeedAfter(settings, before), "Save posted no seed");
        QVERIFY(harness.options.getMinimizeToTray());

        // (b) The theme box writes the stored theme.
        QVERIFY(SelectTab(view, "displaySettingsTabButton"));
        QObject* theme = Find(view, "themeCombobox");
        QVERIFY(theme);
        QCOMPARE(theme->property("currentIndex").toInt(), 0);
        QVERIFY(theme->setProperty("currentIndex", 1));
        QVERIFY(QMetaObject::invokeMethod(theme, "activated", Q_ARG(int, 1)));
        before = settings.seedGeneration();
        QVERIFY(Press(save));
        QVERIFY2(SeedAfter(settings, before), "Save posted no seed");
        QCOMPARE(harness.options.getCurrentStyle(), QStringLiteral("dark"));

        // (g) Page Down stops at the Display tab.
        QObject* row = view->findChild<QObject*>(QStringLiteral("settingsTabRow"));
        QObject* next_page = Find(view, "nextSettingsPageShortcut");
        QObject* display_tab = Find(view, "displaySettingsTabButton");
        QVERIFY(row);
        QVERIFY(next_page);
        QVERIFY(display_tab);
        QVERIFY(QMetaObject::invokeMethod(next_page, "activated"));
        QCOMPARE(row->property("currentItem").value<QObject*>(), display_tab);

        QStringList problems;
        for (const QString& message : std::as_const(g_messages)) {
            if (message.contains(QStringLiteral("qrc:/qt/qml/Gridcoin/App/SettingsView.qml"))) problems << message;
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QLatin1Char('\n'))));
    }
    if (QTest::currentTestFailed()) return;

    // (c) On mainnet the update-check box shows.
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_mainnet = true;
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        QVERIFY2(Preamble(fe, harness), "the root did not load");
        QObject* view = OpenSettings(fe);
        QVERIFY2(view, "the settings screen did not open");
        QObject* update_box = Find(view, "disableUpdateCheckBox");
        QVERIFY(update_box);
        QVERIFY(update_box->property("visible").toBool());
    }
    if (QTest::currentTestFailed()) return;

    // (f) A stored reserve is shown in full in the display unit, and the field
    // accepts it.
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.setSetting("reservebalance", "1000.00000000");
        harness.options.setData(harness.options.index(OptionsModel::DisplayUnit), int{BitcoinUnits::BTC},
                                Qt::EditRole);
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        QVERIFY2(Preamble(fe, harness), "the root did not load");
        QObject* view = OpenSettings(fe);
        QVERIFY2(view, "the settings screen did not open");
        QObject* reserve = Find(view, "reserveField");
        QVERIFY(reserve);
        QCOMPARE(reserve->property("text").toString(), BitcoinUnits::format(BitcoinUnits::BTC, 1000 * COIN));
        QVERIFY(reserve->property("acceptableInput").toBool());
    }
    if (QTest::currentTestFailed()) return;

    // (j) The Display tab's two lists open on the stored values: a stored
    // unit other than the first, and the default language.
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.options.setData(harness.options.index(OptionsModel::DisplayUnit), int{BitcoinUnits::mBTC},
                                Qt::EditRole);
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        QVERIFY2(Preamble(fe, harness), "the root did not load");
        SettingsAdapter& settings = fe.provider().settings();
        QObject* view = OpenSettings(fe);
        QVERIFY2(view, "the settings screen did not open");
        QCOMPARE(settings.displayUnit(), int{BitcoinUnits::mBTC});
        QVERIFY(settings.language().isEmpty());
        QVERIFY(SelectTab(view, "displaySettingsTabButton"));
        QObject* unit = Find(view, "unitCombobox");
        QObject* language = Find(view, "languageCombobox");
        QVERIFY(unit);
        QVERIFY(language);
        QCOMPARE(unit->property("currentText").toString(), BitcoinUnits::name(BitcoinUnits::mBTC));
        QCOMPARE(language->property("currentIndex").toInt(), 0);
    }
    if (QTest::currentTestFailed()) return;

    // (m) On a locked wallet the unlock dialog asks first: a cancel keeps the
    // staged change and shows why, in the list's own text for a sidestake, and
    // an add stored after the passphrase empties its fields.
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness(std::make_unique<qt_test::ScriptedWallet>());
        qml_test::ScopeExit reap(ReapPool);
        qt_test::ScriptedWallet& wallet = static_cast<qt_test::ScriptedWallet&>(harness.wallet());
        wallet.setPassphrase("the right one");
        wallet.setLockState(true, true, false);
        harness.node.setSetting("enablesidestaking", "1");
        harness.node.m_needs_elevation = {"enablesidestaking"};
        harness.node.m_elevation_wallet = &wallet;
        harness.side_stakes.m_snapshot.entries = {Entry(ADDRESS.toStdString(), 10.0, false)};
        harness.side_stakes.m_needs_elevation = true;
        harness.side_stakes.m_elevation_wallet = &wallet;
        qt_test::FakeLatch discard_latch;
        qt_test::FakeLatch edit_latch;
        qt_test::FakeLatch leave_latch;
        GuiIpcWorker worker(GuiIpcWorker::Role::Modal);
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&] {
            discard_latch.open = true;
            edit_latch.open = true;
            leave_latch.open = true;
            fe.detachModels();
        });
        QVERIFY2(Preamble(fe, harness), "the root did not load");
        SettingsAdapter& settings = fe.provider().settings();
        QObject* view = OpenSettings(fe);
        QVERIFY2(view, "the settings screen did not open");
        QObject* dialog = MainItem(fe, "unlockDialog");
        QVERIFY(dialog);
        QObject* passphrase = dialog->findChild<QObject*>(QStringLiteral("unlockPassphrase"));
        QObject* ok = dialog->findChild<QObject*>(QStringLiteral("unlockOk"));
        QObject* cancel = dialog->findChild<QObject*>(QStringLiteral("unlockCancel"));
        QVERIFY(passphrase);
        QVERIFY(ok);
        QVERIFY(cancel);
        const auto shown = [&](bool visible) {
            return qml_test::PumpUntil([&] { return dialog->property("visible").toBool() == visible; }, 2s);
        };

        QObject* save = Find(view, "settingsSaveButton");
        QObject* status = Find(view, "settingsStatusLabel");
        QObject* add = Find(view, "addSSButton");
        QVERIFY(save);
        QVERIFY(status);
        QVERIFY(add);
        QVERIFY(settings.enableSideStaking());
        settings.setEnableSideStaking(false);
        QVERIFY(save->property("enabled").toBool());
        QVERIFY(Press(save));
        QVERIFY(!save->property("enabled").toBool());
        QVERIFY(!add->property("enabled").toBool());
        QVERIFY2(shown(true), "Save did not open the unlock dialog");
        QVERIFY(Press(cancel));
        QVERIFY(shown(false));
        QVERIFY(!settings.saving());
        QCOMPARE(status->property("text").toString(),
                 QCoreApplication::translate("OptionsDialog",
                                             "Changing UPnP, the proxy or side staking needs your wallet passphrase. "
                                             "These changes were not saved."));
        QVERIFY(save->property("enabled").toBool());
        QVERIFY(add->property("enabled").toBool());
        QVERIFY(settings.dirty());
        QCOMPARE(BatchesNaming(harness.node, "enablesidestaking"), 0);
        settings.discard();

        QObject* list = Find(view, "sideStakeListView");
        QObject* remove = Find(view, "removeSSButton");
        QObject* side_status = Find(view, "sideStakeStatusLabel");
        QVERIFY(list);
        QVERIFY(remove);
        QVERIFY(side_status);
        QVERIFY(qml_test::PumpUntil([&] { return list->property("count").toInt() == 1; }, 2s));
        QVERIFY(list->setProperty("currentIndex", 0));
        QVERIFY(Press(remove));
        QVERIFY2(shown(true), "the delete did not open the unlock dialog");
        QVERIFY(Press(cancel));
        QVERIFY(shown(false));
        QCOMPARE(side_status->property("text").toString(),
                 QCoreApplication::translate("EditSideStakeDialog",
                                             "Changing side stakes needs your wallet passphrase. "
                                             "The change was not saved."));
        QVERIFY(side_status->property("visible").toBool());

        QObject* new_address = Find(view, "newSideStakeAddressField");
        QObject* new_allocation = Find(view, "newSideStakeAllocationField");
        QObject* new_description = Find(view, "newSideStakeDescriptionField");
        QVERIFY(new_address);
        QVERIFY(new_allocation);
        QVERIFY(new_description);
        QVERIFY(Type(new_address, NEW_ADDRESS));
        QVERIFY(Type(new_allocation, QStringLiteral("5")));
        QVERIFY(Type(new_description, QStringLiteral("new")));
        QVERIFY(Press(add));
        QVERIFY2(shown(true), "the add did not open the unlock dialog");
        QCOMPARE(new_address->property("text").toString(), NEW_ADDRESS);
        QVERIFY(passphrase->setProperty("text", QStringLiteral("the right one")));
        QVERIFY(Press(ok));
        QVERIFY(shown(false));
        QVERIFY(qml_test::PumpUntil([&] { return !settings.saving(); }, 2s));
        QCOMPARE(new_address->property("text").toString(), QString());
        QCOMPARE(new_allocation->property("text").toString(), QString());
        QCOMPARE(new_description->property("text").toString(), QString());
        QCOMPARE(side_status->property("text").toString(), QString());

        // Neither text is read as rich text: one repeats a typed address.
        QCOMPARE(status->property("textFormat").toInt(), int{Qt::PlainText});
        QCOMPARE(side_status->property("textFormat").toInt(), int{Qt::PlainText});

        // Save, to the point where the gate reads the lock state on `latch`.
        WalletOpGate& gate = fe.provider().walletOps();
        QSignalSpy prompts(&gate, &WalletOpGate::unlockRequested);
        const auto save_held = [&](qt_test::FakeLatch& latch) {
            const int reads = wallet.lockStateCalls();
            wallet.m_read_latch = &latch;
            settings.setEnableSideStaking(false);
            return Press(save) && settings.saving() &&
                   qml_test::PumpUntil([&] { return wallet.lockStateCalls() > reads; }, 2s);
        };

        // Discarded then, the prompt that still opens is closed again.
        QVERIFY(save_held(discard_latch));
        settings.discard();
        discard_latch.open = true;
        QVERIFY(qml_test::PumpUntil([&] { return !gate.busy(); }, 2s));
        QCOMPARE(prompts.count(), 1);
        QVERIFY2(shown(false), "the unlock dialog stayed open for a request that is gone");
        QCOMPARE(BatchesNaming(harness.node, "enablesidestaking"), 0);

        // A sidestake edit that waits there with nothing staged can be given up
        // too: Discard is enabled for it.
        QObject* discard = Find(view, "settingsDiscardButton");
        QVERIFY(discard);
        QVERIFY(!settings.dirty());
        QVERIFY(!discard->property("enabled").toBool());
        QVERIFY(qml_test::PumpUntil([&] { return list->property("count").toInt() == 1; }, 2s));
        QVERIFY(list->setProperty("currentIndex", 0));
        const int edits = harness.side_stakes.m_edit_calls;
        const int reads = wallet.lockStateCalls();
        // A refused edit has the wallet model asked first, as in the Options
        // dialog. That reads the lock state on this thread, which would wait
        // on the latch, so only the gate's read is left here.
        harness.options.setSettingsElevationRequest({});
        wallet.m_read_latch = &edit_latch;
        QVERIFY(Press(remove));
        QVERIFY(settings.saving());
        QVERIFY(qml_test::PumpUntil([&] { return wallet.lockStateCalls() > reads; }, 2s));
        QVERIFY(!settings.dirty());
        QVERIFY(discard->property("enabled").toBool());
        QVERIFY(Press(discard));
        QVERIFY(!settings.saving());
        QVERIFY(!discard->property("enabled").toBool());
        edit_latch.open = true;
        QVERIFY(qml_test::PumpUntil([&] { return !gate.busy(); }, 2s));
        QCOMPARE(prompts.count(), 2);
        QVERIFY2(shown(false), "the unlock dialog stayed open for an edit that is gone");
        QCOMPARE(harness.side_stakes.m_edit_calls, edits + 1);

        // The screen closed then, the prompt opens over the next one; cancelled
        // there, its text shows when the settings screen opens again. The old
        // view's objects are gone from here on.
        QVERIFY(save_held(leave_latch));
        QObject* loader = MainItem(fe, "viewLoader");
        QVERIFY(loader);
        QVERIFY(QMetaObject::invokeMethod(MainItem(fe, "tabMenu"), "select",
                                          Q_ARG(QVariant, QVariant(QStringLiteral("OverviewView.qml")))));
        QVERIFY(qml_test::PumpUntil(
            [&] { return loader->property("source").toUrl().toString().endsWith(QStringLiteral("OverviewView.qml")); },
            2s));
        // A view the loader dropped is destroyed on a later turn.
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY2(settings.saving(), "closing the screen dropped the Save");
        leave_latch.open = true;
        QVERIFY2(shown(true), "the prompt did not open over the next screen");
        QVERIFY(Press(cancel));
        QVERIFY(shown(false));
        QVERIFY(!settings.saving());
        QVERIFY(!settings.dirty());
        view = OpenSettings(fe);
        QVERIFY2(view, "the settings screen did not open again");
        status = Find(view, "settingsStatusLabel");
        QVERIFY(status);
        QCOMPARE(status->property("text").toString(),
                 QCoreApplication::translate("OptionsDialog",
                                             "Changing UPnP, the proxy or side staking needs your wallet passphrase. "
                                             "These changes were not saved."));
    }
    if (QTest::currentTestFailed()) return;

    // (i) A refused row and a refused sidestake show their texts.
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_fail_changes = true;
        // Stored on, so the + shows: the add below presses it as a user would.
        harness.node.setSetting("enablesidestaking", "1");
        harness.side_stakes.m_edit_result.status = interfaces::SideStakeEditStatus::INVALID_ALLOCATION;
        g_messages.clear();
        g_previous_handler = qInstallMessageHandler(CollectMessage);
        qml_test::ScopeExit restore_handler([] { qInstallMessageHandler(g_previous_handler); });
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        QVERIFY2(Preamble(fe, harness), "the root did not load");
        SettingsAdapter& settings = fe.provider().settings();
        QObject* view = OpenSettings(fe);
        QVERIFY2(view, "the settings screen did not open");

        // The General tab shows first: the reserve and the add row are
        // driven there. The reserve is a node setting, which the failing
        // node refuses.
        QObject* reserve = Find(view, "reserveField");
        QObject* new_address = Find(view, "newSideStakeAddressField");
        QObject* new_allocation = Find(view, "newSideStakeAllocationField");
        QObject* new_description = Find(view, "newSideStakeDescriptionField");
        QObject* add = Find(view, "addSSButton");
        QObject* side_status = Find(view, "sideStakeStatusLabel");
        QVERIFY(reserve);
        QVERIFY(new_address);
        QVERIFY(new_allocation);
        QVERIFY(new_description);
        QVERIFY(add);
        QVERIFY(side_status);
        QVERIFY(Type(reserve, QStringLiteral("5")));
        QVERIFY(Type(new_address, ADDRESS));
        QVERIFY(Type(new_allocation, QStringLiteral("5")));
        QVERIFY(Type(new_description, QStringLiteral("new")));
        QVERIFY(add->property("visible").toBool());
        QVERIFY(Press(add));
        QCOMPARE(side_status->property("text").toString(), AllocationText());

        // The refusal wraps over several lines. It sits under the table, not
        // in the table's one-line footer: the add row stays inside the table,
        // and the controls below start under the text, so nothing covers the
        // add row's fields.
        auto* table = qobject_cast<QQuickItem*>(Find(view, "sideStakeRect"));
        auto* below = qobject_cast<QQuickItem*>(Find(view, "secondContentGrid"));
        auto* address_item = qobject_cast<QQuickItem*>(new_address);
        auto* status_item = qobject_cast<QQuickItem*>(side_status);
        QVERIFY(table);
        QVERIFY(below);
        QVERIFY(address_item);
        QVERIFY(status_item);
        // The window gets the size of the live run's window. No frame is
        // rendered here, so the layouts are polished by hand, innermost
        // first, before anything is measured.
        QQuickWindow* window = table->window();
        QVERIFY(window);
        window->resize(720, 840);
        qml_test::PumpFor(100ms);
        for (QQuickItem* item : {status_item->parentItem(), address_item->parentItem(), below, table}) {
            if (item) item->ensurePolished();
        }
        const auto scene_box = [](QQuickItem* item) {
            return item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
        };
        const auto describe = [](const char* name, const QRectF& box) {
            return QStringLiteral("%1 y %2..%3 x %4..%5")
                .arg(QLatin1String(name))
                .arg(box.top())
                .arg(box.bottom())
                .arg(box.left())
                .arg(box.right());
        };
        const QString boxes = QStringList{describe("table", scene_box(table)),
                                          describe("address field", scene_box(address_item)),
                                          describe("refusal text", scene_box(status_item)),
                                          describe("controls below", scene_box(below))}
                                  .join(QStringLiteral("; "));
        QVERIFY2(scene_box(address_item).bottom() <= scene_box(table).bottom(),
                 qPrintable(QStringLiteral("the address field reaches below the table: ") + boxes));
        QVERIFY2(scene_box(status_item).top() >= scene_box(table).bottom(),
                 qPrintable(QStringLiteral("the refusal text overlaps the table: ") + boxes));
        QVERIFY2(scene_box(below).top() >= scene_box(status_item).bottom(),
                 qPrintable(QStringLiteral("the controls below overlap the refusal text: ") + boxes));
        // The checks above measured a wrapped text: more than one line.
        QVERIFY2(scene_box(status_item).height() > 20, qPrintable(QStringLiteral("one line only: ") + boxes));
        QStringList problems;
        for (const QString& message : std::as_const(g_messages)) {
            if (message.contains(QStringLiteral("qrc:/qt/qml/Gridcoin/App/SettingsView.qml"))) problems << message;
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QLatin1Char('\n'))));

        QObject* save = Find(view, "settingsSaveButton");
        QObject* status = Find(view, "settingsStatusLabel");
        QVERIFY(save);
        QVERIFY(status);
        const int before = settings.seedGeneration();
        QVERIFY(Press(save));
        QVERIFY2(SeedAfter(settings, before), "Save posted no seed");
        // The failing node records the batch it refuses; apply()'s own check
        // of the reserve would record none.
        QCOMPARE(BatchesNaming(harness.node, "reservebalance"), 1);
        QCOMPARE(status->property("text").toString(), QStringLiteral("A setting could not be saved."));

        // A refused check box says so too, and goes back to the stored value.
        settings.discard();
        QCOMPARE(status->property("text").toString(), QString());
        QObject* staking = Find(view, "enableStakingCheckbox");
        QVERIFY(staking);
        QVERIFY(settings.enableStaking());
        QVERIFY(staking->property("checked").toBool());
        QVERIFY(Toggle(staking));
        QVERIFY(!settings.enableStaking());
        QVERIFY(!staking->property("checked").toBool());
        const int refused = settings.seedGeneration();
        QVERIFY(Press(save));
        QVERIFY2(SeedAfter(settings, refused), "Save posted no seed");
        QCOMPARE(BatchesNaming(harness.node, "staking"), 1);
        QCOMPARE(status->property("text").toString(), QStringLiteral("A setting could not be saved."));
        QVERIFY(settings.enableStaking());
        QVERIFY(staking->property("checked").toBool());
    }
    if (QTest::currentTestFailed()) return;

    // (n) Every control, one by one: it opens on the stored value, what a user
    // enters is staged under its own property and no other, and a value staged
    // elsewhere shows in it. After Save, a second front end opens on what was
    // entered. The two login boxes are hidden and never saved, and the reserve
    // is set back, since the unit it is shown in changes with this Save.
    {
        InitLocaleResources();
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        // The update-check box shows on mainnet only.
        harness.node.m_mainnet = true;
        for (const auto& [name, value] : std::vector<std::pair<std::string, std::string>>{
                 {"reservebalance", "5.00000000"}, {"staking", "0"}, {"enablesidestaking", "1"},
                 {"enablestakesplit", "0"}, {"stakingefficiency", "80"}, {"minstakesplitvalue", "900"},
                 {"contractchangetoinputaddress", "1"}, {"disableupdatecheck", "1"}, {"upnp", "1"}}) {
            harness.node.setSetting(name, value);
        }

        std::vector<Control> controls;
        {
            std::atomic<int> disconnects{0};
            qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
            qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
            SettingsAdapter& settings = fe.provider().settings();
            const QVariantList languages = settings.languages();
            QVERIFY2(languages.size() >= 3, "the bitcoin_locale resource holds fewer than two translations");
            const QString language1 = languages.at(1).toMap().value(QStringLiteral("value")).toString();
            const QString language2 = languages.at(2).toMap().value(QStringLiteral("value")).toString();

            const char* const general = nullptr;
            const char* const in_general = "contractChangeCheckbox";
            const char* const network = "networkSettingsTabButton";
            const char* const in_network = "upnpCheckbox";
            const char* const window = "windowSettingsTabButton";
            const char* const in_window = "minimiseToTrayCheckbox";
            const char* const display = "displaySettingsTabButton";
            const char* const in_display = "unitCombobox";
            controls = {
                {general, in_general, "reserveSpinbox", Kind::Field, "reserveBalance",
                 BitcoinUnits::format(BitcoinUnits::mBTC, 5 * COIN), QStringLiteral("7000"), false},
                {general, in_general, "enableStakingCheckbox", Kind::Box, "enableStaking", false, true},
                {general, in_general, "sideStakingCheckbox", Kind::Box, "enableSideStaking", true, false},
                {general, in_general, "utxoOptimisationCheckbox", Kind::Box, "enableStakeSplit", false, true},
                {general, in_general, "targetEfficiencyTextField", Kind::Field, "stakingEfficiency",
                 QStringLiteral("80"), QStringLiteral("85")},
                {general, in_general, "minSizeTextField", Kind::Field, "minStakeSplitValue", QStringLiteral("900"),
                 QStringLiteral("1000")},
                {general, in_general, "contractChangeCheckbox", Kind::Box, "contractChangeToInput", true, false},
                {general, in_general, "startAtLoginCheckbox", Kind::Box, "startAtStartup", false, true, false},
                {general, in_general, "startMinimizedCheckbox", Kind::Box, "startAtStartupMinimized", true, false,
                 false},
                {general, in_general, "disableUpdateCheckBox", Kind::Box, "disableUpdateCheck", true, false},
#ifdef USE_UPNP
                {network, in_network, "upnpCheckbox", Kind::Box, "mapPortUpnp", true, false},
#endif
                {network, in_network, "socksCheckbox", Kind::Box, "proxyUse", false, true},
                {network, in_network, "proxyIPTextField", Kind::Field, "proxyIp", QStringLiteral("10.1.1.1"),
                 QStringLiteral("10.1.1.2")},
                {network, in_network, "portTextField", Kind::Field, "proxyPort", 9051, 9052},
                {window, in_window, "minimiseToTrayCheckbox", Kind::Box, "minimizeToTray", true, false},
                {window, in_window, "minimiseOnCloseCheckbox", Kind::Box, "minimizeOnClose", true, false},
                {window, in_window, "confirmOnCloseCheckbox", Kind::Box, "confirmOnClose", true, false},
                {window, in_window, "disableTransactionNotificationCheckbox", Kind::Box, "disableTrxNotifications",
                 true, false},
                {window, in_window, "disablePollNotificationCheckbox", Kind::Box, "disablePollNotifications", true,
                 false},
                {display, in_display, "languageCombobox", Kind::List, "language", language1, language2},
                {display, in_display, "themeCombobox", Kind::ThemeList, "theme", QStringLiteral("light"),
                 QStringLiteral("dark")},
                {display, in_display, "unitCombobox", Kind::List, "displayUnit", int{BitcoinUnits::mBTC},
                 int{BitcoinUnits::uBTC}},
                {display, in_display, "addressesInTransactionsCheckbox", Kind::Box, "displayAddresses", true, false},
                {display, in_display, "limitTransactionsCheckbox", Kind::Box, "limitTransactions", false, true},
                {display, in_display, "limitDateField", Kind::Field, "limitTransactionsDate", QStringLiteral("2026-01-02"),
                 QStringLiteral("2026-03-04")},
                {display, in_display, "coinControlCheckbox", Kind::Box, "coinControlFeatures", true, false},
            };
            for (const auto& [row, value] : std::vector<std::pair<int, QVariant>>{
                     {OptionsModel::ProxyIP, QStringLiteral("10.1.1.1")}, {OptionsModel::ProxyPort, 9051},
                     {OptionsModel::MinimizeToTray, true}, {OptionsModel::MinimizeOnClose, true},
                     {OptionsModel::ConfirmOnClose, true}, {OptionsModel::DisableTrxNotifications, true},
                     {OptionsModel::DisablePollNotifications, true}, {OptionsModel::Language, language1},
                     {OptionsModel::WalletStylesheet, QStringLiteral("light")},
                     {OptionsModel::DisplayUnit, int{BitcoinUnits::mBTC}}, {OptionsModel::DisplayAddresses, true},
                     {OptionsModel::LimitTxnDate, QDate(2026, 1, 2)}, {OptionsModel::CoinControlFeatures, true}}) {
                QVERIFY(harness.options.setData(harness.options.index(row), value, Qt::EditRole));
            }

            QVERIFY2(Preamble(fe, harness), "the root did not load");
            QObject* view = OpenSettings(fe);
            QVERIFY2(view, "the settings screen did not open");
            const char* tab = nullptr;
            for (const Control& control : controls) {
                if (qstrcmp(control.tab, tab) != 0) {
                    QVERIFY2(SelectTab(view, control.tab), control.tab);
                    tab = control.tab;
                }
                QObject* item = FindById(view, control.neighbour, control.id);
                QVERIFY2(item, control.id);
                QCOMPARE(Shown(control, item), Line(control, control.stored));
                // A field takes no typing while it is disabled. The boxes that
                // enable the split and the proxy fields are ticked by now. A
                // box can be disabled for want of a tray, so only fields are
                // checked.
                if (control.kind == Kind::Field) QVERIFY2(item->property("enabled").toBool(), control.id);
                const QStringList others = OthersStaged(controls, control, settings);
                QVERIFY2(Enter(control, item, control.entered), control.id);
                QCOMPARE(Staged(control, settings), Line(control, control.entered));
                QCOMPARE(OthersStaged(controls, control, settings), others);
                QVERIFY2(settings.setProperty(control.property, control.stored), control.property);
                QCOMPARE(Shown(control, item), Line(control, control.stored));
                if (qstrcmp(control.id, "portTextField") == 0) {
                    // A text that is not a whole number of one to five digits
                    // stages 0, which Save refuses.
                    for (const auto& [text, port] : std::vector<std::pair<const char*, int>>{
                             {"90x", 0}, {" 80 ", 80}, {"1e3", 0}, {"81", 81}, {"", 0}, {"82", 82}, {"123456", 0}}) {
                        QVERIFY(Type(item, QString::fromLatin1(text)));
                        QVERIFY2(settings.proxyPort() == port, text);
                    }
                }
                if (!control.saved) continue;
                QVERIFY2(Enter(control, item, control.entered), control.id);
                QCOMPARE(Staged(control, settings), Line(control, control.entered));
            }

            QObject* save = Find(view, "settingsSaveButton");
            QVERIFY(save);
            const int before = settings.seedGeneration();
            QVERIFY(Press(save));
            QVERIFY2(SeedAfter(settings, before), "Save posted no seed");
            QCOMPARE(settings.lastError(), QString());
            QVERIFY(!settings.dirty());
        }

        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        QVERIFY2(Preamble(fe, harness), "the root did not load");
        QObject* view = OpenSettings(fe);
        QVERIFY2(view, "the settings screen did not open");
        const char* tab = nullptr;
        for (const Control& control : controls) {
            if (qstrcmp(control.tab, tab) != 0) {
                QVERIFY2(SelectTab(view, control.tab), control.tab);
                tab = control.tab;
            }
            QObject* item = FindById(view, control.neighbour, control.id);
            QVERIFY2(item, control.id);
            QVariant expected = control.saved ? control.entered : control.stored;
            if (qstrcmp(control.property, "reserveBalance") == 0) {
                expected = BitcoinUnits::format(BitcoinUnits::uBTC, 5 * COIN);
            }
            QCOMPARE(Shown(control, item), Line(control, expected));
        }
    }
    if (QTest::currentTestFailed()) return;

    // (o) The edit button sends the current row's address with the allocation
    // and the description typed in it, and the config file button opens the
    // core's config file.
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.setSetting("enablesidestaking", "1");
        harness.side_stakes.m_snapshot.entries = {Entry(ADDRESS.toStdString(), 10.0, false),
                                                  Entry(NEW_ADDRESS.toStdString(), 20.0, false)};
        UrlRecorder recorder;
        QDesktopServices::setUrlHandler(QStringLiteral("file"), &recorder, "open");
        qml_test::ScopeExit unset([] { QDesktopServices::unsetUrlHandler(QStringLiteral("file")); });
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("core.conf"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        QVERIFY2(Preamble(fe, harness), "the root did not load");
        QObject* view = OpenSettings(fe);
        QVERIFY2(view, "the settings screen did not open");

        QObject* list = Find(view, "sideStakeListView");
        QObject* edit = Find(view, "editSSButton");
        QVERIFY(list);
        QVERIFY(edit);
        QVERIFY(qml_test::PumpUntil([&] { return list->property("count").toInt() == 2; }, 2s));
        QVERIFY(list->setProperty("currentIndex", 1));
        QQuickItem* row = Row(list, 1);
        QVERIFY(row);
        QObject* address = row->property("addressTextField").value<QObject*>();
        QObject* allocation = row->property("percentageTextField").value<QObject*>();
        QObject* description = row->property("descriptionTextField").value<QObject*>();
        QVERIFY(address);
        QVERIFY(allocation);
        QVERIFY(description);
        QCOMPARE(address->property("text").toString(), NEW_ADDRESS);
        QCOMPARE(allocation->property("text").toString(), QStringLiteral("20.00"));
        QCOMPARE(description->property("text").toString(), QStringLiteral("row"));
        QVERIFY(allocation->setProperty("text", QStringLiteral("12.5")));
        QVERIFY(description->setProperty("text", QStringLiteral("typed")));
        QVERIFY(edit->property("visible").toBool());
        QVERIFY(edit->property("enabled").toBool());
        QVERIFY(Press(edit));
        QCOMPARE(QString::fromStdString(harness.side_stakes.m_last_allocation_address), NEW_ADDRESS);
        QCOMPARE(harness.side_stakes.m_last_allocation, 12.5);
        QCOMPARE(QString::fromStdString(harness.side_stakes.m_last_description_address), NEW_ADDRESS);
        QCOMPARE(QString::fromStdString(harness.side_stakes.m_last_description), QStringLiteral("typed"));
        QCOMPARE(harness.side_stakes.m_edit_calls, 2);

        QObject* open_config = FindById(view, "contractChangeCheckbox", "openConfigButton");
        QVERIFY(open_config);
        QVERIFY(!open_config->property("enabled").toBool());
        GuiIpcInfo info;
        info.core_paths.config_file = path.toStdString();
        fe.setIpcConnectionInfo(info);
        QVERIFY(open_config->property("enabled").toBool());
        QVERIFY(Press(open_config));
        QCOMPARE(recorder.m_opened, QList<QUrl>{QUrl::fromLocalFile(path)});
    }
}

void QmlSettingsWiringTests::eachBoxShowsItsOwnSetting()
{
    // One stored setting on and all others off, once for each check box: that
    // box alone is ticked, and its property alone is true. So no box and no
    // property can show another one's setting. Each box has its own text.
    struct Box
    {
        const char* tab;       //!< The name of its tab's button; null for the tab that opens first.
        const char* neighbour; //!< The object name of a control on the same tab.
        const char* id;
        const char* property;
        const char* text;
        std::function<void(bool)> store;
    };

    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    const auto node = [&harness](const char* name) {
        return [&harness, name](bool on) { harness.node.setSetting(name, on ? "1" : "0"); };
    };
    const auto option = [&harness](int row) {
        return [&harness, row](bool on) { harness.options.setData(harness.options.index(row), on, Qt::EditRole); };
    };
    // Not through setData(), which would write the system's login item.
    const auto login = [&harness](const char* key) {
        return [&harness, key](bool on) {
            QSettings().setValue(QLatin1String(key), on);
            harness.options.readNodeSettings();
        };
    };
    const char* const general = nullptr;
    const char* const in_general = "contractChangeCheckbox";
    const char* const network = "networkSettingsTabButton";
    const char* const in_network = "upnpCheckbox";
    const char* const window = "windowSettingsTabButton";
    const char* const in_window = "minimiseToTrayCheckbox";
    const char* const display = "displaySettingsTabButton";
    const char* const in_display = "unitCombobox";
    const std::vector<Box> boxes{
        {general, in_general, "enableStakingCheckbox", "enableStaking", "Enable Staking", node("staking")},
        {general, in_general, "sideStakingCheckbox", "enableSideStaking", "Enable Sidestaking",
         node("enablesidestaking")},
        {general, in_general, "utxoOptimisationCheckbox", "enableStakeSplit", "Stake Splitting",
         node("enablestakesplit")},
        {general, in_general, "contractChangeCheckbox", "contractChangeToInput",
         "Return change to an input address for contract transactions", node("contractchangetoinputaddress")},
        {general, in_general, "startAtLoginCheckbox", "startAtStartup", "Start at system login",
         login("fStartAtStartup")},
        {general, in_general, "startMinimizedCheckbox", "startAtStartupMinimized", "Start minimized",
         login("fStartMin")},
        {general, in_general, "disableUpdateCheckBox", "disableUpdateCheck", "Disable update checks",
         node("disableupdatecheck")},
#ifdef USE_UPNP
        {network, in_network, "upnpCheckbox", "mapPortUpnp", "Map port using UPnP", node("upnp")},
#endif
        {network, in_network, "socksCheckbox", "proxyUse", "Connect through SOCKS proxy",
         option(OptionsModel::ProxyUse)},
        {window, in_window, "minimiseToTrayCheckbox", "minimizeToTray", "Minimise to tray instead of the taskbar",
         option(OptionsModel::MinimizeToTray)},
        {window, in_window, "minimiseOnCloseCheckbox", "minimizeOnClose", "Minimise on close",
         option(OptionsModel::MinimizeOnClose)},
        {window, in_window, "confirmOnCloseCheckbox", "confirmOnClose", "Confirm on close",
         option(OptionsModel::ConfirmOnClose)},
        {window, in_window, "disableTransactionNotificationCheckbox", "disableTrxNotifications",
         "Disable transaction notifications", option(OptionsModel::DisableTrxNotifications)},
        {window, in_window, "disablePollNotificationCheckbox", "disablePollNotifications",
         "Disable poll notifications", option(OptionsModel::DisablePollNotifications)},
        {display, in_display, "addressesInTransactionsCheckbox", "displayAddresses",
         "Display addresses in transactions list", option(OptionsModel::DisplayAddresses)},
        {display, in_display, "limitTransactionsCheckbox", "limitTransactions",
         "Only display transactions on or after", option(OptionsModel::LimitTxnDisplay)},
        {display, in_display, "coinControlCheckbox", "coinControlFeatures",
         "Display advanced coin control features", option(OptionsModel::CoinControlFeatures)},
    };
    for (const Box& box : boxes) box.store(false);

    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    SettingsAdapter& settings = fe.provider().settings();
    QObject* view = OpenSettings(fe);
    QVERIFY2(view, "the settings screen did not open");

    for (const char* const tab : {general, network, window, display}) {
        if (tab) QVERIFY2(SelectTab(view, tab), tab);
        for (const Box& stored : boxes) {
            stored.store(true);
            const int before = settings.seedGeneration();
            settings.reload();
            QVERIFY2(SeedAfter(settings, before), "reload() posted no seed");
            QStringList on;
            QStringList ticked;
            for (const Box& box : boxes) {
                if (settings.property(box.property).toBool()) on << QString::fromLatin1(box.property);
                if (qstrcmp(box.tab, tab) != 0) continue;
                QObject* item = FindById(view, box.neighbour, box.id);
                QVERIFY2(item, box.id);
                QCOMPARE(item->property("text").toString(), QString::fromLatin1(box.text));
                if (item->property("checked").toBool()) ticked << QString::fromLatin1(box.id);
            }
            QCOMPARE(on.join(QLatin1Char(' ')), QString::fromLatin1(stored.property));
            QCOMPARE(ticked.join(QLatin1Char(' ')),
                     qstrcmp(stored.tab, tab) == 0 ? QString::fromLatin1(stored.id) : QString());
            stored.store(false);
        }
    }
}

void QmlSettingsWiringTests::themeSurvivesProviderRestart()
{
    NoQuitOnLastWindow no_quit;
    QString error;
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);

        // (1) Front end 1 stores "light".
        {
            std::atomic<int> disconnects{0};
            qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
            qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
            QVERIFY2(Preamble(fe, harness), "the root did not load");
            SettingsAdapter& settings = fe.provider().settings();
            QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
            settings.setTheme(QStringLiteral("light"));
            const int before = settings.seedGeneration();
            QVERIFY(settings.apply());
            QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        }

        // Front end 2 shows the stored theme, and follows each Apply after a
        // JS write of the theme.
        {
            std::atomic<int> disconnects{0};
            qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
            qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
            QVERIFY2(Preamble(fe, harness), "the root did not load");
            SettingsAdapter& settings = fe.provider().settings();
            QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
            const int light = Evaluate(fe, QStringLiteral("MMPTheme.lightTheme"), error).toInt();
            QVERIFY2(error.isEmpty(), qPrintable(error));
            const int dark = Evaluate(fe, QStringLiteral("MMPTheme.darkTheme"), error).toInt();
            QVERIFY2(error.isEmpty(), qPrintable(error));
            int theme = Evaluate(fe, QStringLiteral("MMPTheme.theme"), error).toInt();
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QCOMPARE(theme, light);

            // (2)
            Evaluate(fe, QStringLiteral("MMPTheme.theme = MMPTheme.lightTheme"), error);
            QVERIFY2(error.isEmpty(), qPrintable(error));
            settings.setTheme(QStringLiteral("dark"));
            int before = settings.seedGeneration();
            QVERIFY(settings.apply());
            QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
            theme = Evaluate(fe, QStringLiteral("MMPTheme.theme"), error).toInt();
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QCOMPARE(theme, dark);

            // (3)
            Evaluate(fe, QStringLiteral("MMPTheme.theme = MMPTheme.darkTheme"), error);
            QVERIFY2(error.isEmpty(), qPrintable(error));
            settings.setTheme(QStringLiteral("light"));
            before = settings.seedGeneration();
            QVERIFY(settings.apply());
            QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
            theme = Evaluate(fe, QStringLiteral("MMPTheme.theme"), error).toInt();
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QCOMPARE(theme, light);
        }

        // (4) Front end 3 on the same harness shows the stored theme.
        {
            std::atomic<int> disconnects{0};
            qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
            qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
            QVERIFY2(Preamble(fe, harness), "the root did not load");
            QVERIFY2(SeedAfter(fe.provider().settings(), 0), "the first seed was not delivered");
            const int light = Evaluate(fe, QStringLiteral("MMPTheme.lightTheme"), error).toInt();
            QVERIFY2(error.isEmpty(), qPrintable(error));
            const int theme = Evaluate(fe, QStringLiteral("MMPTheme.theme"), error).toInt();
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QCOMPARE(theme, light);
        }
    }

    // A new harness stores no theme: the default shows.
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        QVERIFY2(Preamble(fe, harness), "the root did not load");
        QVERIFY2(SeedAfter(fe.provider().settings(), 0), "the first seed was not delivered");
        const int dark = Evaluate(fe, QStringLiteral("MMPTheme.darkTheme"), error).toInt();
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const int theme = Evaluate(fe, QStringLiteral("MMPTheme.theme"), error).toInt();
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(theme, dark);
    }
}

void QmlSettingsWiringTests::pollHoursField()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    SettingsAdapter& settings = fe.provider().settings();
    QObject* view = OpenSettings(fe);
    QVERIFY2(view, "the settings screen did not open");
    QVERIFY(SelectTab(view, "windowSettingsTabButton"));
    QObject* field = Find(view, "pollExpireField");
    QObject* disable = Find(view, "disablePollNotificationCheckbox");
    QObject* save = Find(view, "settingsSaveButton");
    QVERIFY(field);
    QVERIFY(disable);
    QVERIFY(save);
    QCOMPARE(field->property("text").toString(), QStringLiteral("8"));

    QVERIFY(Type(field, QStringLiteral("24.5")));
    const int before = settings.seedGeneration();
    QVERIFY(Press(save));
    QVERIFY2(SeedAfter(settings, before), "Save posted no seed");
    QCOMPARE(harness.options.getPollExpireNotification(), 24.5);

    QVERIFY(field->property("visible").toBool());
    QVERIFY(Toggle(disable));
    QVERIFY(!field->property("visible").toBool());
}

void QmlSettingsWiringTests::limitDateField()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    SettingsAdapter& settings = fe.provider().settings();
    QObject* view = OpenSettings(fe);
    QVERIFY2(view, "the settings screen did not open");
    QVERIFY(SelectTab(view, "displaySettingsTabButton"));
    QObject* box = Find(view, "limitTransactionsCheckbox");
    QObject* field = Find(view, "limitDateField");
    QObject* save = Find(view, "settingsSaveButton");
    QVERIFY(box);
    QVERIFY(field);
    QVERIFY(save);

    // The day shows only with the limit.
    QVERIFY(!field->property("visible").toBool());
    QVERIFY(Toggle(box));
    QVERIFY(field->property("visible").toBool());
    QVERIFY(Type(field, QStringLiteral("2026-03-04")));
    const int before = settings.seedGeneration();
    QVERIFY(Press(save));
    QVERIFY2(SeedAfter(settings, before), "Save posted no seed");
    QVERIFY(harness.options.getLimitTxnDisplay());
    QCOMPARE(harness.options.getLimitTxnDate(), QDate(2026, 3, 4));
}
