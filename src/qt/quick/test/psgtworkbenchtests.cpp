// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "psgtworkbenchtests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "psgtfakes.h"
#include "qmltestutil.h"

#include <chainparams.h>
#include <interfaces/psgt.h>
#include <interfaces/wallet.h>
#include <qt/bitcoinunits.h>
#include <qt/guiipcworker.h>
#include <qt/guiutil.h>
#include <qt/multisigndialog.h>
#include <qt/optionsmodel.h>
#include <qt/quick/clientstatus.h>
#include <qt/quick/clipboard.h>
#include <qt/quick/psgtworkbench.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/sendadapter.h>
#include <qt/quick/walletopgate.h>
#include <qt/quick/walletpromptlatch.h>
#include <qt/quick/walletsummary.h>
#include <qt/test/interfacefakes.h>
#include <qt/test/modelfakes.h>
#include <util.h>

#include <QColor>
#include <QCoreApplication>
#include <QDebug>
#include <QFont>
#include <QFontInfo>
#include <QLabel>
#include <QMetaObject>
#include <QPlainTextEdit>
#include <QPoint>
#include <QPointF>
#include <QPushButton>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QTest>
#include <QTextOption>
#include <QThreadPool>
#include <QUrl>
#include <QVariant>
#include <QWheelEvent>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using Owner = WalletPromptLatch::Owner;
using Pool = qml_test::ScriptedPSGTPool;
using Method = Pool::Method;
using Methods = std::vector<Method>;

//! The carried root, as gridcoinresearch-qml loads it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

const std::string PASSPHRASE = "correct horse";
//! The first whole number a double cannot hold.
constexpr int64_t ABOVE_2P53 = 9007199254740993;

QString Tr(const char* text)
{
    return QCoreApplication::translate("MultisignPSGTDialog", text);
}

QString BusyMessage()
{
    return QCoreApplication::translate("SendCoinsDialog", "Another wallet operation is in progress. Please try again when it has finished.");
}

//! `text`'s bytes, standing for a PSGT, as base64.
QString B64(const std::string& text)
{
    return MultisignPSGTDialog::EncodePSGTText(Pool::Bytes(text));
}

//! `text` with the thin space that groups thousands in place of each "~".
QString Thin(const char* text)
{
    return QString::fromLatin1(text).replace(QLatin1Char('~'), QChar(0x2009));
}

//! What the page shows.
struct Shown {
    explicit Shown(const PsgtWorkbench& adapter)
        : input(adapter.input()), result(adapter.result()), report(adapter.report()), status(adapter.statusText()),
          error(adapter.statusIsError())
    {
    }
    bool operator==(const Shown& other) const
    {
        return input == other.input && result == other.result && report == other.report && status == other.status &&
               error == other.error;
    }
    QString input;
    QString result;
    QString report;
    QString status;
    bool error;
};

//! The scripted wallet (unencrypted) and PSGT context, the modal worker, then a
//! front end that never constructs its root, with the gate and the adapter
//! attached, then the detach, which runs before any of them goes.
struct Harness {
    Harness() : fe(ROOT_URL, qml_test::CountingCallbacks(disconnects))
    {
        wallet.setPassphrase(PASSPHRASE);
        wallet.setLockState(false, false, false);
        gate().attach(wallet_ptr, fe.callRunner());
        adapter().attach(pool, &options, fe.callRunner());
    }
    Harness(const Harness&) = delete;
    Harness& operator=(const Harness&) = delete;

    WalletOpGate& gate() { return fe.provider().walletOps(); }
    PsgtWorkbench& adapter() { return fe.provider().psgtWorkbench(); }

    //! Pumps until the running action has ended.
    bool Ended()
    {
        return qml_test::PumpUntil([this] { return !adapter().busy(); }, qml_test::WAIT_BOUND);
    }

    std::shared_ptr<qt_test::ScriptedWallet> wallet_ptr{std::make_shared<qt_test::ScriptedWallet>()};
    qt_test::ScriptedWallet& wallet{*wallet_ptr};
    qt_test::FakeNode node;
    qt_test::FakeSideStakeManager side_stakes;
    OptionsModel options{node, side_stakes};
    Pool pool;
    //! For a case to hold a call with.
    qt_test::FakeLatch latch;
    std::atomic<int> disconnects{0};
    GuiIpcWorker worker{GuiIpcWorker::Role::Modal};
    qml_test::CountingQuitFrontEnd fe;
    qml_test::ScopeExit detach{[this] {
        latch.open = true;
        fe.detachModels();
    }};
};

quint64 LastId(const QSignalSpy& unlock)
{
    return unlock.at(unlock.count() - 1).at(0).toULongLong();
}

//! Posts a no-op on the serial lane and pumps until it is delivered.
bool SerialProbe(QmlCallRunner& runner)
{
    auto delivered = std::make_shared<bool>(false);
    if (!runner.postSerial([] {}, [delivered] { *delivered = true; })) return false;
    return qml_test::PumpUntil([delivered] { return *delivered; }, qml_test::WAIT_BOUND);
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

bool ReadOnly(QObject* object)
{
    return object && object->property("readOnly").toBool();
}

bool Click(QObject* button)
{
    return button && QMetaObject::invokeMethod(button, "clicked");
}

//! The texts on show under `item` that are higher than the place they have, and
//! in `wrapped` the number of texts with more than one line.
QStringList CutTexts(QQuickItem* item, int& wrapped)
{
    QStringList cut;
    if (!item || !item->isVisible()) return cut;
    if (item->inherits("QQuickText")) {
        if (item->property("lineCount").toInt() > 1) ++wrapped;
        if (item->property("contentHeight").toReal() > item->height() + 0.5) cut << Text(item);
    }
    for (QQuickItem* child : item->childItems()) cut << CutTexts(child, wrapped);
    return cut;
}

//! The items on show in `column` that begin above the end of the one before, or
//! end below the column.
int Misplaced(QQuickItem* column)
{
    int misplaced = 0;
    qreal end = 0;
    for (QQuickItem* item : column->childItems()) {
        if (!item->isVisible() || item->height() <= 0) continue;
        if (item->y() + 0.5 < end || item->y() + item->height() > column->height() + 0.5) ++misplaced;
        end = item->y() + item->height();
    }
    return misplaced;
}

//! Gives the window a size, and waits for its contents to have it.
bool Resized(QQuickWindow* window, const QSize& size)
{
    window->resize(size);
    return qml_test::PumpUntil(
        [window, size] { return window->contentItem()->width() == size.width() && window->contentItem()->height() == size.height(); },
        qml_test::WAIT_BOUND);
}

//! One turn of the mouse wheel, down, at `at` in `item`.
void WheelDown(QQuickItem* item, const QPointF& at)
{
    static quint64 time = 1000;
    const QPointF pos = item->mapToScene(at);
    QWheelEvent wheel(pos, item->window()->mapToGlobal(pos), QPoint(), QPoint(0, -120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    // A Flickable takes its speed from the times of the turns.
    wheel.setTimestamp(time += 1000);
    QCoreApplication::sendEvent(item->window(), &wheel);
}

//! Replaces a text box's text as the user does, which leaves its binding.
bool Type(QObject* area, const QString& text)
{
    return area && QMetaObject::invokeMethod(area, "clear") &&
           QMetaObject::invokeMethod(area, "insert", Q_ARG(int, 0), Q_ARG(QString, text));
}

//! The theme's color `name`, as the file that made `object` sees it; not valid
//! when it cannot be read.
QColor ThemeColor(QObject* object, const char* name)
{
    QQmlExpression expression(QQmlEngine::contextForObject(object), object,
                              QStringLiteral("MMPTheme.") + QLatin1String(name));
    return expression.evaluate().value<QColor>();
}

//! `item` and every item in it, in the order the QML file lists them.
void Collect(const QQuickItem* item, std::vector<const QQuickItem*>& items)
{
    items.push_back(item);
    for (const QQuickItem* child : item->childItems()) Collect(child, items);
}

//! The report's first line for the PSGT whose bytes are `text`.
QString ReportStart(const char* text)
{
    return Tr("Transaction id: %1\n").arg(QLatin1String(text));
}

//! The carried root over the models and a scripted PSGT context, as GuiMain
//! builds it, with its main window shown.
struct RootHarness {
    RootHarness() : models(std::make_unique<qt_test::ScriptedWallet>()), fe(ROOT_URL, qml_test::CountingCallbacks(disconnects))
    {
        models.psgt = &pool;
    }
    RootHarness(const RootHarness&) = delete;
    RootHarness& operator=(const RootHarness&) = delete;

    bool Start()
    {
        fe.createSplash();
        try {
            fe.construct();
        } catch (const std::exception& e) {
            qWarning().noquote() << "construct() threw:" << e.what();
            return false;
        }
        if (!fe.rootObject()) return false;
        fe.attachModels(models.bundle());
        fe.showMain(false);
        return Main() != nullptr;
    }

    QObject* Main()
    {
        QObject* root = fe.rootObject();
        return root ? root->property("mainWindow").value<QObject*>() : nullptr;
    }
    QObject* Item(const char* name) { return Child(Main(), name); }
    //! The view on show.
    QObject* View()
    {
        QObject* loader = Item("viewLoader");
        return loader ? loader->property("item").value<QObject*>() : nullptr;
    }
    QObject* InView(const char* name) { return Child(View(), name); }
    //! Pumps until the view at `path` is on show.
    bool Shows(const char* path)
    {
        return qml_test::PumpUntil(
            [&] {
                QObject* loader = Item("viewLoader");
                return View() && loader->property("source").toUrl().toString().endsWith(QLatin1String(path));
            },
            qml_test::WAIT_BOUND);
    }
    int MarkedTab()
    {
        QObject* list = Item("menuList");
        return list ? list->property("currentIndex").toInt() : -1;
    }
    //! Switches the tab menu to `path` as a click on its entry does.
    bool Select(const char* path)
    {
        QObject* menu = Item("tabMenu");
        return menu && QMetaObject::invokeMethod(menu, "select", Q_ARG(QVariant, QVariant(QString::fromLatin1(path))));
    }
    //! Opens the Multisign page from the Send page's button, whose menu's first
    //! item asks for it.
    bool OpenFromSend()
    {
        QObject* menu = InView("multisigMenu");
        if (!Click(InView("multisigButton")) || !qml_test::PumpUntil([&] { return Visible(menu); }, qml_test::WAIT_BOUND)) return false;
        QQuickItem* first = nullptr;
        if (!QMetaObject::invokeMethod(menu, "itemAt", Q_RETURN_ARG(QQuickItem*, first), Q_ARG(int, 0)) || !first) {
            return false;
        }
        return QMetaObject::invokeMethod(first, "triggered") && Shows("MultisignView.qml");
    }
    //! Opens the Multisign page over the view on show.
    bool OpenPage()
    {
        return QMetaObject::invokeMethod(Main(), "openPage", Q_ARG(QVariant, QVariant(QStringLiteral("MultisignView.qml")))) &&
               Shows("MultisignView.qml");
    }
    //! Pumps until the running action has ended.
    bool Ended()
    {
        return qml_test::PumpUntil([this] { return !adapter().busy(); }, qml_test::WAIT_BOUND);
    }
    qt_test::ScriptedWallet& wallet() { return static_cast<qt_test::ScriptedWallet&>(models.wallet()); }
    //! Puts the node in sync with the network and waits for the front end's
    //! status to say so.
    bool BringInSync()
    {
        const int64_t now =
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        models.node.m_node_count = 8;
        models.pushTip(100, now - 60);
        emit models.client.numConnectionsChanged(8);
        emit models.client.numBlocksChanged(100, 100);
        return qml_test::PumpUntil([this] { return fe.provider().clientStatus().inSync(); }, qml_test::WAIT_BOUND);
    }
    PsgtWorkbench& adapter() { return fe.provider().psgtWorkbench(); }

    NoQuitOnLastWindow no_quit;
    Pool pool;
    qt_test::FakeLatch latch;
    qml_test::ModelHarness models;
    // Joins the global pool, so no pooled read outlives the fakes.
    qml_test::ScopeExit reap{[] { QThreadPool::globalInstance()->waitForDone(); }};
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe;
    qml_test::ScopeExit detach{[this] {
        latch.open = true;
        fe.detachModels();
    }};
};

} // namespace

void QmlPsgtWorkbenchTests::initTestCase()
{
    // The tests that build OptionsModel by hand keep its settings out of the
    // user's store, as the Qt tests' OptionsModelTests does.
    m_prev_organization = QCoreApplication::organizationName();
    m_prev_application = QCoreApplication::applicationName();
    m_prev_format = QSettings::defaultFormat();

    m_settings_root = std::make_unique<QTemporaryDir>();
    QVERIFY(m_settings_root->isValid());

    QCoreApplication::setOrganizationName(QStringLiteral("GridcoinTest"));
    QCoreApplication::setApplicationName(QStringLiteral("psgtworkbenchtests"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_settings_root->path());

    SelectParams(CBaseChainParams::REGTEST);
}

void QmlPsgtWorkbenchTests::cleanupTestCase()
{
    QSettings::setDefaultFormat(m_prev_format);
    QCoreApplication::setOrganizationName(m_prev_organization);
    QCoreApplication::setApplicationName(m_prev_application);
    m_settings_root.reset();
}

void QmlPsgtWorkbenchTests::init()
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

void QmlPsgtWorkbenchTests::cleanup()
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

void QmlPsgtWorkbenchTests::describeUnchanged()
{
    interfaces::PSGTDescription d;
    d.txid = "txid";
    d.version = 2;
    d.time = 1700000000;
    d.lock_time = 7;
    d.signed_input_count = 1;

    d.inputs.resize(4);
    for (std::size_t i = 0; i < d.inputs.size(); ++i) {
        d.inputs[i].prevout_hash = std::string("hash") + static_cast<char>('0' + i);
        d.inputs[i].prevout_n = static_cast<uint32_t>(i);
        // Only the first input has no metadata.
        d.inputs[i].has_metadata = i > 0;
    }
    d.inputs[1].amount_state = interfaces::PSGTInputAmountState::HAVE;
    d.inputs[1].amount = 150000000;
    d.inputs[1].sig_state = interfaces::PSGTInputSigState::UNSIGNED;
    d.inputs[1].has_redeem = true;
    d.inputs[1].p2sh_address = "image1";
    d.inputs[1].p2sh_hash_hex = "aa";
    d.inputs[1].is_multisig = true;
    d.inputs[1].multisig_m = 2;
    d.inputs[1].multisig_n = 3;
    d.inputs[2].amount_state = interfaces::PSGTInputAmountState::MISMATCH;
    d.inputs[2].sig_state = interfaces::PSGTInputSigState::PARTIAL;
    d.inputs[2].partial_sig_count = 2;
    d.inputs[2].has_redeem = true;
    d.inputs[2].p2sh_address = "image2";
    d.inputs[2].p2sh_hash_hex = "bb";
    d.inputs[3].amount_state = interfaces::PSGTInputAmountState::NOT_LOADED;
    d.inputs[3].sig_state = interfaces::PSGTInputSigState::FINALIZED;

    d.outputs.resize(3);
    d.outputs[1].is_standard = true;
    d.outputs[1].destinations = {"addr1"};
    d.outputs[1].n_required = 1;
    d.outputs[1].amount = 1234567890123;
    d.outputs[2].is_standard = true;
    d.outputs[2].destinations = {"addr2", "addr3"};
    d.outputs[2].n_required = 2;
    d.outputs[2].amount = 100000000;

    const QString expected = Thin("Transaction id: txid\n"
                                  "Version: 2   Time: 1700000000   Locktime: 7\n"
                                  "Inputs: 4   Outputs: 3\n"
                                  "\n"
                                  "Inputs:\n"
                                  "  [0] hash0:0   (prev tx not loaded)   no metadata\n"
                                  "  [1] hash1:1   1.50 GRC   unsigned\n"
                                  "        multisig 2-of-3   image P2SH:image1 (hash aa)\n"
                                  "  [2] hash2:2   (prev tx mismatch)   2 partial sig(s)\n"
                                  "        image P2SH:image2 (hash bb)\n"
                                  "  [3] hash3:3   (prev tx not loaded)   finalized\n"
                                  "\n"
                                  "Outputs:\n"
                                  "  [0] (non-standard)   0.00 GRC\n"
                                  "  [1] addr1   12~345.67890123 GRC\n"
                                  "  [2] 2-of-2 [addr2, addr3]   1.00 GRC\n"
                                  "\n"
                                  "Signed inputs: 1/4   Complete: no\n");
    QCOMPARE(MultisignPSGTDialog::DescribePSGT(d, BitcoinUnits::BTC), expected);

    d.signed_input_count = 4;
    d.complete = true;
    const QString complete = MultisignPSGTDialog::DescribePSGT(d, BitcoinUnits::BTC);
    QVERIFY2(complete.endsWith(QStringLiteral("\nSigned inputs: 4/4   Complete: yes\n")), qPrintable(complete));
}

void QmlPsgtWorkbenchTests::describeAbove2p53()
{
    interfaces::PSGTDescription d;
    d.inputs.resize(1);
    d.inputs[0].has_metadata = true;
    d.inputs[0].amount_state = interfaces::PSGTInputAmountState::HAVE;
    d.inputs[0].amount = ABOVE_2P53;
    d.outputs.resize(1);
    d.outputs[0].amount = ABOVE_2P53;

    const QString report = MultisignPSGTDialog::DescribePSGT(d, BitcoinUnits::BTC);
    QCOMPARE(report.count(Thin("90~071~992.54740993 GRC")), 2);
}

void QmlPsgtWorkbenchTests::dialogUsesTheSameTexts()
{
    qml_test::ModelHarness models;
    Pool pool;
    pool.m_description.outputs.resize(1);
    pool.m_description.outputs[0].amount = 150000000;
    MultisignPSGTDialog dialog;
    dialog.setPSGTPoolContext(&pool);
    QPlainTextEdit* input = dialog.findChild<QPlainTextEdit*>(QStringLiteral("psgtInEdit"));
    QPlainTextEdit* cosigners = dialog.findChild<QPlainTextEdit*>(QStringLiteral("combineInEdit"));
    QPlainTextEdit* report = dialog.findChild<QPlainTextEdit*>(QStringLiteral("decodedView"));
    QPlainTextEdit* result = dialog.findChild<QPlainTextEdit*>(QStringLiteral("resultOutEdit"));
    QLabel* status = dialog.findChild<QLabel*>(QStringLiteral("statusLabel"));
    QPushButton* inspect = dialog.findChild<QPushButton*>(QStringLiteral("inspectButton"));
    QPushButton* combine = dialog.findChild<QPushButton*>(QStringLiteral("combineButton"));
    QVERIFY(input && cosigners && report && result && status && inspect && combine);

    // Nothing to work on, and text that is no base64.
    input->setPlainText(QStringLiteral(" \n "));
    inspect->click();
    QCOMPARE(status->text(), Tr("Paste a base64 PSGT first."));
    input->setPlainText(QStringLiteral("!!!!"));
    inspect->click();
    QCOMPARE(status->text(), Tr("Could not decode PSGT: %1").arg(Tr("invalid base64")));
    QVERIFY(pool.log().empty());

    // The amounts: in GRC without a wallet, then in the unit the user chose.
    input->setPlainText(B64("A"));
    inspect->click();
    QVERIFY2(report->toPlainText().startsWith(ReportStart("A")), qPrintable(report->toPlainText()));
    QVERIFY2(report->toPlainText().contains(QStringLiteral("   1.50 GRC\n")), qPrintable(report->toPlainText()));
    QVERIFY(models.options.setData(models.options.index(OptionsModel::DisplayUnit),
                                   QVariant(static_cast<int>(BitcoinUnits::mBTC)), Qt::EditRole));
    dialog.setModel(&models.wallet_model);
    inspect->click();
    QVERIFY2(report->toPlainText().contains(BitcoinUnits::formatWithUnit(BitcoinUnits::mBTC, 150000000)),
             qPrintable(report->toPlainText()));

    // The co-signers' lines: one that is no base64, then a good one with blank
    // lines around it.
    cosigners->setPlainText(B64("B") + QStringLiteral("\n!!!!"));
    combine->click();
    QCOMPARE(status->text(), Tr("Could not decode a co-signer PSGT: %1").arg(Tr("invalid base64")));
    QCOMPARE(pool.count(Method::Combine), 0);
    pool.m_combine.ok = true;
    pool.clearLog();
    cosigners->setPlainText(QStringLiteral("\n  \n") + B64("B") + QStringLiteral("\n \n"));
    combine->click();
    QCOMPARE(status->text(), Tr("Combined %1 PSGT(s).").arg(2));
    QVERIFY(pool.log().at(1).psgts == std::vector<interfaces::PSGTBytes>({Pool::Bytes("A"), Pool::Bytes("B")}));
    QCOMPARE(input->toPlainText(), B64("COMBINED"));
    QCOMPARE(result->toPlainText(), B64("COMBINED"));
    QVERIFY2(report->toPlainText().startsWith(ReportStart("COMBINED")), qPrintable(report->toPlainText()));
}

void QmlPsgtWorkbenchTests::inputErrors()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::inputErrors");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();

    // Nothing to work on, and text that is no base64: told at once, no call.
    for (const QString& empty : {QString(), QStringLiteral(" \n\t")}) {
        adapter.setInput(empty);
        QVERIFY(!adapter.inspect());
        QCOMPARE(adapter.statusText(), Tr("Paste a base64 PSGT first."));
        QVERIFY(adapter.statusIsError());
    }
    adapter.setInput(QStringLiteral("!!!!"));
    QVERIFY(!adapter.inspect());
    QCOMPARE(adapter.statusText(), Tr("Could not decode PSGT: %1").arg(Tr("invalid base64")));
    QVERIFY(adapter.statusIsError());
    QVERIFY(!adapter.busy());
    // A call posted all the same would run before the probe.
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QVERIFY(h.pool.log().empty());

    // Spaces and line breaks inside the base64 are accepted.
    QString text = B64("first psgt");
    text.insert(8, QLatin1Char('\n'));
    text.insert(4, QLatin1Char(' '));
    adapter.setInput(QStringLiteral("  ") + text + QStringLiteral("\n"));
    QVERIFY(adapter.inspect());
    QVERIFY(h.Ended());
    QCOMPARE(h.pool.count(Method::Decode), 1);
    QVERIFY(h.pool.log().front().psgts.front() == Pool::Bytes("first psgt"));
    QVERIFY(!adapter.statusIsError());

    // Bytes the node refuses.
    h.pool.clearLog();
    h.pool.m_decode_error = "bad magic";
    QVERIFY(adapter.inspect());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), Tr("Could not decode PSGT: %1").arg(QStringLiteral("bad magic")));
    QVERIFY(adapter.statusIsError());
    QVERIFY(h.pool.methods() == Methods({Method::Decode}));

    // Without a node there is nothing to ask.
    adapter.detach();
    QVERIFY(!adapter.inspect());
    QCOMPARE(adapter.statusText(), Tr("PSGT support is not available."));
    QVERIFY(adapter.statusIsError());
    QVERIFY(!adapter.sign());
    QVERIFY(!adapter.combine());
    QVERIFY(!adapter.submitToPool());
    QVERIFY(!adapter.finalize());
    QVERIFY(!adapter.busy());
}

void QmlPsgtWorkbenchTests::foreignCharactersRefused()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::foreignCharactersRefused");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();

    // A character base64 does not have makes the text invalid, with a Latin-1
    // byte or without one, at the end or with more text after it: nothing may
    // be left out.
    for (const QString& foreign : {QStringLiteral("#"), QString(QChar(0x2603))}) {
        for (const QString& tail : {QString(), QStringLiteral("QUJD")}) {
            const QString text = B64("ABC") + foreign + tail;
            std::vector<unsigned char> bytes;
            QVERIFY2(!MultisignPSGTDialog::DecodePSGTText(text, bytes), qPrintable(text));
            adapter.setInput(text);
            QVERIFY2(!adapter.inspect(), qPrintable(text));
            QCOMPARE(adapter.statusText(), Tr("Could not decode PSGT: %1").arg(Tr("invalid base64")));
        }
    }
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QVERIFY(h.pool.log().empty());
}

void QmlPsgtWorkbenchTests::inspectIsReadOnly()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::inspectIsReadOnly");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    h.pool.m_description.inputs.resize(2);
    h.pool.m_description.outputs.resize(1);
    h.pool.m_has_signature = true;
    QVERIFY(h.options.setData(h.options.index(OptionsModel::DisplayUnit),
                              QVariant(static_cast<int>(BitcoinUnits::mBTC)), Qt::EditRole));

    const QString typed = QStringLiteral("QU\nJD\n");
    adapter.setInput(typed);
    QSignalSpy input_changed(&adapter, &PsgtWorkbench::inputChanged);
    QVERIFY(adapter.inspect());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.input(), typed);
    QCOMPARE(input_changed.count(), 0);
    QCOMPARE(adapter.result(), QString());
    QCOMPARE(adapter.statusText(), Tr("Decoded %1 input(s), %2 output(s).").arg(2).arg(1));
    QVERIFY2(adapter.report().startsWith(Tr("Transaction id: %1\n").arg(QStringLiteral("ABC"))), qPrintable(adapter.report()));
    QVERIFY2(adapter.report().endsWith(Tr("This wallet's signature present: %1\n").arg(Tr("yes"))),
             qPrintable(adapter.report()));
    // The amounts are in the unit the user chose.
    QVERIFY2(adapter.report().contains(QStringLiteral("0.00 mGRC")), qPrintable(adapter.report()));

    // An edit that changes nothing is not told.
    adapter.setInput(typed);
    QCOMPARE(input_changed.count(), 0);

    // Without options they are in GRC.
    adapter.attach(h.pool, nullptr, h.fe.callRunner());
    QVERIFY(adapter.inspect());
    QVERIFY(h.Ended());
    QVERIFY2(adapter.report().contains(QStringLiteral("0.00 GRC")), qPrintable(adapter.report()));

    // A PSGT this wallet has not signed is not told as signed.
    h.pool.m_has_signature = false;
    QVERIFY(adapter.inspect());
    QVERIFY(h.Ended());
    QVERIFY2(adapter.report().endsWith(Tr("This wallet's signature present: %1\n").arg(Tr("no"))),
             qPrintable(adapter.report()));
}

void QmlPsgtWorkbenchTests::editDropsReport()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::editDropsReport");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    adapter.setInput(B64("A"));
    QVERIFY(adapter.inspect());
    QVERIFY(h.Ended());
    const QString report = adapter.report();
    QVERIFY2(report.startsWith(ReportStart("A")), qPrintable(report));

    // The same text again and the co-signers' box are no edit of the input.
    adapter.setInput(B64("A"));
    adapter.setCosigners(B64("B"));
    QCOMPARE(adapter.report(), report);

    // Another text empties it, before the input is told as changed.
    QSignalSpy report_changed(&adapter, &PsgtWorkbench::reportChanged);
    QString seen = report;
    connect(&adapter, &PsgtWorkbench::inputChanged, &adapter, [&] { seen = adapter.report(); });
    adapter.setInput(B64("B"));
    QCOMPARE(adapter.input(), B64("B"));
    QCOMPARE(adapter.report(), QString());
    QCOMPARE(seen, QString());
    QCOMPARE(report_changed.count(), 1);

    // The next action that describes the PSGT brings it back.
    QVERIFY(adapter.inspect());
    QVERIFY(h.Ended());
    QVERIFY2(adapter.report().startsWith(ReportStart("B")), qPrintable(adapter.report()));
}

void QmlPsgtWorkbenchTests::signAsksFirst()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::signAsksFirst");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    h.wallet.setLockState(true, true, false);
    h.pool.m_sign.ok = true;
    h.pool.m_sign.complete = true;
    h.pool.m_sign.signed_now = 1;
    QSignalSpy unlock(&h.gate(), &WalletOpGate::unlockRequested);
    adapter.setInput(B64("A"));

    // A PSGT the node refuses asks for no passphrase.
    h.pool.m_decode_error = "bad magic";
    QVERIFY(adapter.sign());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), Tr("Could not decode PSGT: %1").arg(QStringLiteral("bad magic")));
    // The gate's wallet read would run before the probe, and its prompt come
    // before the probe's delivery.
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QCOMPARE(unlock.count(), 0);
    QVERIFY(h.wallet.log().empty());
    h.pool.m_decode_error.clear();
    h.pool.clearLog();

    // The prompt comes before the signing.
    QVERIFY(adapter.sign());
    QVERIFY(qml_test::PumpUntil([&] { return unlock.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QVERIFY(h.pool.methods() == Methods({Method::Decode}));
    QVERIFY(adapter.busy());
    QVERIFY(h.gate().answerUnlock(LastId(unlock), QString::fromStdString(PASSPHRASE)));
    QVERIFY(h.Ended());
    QVERIFY(h.pool.methods() == Methods({Method::Decode, Method::Sign, Method::Describe, Method::HasSignature}));
    QCOMPARE(h.wallet.beginCalls(), 1);
    for (const qt_test::ScriptedWallet::Call& call : h.wallet.log()) {
        if (call.method != qt_test::ScriptedWallet::Method::BeginElevation) continue;
        QVERIFY(call.kind == CapabilityKind::SignPSGT);
    }
    QCOMPARE(adapter.input(), B64("SIGNED"));
    QCOMPARE(adapter.result(), B64("SIGNED"));

    // The authorisation ends with the action.
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QCOMPARE(h.wallet.endCalls(), 1);
    QVERIFY(!h.gate().busy());
}

void QmlPsgtWorkbenchTests::signBusyAndCancelled()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::signBusyAndCancelled");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    h.wallet.setLockState(true, true, false);
    adapter.setInput(B64("A"));
    QSignalSpy unlock(&h.gate(), &WalletOpGate::unlockRequested);
    QSignalSpy finished(&adapter, &PsgtWorkbench::actionFinished);

    // Another prompt holds the latch: the wallet is not called, and nothing is
    // signed.
    WalletPromptLatch& latch = h.fe.provider().walletPromptLatch();
    QVERIFY(latch.tryAcquire(Owner::Security));
    QVERIFY(adapter.sign());
    const bool ended = h.Ended();
    latch.release(Owner::Security);
    QVERIFY(ended);
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QCOMPARE(adapter.statusText(), BusyMessage());
    QVERIFY(adapter.statusIsError());
    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.at(0).at(1).toString(), BusyMessage());
    QVERIFY(h.wallet.log().empty());
    QVERIFY(h.pool.methods() == Methods({Method::Decode}));

    // A cancelled prompt.
    QVERIFY(adapter.sign());
    QVERIFY(qml_test::PumpUntil([&] { return unlock.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(h.gate().cancelUnlock(LastId(unlock)));
    QVERIFY(h.Ended());
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QCOMPARE(adapter.statusText(), Tr("Wallet unlock was cancelled."));
    QVERIFY(adapter.statusIsError());
    QCOMPARE(finished.count(), 2);
    QCOMPARE(h.pool.count(Method::Sign), 0);
    QCOMPARE(adapter.input(), B64("A"));

    // The next try asks again.
    QVERIFY(adapter.sign());
    QVERIFY(qml_test::PumpUntil([&] { return unlock.count() == 2; }, qml_test::WAIT_BOUND));
    QVERIFY(h.gate().cancelUnlock(LastId(unlock)));
    QVERIFY(h.Ended());
}

void QmlPsgtWorkbenchTests::signOutcomes()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::signOutcomes");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    interfaces::PSGTSignResult& sign = h.pool.m_sign;
    const auto signed_text = [](int count, bool complete) {
        return Tr("Signed %1 input(s) with this wallet. Complete: %2.").arg(count).arg(complete ? Tr("yes") : Tr("no"));
    };

    // Failed: the texts stay as they were.
    sign.error = "no wallet";
    adapter.setInput(B64("A"));
    QVERIFY(adapter.sign());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), Tr("Signing failed: %1").arg(QStringLiteral("no wallet")));
    QVERIFY(adapter.statusIsError());
    QCOMPARE(adapter.input(), B64("A"));
    QCOMPARE(adapter.result(), QString());
    QCOMPARE(adapter.report(), QString());
    QVERIFY(h.pool.methods() == Methods({Method::Decode, Method::Sign}));

    // Inputs that lack data.
    sign = interfaces::PSGTSignResult{};
    sign.ok = true;
    sign.signed_now = 1;
    sign.needs_data = 2;
    QVERIFY(adapter.sign());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(),
             signed_text(1, false) +
                 QStringLiteral(" 2 input(s) still need a previous transaction or redeem script before they can be signed."));
    QVERIFY(adapter.statusIsError());

    // Inputs the wallet could not sign are an error, complete or not.
    sign = interfaces::PSGTSignResult{};
    sign.ok = true;
    sign.complete = true;
    sign.could_not_sign = 3;
    QVERIFY(adapter.sign());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(),
             signed_text(0, true) + QStringLiteral(" 3 input(s) the wallet holds keys for could not be signed."));
    QVERIFY(adapter.statusIsError());

    // Both kinds: each is told.
    sign = interfaces::PSGTSignResult{};
    sign.ok = true;
    sign.needs_data = 2;
    sign.could_not_sign = 3;
    QVERIFY(adapter.sign());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(),
             signed_text(0, false) +
                 QStringLiteral(" 2 input(s) still need a previous transaction or redeem script before they can be signed."
                                " 3 input(s) the wallet holds keys for could not be signed."));

    // Signed, with signatures of others still missing.
    sign = interfaces::PSGTSignResult{};
    sign.ok = true;
    sign.signed_now = 1;
    QVERIFY(adapter.sign());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), signed_text(1, false));
    QVERIFY(adapter.statusIsError());

    // Complete.
    sign.complete = true;
    sign.signed_now = 2;
    QVERIFY(adapter.sign());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), signed_text(2, true));
    QVERIFY(!adapter.statusIsError());
}

void QmlPsgtWorkbenchTests::callsOffGuiThread()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::callsOffGuiThread");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    h.pool.m_status.active = true;
    h.pool.m_has_signature = true;
    h.pool.m_sign.ok = true;
    h.pool.m_combine.ok = true;
    h.pool.m_submit.decoded = true;
    adapter.setInput(B64("A"));
    adapter.setCosigners(B64("B"));

    QVERIFY(adapter.inspect());
    QVERIFY(h.Ended());
    QVERIFY(adapter.sign());
    QVERIFY(h.Ended());
    QVERIFY(adapter.combine());
    QVERIFY(h.Ended());
    QVERIFY(adapter.submitToPool());
    QVERIFY(h.Ended());
    QVERIFY(adapter.finalize());
    QVERIFY(h.Ended());
    QVERIFY(adapter.load(Pool::Bytes("C")));
    QVERIFY(h.Ended());

    for (Method method : {Method::Decode, Method::Describe, Method::Sign, Method::Combine, Method::PoolStatus,
                          Method::HasSignature, Method::Submit, Method::Finalize}) {
        QVERIFY2(h.pool.count(method) > 0, qPrintable(QStringLiteral("method %1 was not called").arg(static_cast<int>(method))));
    }
    const std::vector<Pool::Call> calls = h.pool.log();
    for (const Pool::Call& call : calls) {
        const QString what = QStringLiteral("method %1").arg(static_cast<int>(call.method));
        QVERIFY2(call.thread != std::this_thread::get_id(), qPrintable(what + QStringLiteral(" ran on the GUI thread")));
        QVERIFY2(call.thread == calls.front().thread, qPrintable(what + QStringLiteral(" ran off the serial lane")));
    }
}

void QmlPsgtWorkbenchTests::callsTakeTheDecodedPsgt()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::callsTakeTheDecodedPsgt");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    h.pool.m_sign.ok = true;
    h.pool.m_combine.ok = true;
    h.pool.m_status.active = true;
    h.pool.m_has_signature = true;
    h.pool.m_submit.decoded = true;
    h.pool.m_canonical = "NODE";
    adapter.setCosigners(B64("B"));

    // The PSGTs each call was given, joined with "+".
    const auto given = [&h] {
        QStringList calls;
        for (const Pool::Call& call : h.pool.log()) {
            QStringList psgts;
            for (const interfaces::PSGTBytes& psgt : call.psgts) {
                psgts << QString::fromStdString(std::string(psgt.begin(), psgt.end()));
            }
            calls << psgts.join(QLatin1Char('+'));
        }
        h.pool.clearLog();
        return calls;
    };

    // Every step after the decode works on the node's own form of the input.
    adapter.setInput(B64("typed 1"));
    QVERIFY(adapter.inspect());
    QVERIFY(h.Ended());
    QCOMPARE(given(), QStringList({"typed 1", "NODE", "NODE"}));

    // And every action reads the input as it is now: neither the PSGT last
    // inspected nor the one in the result.
    adapter.setInput(B64("typed 2"));
    QVERIFY(adapter.sign());
    QVERIFY(h.Ended());
    QCOMPARE(given(), QStringList({"typed 2", "NODE", "SIGNED", "SIGNED"}));
    adapter.setInput(B64("typed 3"));
    QVERIFY(adapter.combine());
    QVERIFY(h.Ended());
    QCOMPARE(given(), QStringList({"typed 3", "NODE+B", "COMBINED", "COMBINED"}));
    adapter.setInput(B64("typed 4"));
    QVERIFY(adapter.submitToPool());
    QVERIFY(h.Ended());
    QCOMPARE(given(), QStringList({"typed 4", "", "NODE", "NODE"}));
    adapter.setInput(B64("typed 5"));
    QVERIFY(adapter.finalize());
    QVERIFY(h.Ended());
    QCOMPARE(given(), QStringList({"typed 5", "NODE", "NODE", "NODE"}));
}

void QmlPsgtWorkbenchTests::outcomeBeforeTheSignal()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::outcomeBeforeTheSignal");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    h.pool.m_sign.ok = true;
    h.pool.m_combine.ok = true;
    h.pool.m_finalize.complete = true;
    h.pool.m_finalize.raw_tx_hex = "0123abcd";

    // What the page shows, and whether it is busy, at each actionFinished(),
    // and the status line at each end of busy.
    std::vector<Shown> at_end;
    std::vector<bool> busy_at_end;
    QStringList titles;
    QStringList texts;
    QStringList status_when_idle;
    QObject::connect(&adapter, &PsgtWorkbench::actionFinished, &adapter,
                     [&](const QString& title, const QString& text) {
                         at_end.emplace_back(adapter);
                         busy_at_end.push_back(adapter.busy());
                         titles << title;
                         texts << text;
                     });
    QObject::connect(&adapter, &PsgtWorkbench::busyChanged, &adapter, [&] {
        if (!adapter.busy()) status_when_idle << adapter.statusText();
    });
    // The slots use this case's own variables.
    qml_test::ScopeExit cut([&adapter] { adapter.disconnect(); });

    adapter.setInput(B64("A"));
    adapter.setCosigners(B64("B"));
    const auto told = [&](bool started) {
        if (!started || !h.Ended() || at_end.empty()) return false;
        return at_end.back() == Shown(adapter) && !busy_at_end.back() &&
               titles.back() == Tr("Multisign (PSGT)") && texts.back() == adapter.statusText() &&
               !adapter.statusText().isEmpty() && status_when_idle.back() == adapter.statusText();
    };
    QVERIFY(told(adapter.sign()));
    QCOMPARE(at_end.back().result, B64("SIGNED"));
    QVERIFY(told(adapter.combine()));
    QCOMPARE(at_end.back().result, B64("COMBINED"));
    QVERIFY(told(adapter.finalize()));
    QCOMPARE(at_end.back().result, QStringLiteral("0123abcd"));
    QVERIFY(told(adapter.inspect()));
    QCOMPARE(at_end.size(), std::size_t{4});
    QCOMPARE(status_when_idle.size(), qsizetype(4));
}

void QmlPsgtWorkbenchTests::combine()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::combine");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    adapter.setInput(B64("A"));

    // No co-signer.
    adapter.setCosigners(QStringLiteral("\n  \n"));
    QVERIFY(adapter.combine());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), Tr("Add at least one co-signer PSGT to combine."));
    QVERIFY(adapter.statusIsError());

    // A line that is no base64.
    const QString bad_line = Tr("Could not decode a co-signer PSGT: %1").arg(Tr("invalid base64"));
    adapter.setCosigners(B64("B") + QStringLiteral("\n!!!!\n"));
    QVERIFY(adapter.combine());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), bad_line);
    QVERIFY(adapter.statusIsError());

    // The input's own fault is told first.
    h.pool.m_decode_error = "bad magic";
    QVERIFY(adapter.combine());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), Tr("Could not decode PSGT: %1").arg(QStringLiteral("bad magic")));
    h.pool.m_decode_error.clear();
    QCOMPARE(h.pool.count(Method::Combine), 0);

    // The node's refusals: without a reason, and with one.
    adapter.setCosigners(B64("B"));
    QVERIFY(adapter.combine());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), Tr("PSGTs do not refer to the same transaction."));
    QVERIFY(adapter.statusIsError());
    h.pool.m_combine.error = "bad magic";
    QVERIFY(adapter.combine());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), Tr("Could not decode a co-signer PSGT: %1").arg(QStringLiteral("bad magic")));
    QCOMPARE(adapter.input(), B64("A"));
    QCOMPARE(adapter.result(), QString());

    // A good pair, with blank lines around it.
    h.pool.m_combine = interfaces::PSGTCombineResult{};
    h.pool.m_combine.ok = true;
    h.pool.clearLog();
    adapter.setCosigners(QStringLiteral("\n") + B64("B") + QStringLiteral("\n   \n\n"));
    QVERIFY(adapter.combine());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), Tr("Combined %1 PSGT(s).").arg(2));
    QVERIFY(!adapter.statusIsError());
    QVERIFY(h.pool.methods() == Methods({Method::Decode, Method::Combine, Method::Describe, Method::HasSignature}));
    QVERIFY(h.pool.log().at(1).psgts == std::vector<interfaces::PSGTBytes>({Pool::Bytes("A"), Pool::Bytes("B")}));
    QCOMPARE(adapter.input(), B64("COMBINED"));
    QCOMPARE(adapter.result(), B64("COMBINED"));
    QVERIFY2(adapter.report().startsWith(ReportStart("COMBINED")), qPrintable(adapter.report()));

    // Two co-signers, in the order of their lines.
    adapter.setInput(B64("A"));
    adapter.setCosigners(B64("B") + QStringLiteral("\n") + B64("C"));
    h.pool.clearLog();
    QVERIFY(adapter.combine());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), Tr("Combined %1 PSGT(s).").arg(3));
    QVERIFY(h.pool.log().at(1).psgts ==
            std::vector<interfaces::PSGTBytes>({Pool::Bytes("A"), Pool::Bytes("B"), Pool::Bytes("C")}));
}

void QmlPsgtWorkbenchTests::submitOrder()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::submitOrder");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    adapter.setInput(B64("A"));

    // No pool: nothing else is asked.
    QVERIFY(adapter.submitToPool());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), Tr("The PSGT pool is unavailable: block v15 has not activated on "
                                      "this network, or this node is still syncing."));
    QVERIFY(adapter.statusIsError());
    QVERIFY(h.pool.methods() == Methods({Method::Decode, Method::PoolStatus}));

    // Not signed by this wallet: not submitted.
    h.pool.m_status.active = true;
    h.pool.clearLog();
    QVERIFY(adapter.submitToPool());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), Tr("Sign the PSGT with this wallet before submitting it to the pool."));
    QVERIFY(adapter.statusIsError());
    QVERIFY(h.pool.methods() == Methods({Method::Decode, Method::PoolStatus, Method::HasSignature}));

    // Submitted: each answer of the pool.
    h.pool.m_has_signature = true;
    h.pool.m_submit.decoded = true;
    h.pool.m_submit.error = "reason";
    const QString refused = Tr("The pool did not accept this PSGT: %1").arg(QStringLiteral("reason"));
    struct Case {
        interfaces::PSGTPoolAddStatus status;
        QString text;
        bool error;
    };
    const std::vector<Case> cases{
        {interfaces::PSGTPoolAddStatus::ACCEPTED_NEW, Tr("Submitted to the pool. Co-signers have been notified."), false},
        {interfaces::PSGTPoolAddStatus::ACCEPTED_REPLACEMENT,
         Tr("Submitted to the pool, superseding your earlier PSGT. Co-signers have been notified."), false},
        {interfaces::PSGTPoolAddStatus::DUPLICATE, refused, true},
        {interfaces::PSGTPoolAddStatus::REJECTED_POOL_FULL, refused, true},
        {interfaces::PSGTPoolAddStatus::REJECTED_NOT_BETTER, refused, true},
        {interfaces::PSGTPoolAddStatus::REJECTED_NOT_INITIATOR, refused, true},
    };
    for (const Case& test : cases) {
        h.pool.m_submit.add_status = test.status;
        h.pool.clearLog();
        QVERIFY(adapter.submitToPool());
        QVERIFY(h.Ended());
        QCOMPARE(adapter.statusText(), test.text);
        QCOMPARE(adapter.statusIsError(), test.error);
        QVERIFY(h.pool.methods() == Methods({Method::Decode, Method::PoolStatus, Method::HasSignature, Method::Submit}));
        QVERIFY(h.pool.log().back().psgts.front() == Pool::Bytes("A"));
    }

    // Refused before it reached the pool.
    h.pool.m_submit.add_status = interfaces::PSGTPoolAddStatus::ACCEPTED_NEW;
    h.pool.m_submit.validated = false;
    h.pool.m_submit.reject_text = "label";
    QVERIFY(adapter.submitToPool());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(),
             Tr("The pool rejected this PSGT (%1): %2").arg(QStringLiteral("label"), QStringLiteral("reason")));
    QVERIFY(adapter.statusIsError());
    h.pool.m_submit.decoded = false;
    QVERIFY(adapter.submitToPool());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), Tr("Could not decode PSGT: %1").arg(QStringLiteral("reason")));
    QVERIFY(adapter.statusIsError());
}

void QmlPsgtWorkbenchTests::finalize()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::finalize");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    // A signed PSGT is in the input and the result.
    h.pool.m_sign.ok = true;
    adapter.setInput(B64("A"));
    QVERIFY(adapter.sign());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.result(), B64("SIGNED"));

    // Incomplete, and refused with a reason: the result box keeps its text.
    QVERIFY(adapter.finalize());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), Tr("PSGT is not complete yet; cannot finalize."));
    QVERIFY(adapter.statusIsError());
    QCOMPARE(adapter.result(), B64("SIGNED"));
    h.pool.m_finalize.error = "bad magic";
    QVERIFY(adapter.finalize());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), Tr("Could not decode PSGT: %1").arg(QStringLiteral("bad magic")));
    QVERIFY(adapter.statusIsError());
    QCOMPARE(adapter.result(), B64("SIGNED"));

    // The report is then on the PSGT that could not be finalized.
    adapter.setInput(B64("other"));
    QVERIFY(adapter.finalize());
    QVERIFY(h.Ended());
    QVERIFY2(adapter.report().startsWith(ReportStart("other")), qPrintable(adapter.report()));
    adapter.setInput(B64("SIGNED"));
    QVERIFY(adapter.inspect());
    QVERIFY(h.Ended());

    // Complete: the hex is the result, and the input stays a PSGT.
    h.pool.m_finalize = interfaces::PSGTFinalizeResult{};
    h.pool.m_finalize.complete = true;
    h.pool.m_finalize.raw_tx_hex = "0123abcd";
    const QString report = adapter.report();
    QVERIFY2(report.startsWith(ReportStart("SIGNED")), qPrintable(report));
    QVERIFY(adapter.finalize());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(),
             Tr("Finalized. Raw transaction hex is ready to broadcast (e.g. via sendrawtransaction)."));
    QVERIFY(!adapter.statusIsError());
    QCOMPARE(adapter.result(), QStringLiteral("0123abcd"));
    QCOMPARE(adapter.input(), B64("SIGNED"));
    QCOMPARE(adapter.report(), report);
}

void QmlPsgtWorkbenchTests::copyAndClear()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::copyAndClear");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    QVERIFY(!adapter.copyResult());
    QCOMPARE(h.fe.provider().clipboard().lastText(), QString());

    h.pool.m_description.inputs.resize(2);
    h.pool.m_description.outputs.resize(1);
    adapter.setCosigners(QStringLiteral("others"));
    QSignalSpy finished(&adapter, &PsgtWorkbench::actionFinished);
    QVERIFY(adapter.load(Pool::Bytes("A")));
    QVERIFY(h.Ended());
    // A load is no action of the page: only the status line tells it.
    QCOMPARE(finished.count(), 0);
    QCOMPARE(adapter.statusText(), Tr("Decoded %1 input(s), %2 output(s).").arg(2).arg(1));
    QVERIFY(!adapter.statusIsError());
    QCOMPARE(adapter.cosigners(), QStringLiteral("others"));
    QCOMPARE(adapter.input(), B64("A"));
    QCOMPARE(adapter.result(), B64("A"));
    QVERIFY(!adapter.report().isEmpty());
    QVERIFY(!adapter.statusText().isEmpty());
    QVERIFY(adapter.copyResult());
    QCOMPARE(h.fe.provider().clipboard().lastText(), B64("A"));

    QVERIFY(adapter.clear());
    QCOMPARE(adapter.input(), QString());
    QCOMPARE(adapter.cosigners(), QString());
    QCOMPARE(adapter.report(), QString());
    QCOMPARE(adapter.result(), QString());
    QCOMPARE(adapter.statusText(), QString());
    QVERIFY(!adapter.statusIsError());

    // The clearing takes an error's mark with its text, and neither it nor the
    // copying needs the node.
    QVERIFY(adapter.load(Pool::Bytes("B")));
    QVERIFY(h.Ended());
    adapter.detach();
    QVERIFY(!adapter.inspect());
    QVERIFY(adapter.statusIsError());
    QVERIFY(adapter.copyResult());
    QCOMPARE(h.fe.provider().clipboard().lastText(), B64("B"));
    QVERIFY(adapter.clear());
    QCOMPARE(adapter.result(), QString());
    QCOMPARE(adapter.statusText(), QString());
    QVERIFY(!adapter.statusIsError());
}

void QmlPsgtWorkbenchTests::loadRefusals()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::loadRefusals");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    QVERIFY(adapter.load(Pool::Bytes("A")));
    QVERIFY(h.Ended());

    // No bytes: nothing changes.
    h.pool.clearLog();
    const Shown before(adapter);
    QVERIFY(!adapter.load({}));
    QVERIFY(!adapter.busy());
    QVERIFY(Shown(adapter) == before);

    // Bytes the node cannot describe are taken, and the status line says so.
    h.pool.m_describe_error = "bad magic";
    QVERIFY(adapter.load(Pool::Bytes("B")));
    QVERIFY(h.Ended());
    QCOMPARE(adapter.input(), B64("B"));
    QCOMPARE(adapter.statusText(), Tr("Could not decode PSGT: %1").arg(QStringLiteral("bad magic")));
    QVERIFY(adapter.statusIsError());
    QVERIFY(h.pool.methods() == Methods({Method::Describe, Method::HasSignature}));

    // Without a node: nothing changes, and no reason is given.
    adapter.detach();
    const Shown last(adapter);
    QVERIFY(!adapter.load(Pool::Bytes("C")));
    QVERIFY(!adapter.busy());
    QVERIFY(Shown(adapter) == last);
}

void QmlPsgtWorkbenchTests::loadRefusedWhileBusy()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::loadRefusedWhileBusy");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    h.wallet.setLockState(true, true, false);
    h.pool.m_sign.ok = true;
    h.pool.m_sign.complete = true;
    QSignalSpy unlock(&h.gate(), &WalletOpGate::unlockRequested);

    // Everything on the page is about A.
    QVERIFY(adapter.load(Pool::Bytes("A")));
    QVERIFY(h.Ended());
    QVERIFY(adapter.report().startsWith(Tr("Transaction id: %1\n").arg(QStringLiteral("A"))));

    qt_test::FakeLatch read_latch;
    qml_test::ScopeExit open_read([&] {
        read_latch.open = true;
        h.wallet.m_read_latch = nullptr;
        // The lane may still be inside the wait.
        SerialProbe(h.fe.callRunner());
    });
    h.wallet.m_read_latch = &read_latch;
    h.pool.hold(Method::Sign, h.latch);
    QVERIFY(adapter.sign());

    const auto refused = [&adapter] {
        const Shown before(adapter);
        if (!adapter.busy() || adapter.load(Pool::Bytes("B"))) return false;
        // The last status is gone, and the result can still be copied.
        if (!adapter.statusText().isEmpty() || adapter.statusIsError() || !adapter.copyResult()) return false;
        adapter.setInput(QStringLiteral("typed"));
        adapter.setCosigners(QStringLiteral("typed"));
        if (!adapter.cosigners().isEmpty()) return false;
        if (adapter.inspect() || adapter.sign() || adapter.combine() || adapter.submitToPool() || adapter.finalize() ||
            adapter.clear()) {
            return false;
        }
        qml_test::PumpFor(50ms);
        return adapter.busy() && Shown(adapter) == before && adapter.input() == B64("A");
    };

    // (1) The lock-state read is held.
    QVERIFY(qml_test::PumpUntil([&] { return h.wallet.lockStateCalls() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY2(refused(), "while the lock state is read");
    // (2) The prompt is open.
    read_latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return unlock.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY2(refused(), "while the prompt is open");
    // (3) The sign call is held.
    QVERIFY(h.gate().answerUnlock(LastId(unlock), QString::fromStdString(PASSPHRASE)));
    QVERIFY(qml_test::PumpUntil([&] { return h.pool.count(Method::Sign) == 1; }, qml_test::WAIT_BOUND));
    QVERIFY2(refused(), "while the PSGT is signed");

    h.latch.open = true;
    QVERIFY(h.Ended());
    // The node had the calls of the load and of the signing, and none of a
    // refused action, which could have waited behind the held ones.
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QVERIFY(h.pool.methods() == Methods({Method::Describe, Method::HasSignature, Method::Decode, Method::Sign,
                                         Method::Describe, Method::HasSignature}));
    QVERIFY(h.pool.log().back().psgts.front() == Pool::Bytes("SIGNED"));
    QCOMPARE(adapter.input(), B64("SIGNED"));
    QCOMPARE(adapter.result(), B64("SIGNED"));
    QVERIFY(adapter.report().startsWith(Tr("Transaction id: %1\n").arg(QStringLiteral("SIGNED"))));

    // Idle again: a load is taken.
    QVERIFY(adapter.load(Pool::Bytes("B")));
    QVERIFY(h.Ended());
    QCOMPARE(adapter.input(), B64("B"));
}

void QmlPsgtWorkbenchTests::detachWithCallRunning()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::detachWithCallRunning");
    // An inspection, whose one call is held.
    {
        Harness h;
        PsgtWorkbench& adapter = h.adapter();
        adapter.setInput(B64("A"));
        h.pool.hold(Method::Decode, h.latch);
        QVERIFY(adapter.inspect());
        QVERIFY(qml_test::PumpUntil([&] { return h.pool.count(Method::Decode) == 1; }, qml_test::WAIT_BOUND));
        QSignalSpy finished(&adapter, &PsgtWorkbench::actionFinished);
        QSignalSpy busy_changed(&adapter, &PsgtWorkbench::busyChanged);
        const Shown before(adapter);
        adapter.detach();
        QVERIFY(!adapter.busy());
        QCOMPARE(busy_changed.count(), 1);
        h.latch.open = true;
        QVERIFY(SerialProbe(h.fe.callRunner()));
        QCOMPARE(finished.count(), 0);
        QCOMPARE(busy_changed.count(), 1);
        QVERIFY(Shown(adapter) == before);
    }
    // A signing, of an unencrypted wallet: the gate's request still ends.
    {
        Harness h;
        PsgtWorkbench& adapter = h.adapter();
        h.pool.m_sign.ok = true;
        adapter.setInput(B64("A"));
        h.pool.hold(Method::Sign, h.latch);
        QVERIFY(adapter.sign());
        QVERIFY(qml_test::PumpUntil([&] { return h.pool.count(Method::Sign) == 1; }, qml_test::WAIT_BOUND));
        QSignalSpy finished(&adapter, &PsgtWorkbench::actionFinished);
        adapter.detach();
        const Shown before(adapter);
        h.latch.open = true;
        QVERIFY(SerialProbe(h.fe.callRunner()));
        QCOMPARE(finished.count(), 0);
        QVERIFY(Shown(adapter) == before);
        QVERIFY(!h.gate().busy());
    }
}

void QmlPsgtWorkbenchTests::detachBeforeTheSigning()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::detachBeforeTheSigning");
    // While the PSGT is decoded: the wallet is not asked for.
    {
        Harness h;
        PsgtWorkbench& adapter = h.adapter();
        h.wallet.setLockState(true, true, false);
        QSignalSpy unlock(&h.gate(), &WalletOpGate::unlockRequested);
        adapter.setInput(B64("A"));
        h.pool.hold(Method::Decode, h.latch);
        QVERIFY(adapter.sign());
        QVERIFY(qml_test::PumpUntil([&] { return h.pool.count(Method::Decode) == 1; }, qml_test::WAIT_BOUND));
        adapter.detach();
        h.latch.open = true;
        // First the decode's delivery, then the wallet read it could ask for.
        QVERIFY(SerialProbe(h.fe.callRunner()));
        QVERIFY(!h.gate().busy());
        QVERIFY(SerialProbe(h.fe.callRunner()));
        QVERIFY(h.wallet.log().empty());
        QCOMPARE(unlock.count(), 0);
    }
    // While the prompt is open: the passphrase given afterwards signs nothing,
    // and its authorisation ends.
    {
        Harness h;
        PsgtWorkbench& adapter = h.adapter();
        h.wallet.setLockState(true, true, false);
        QSignalSpy unlock(&h.gate(), &WalletOpGate::unlockRequested);
        QSignalSpy finished(&adapter, &PsgtWorkbench::actionFinished);
        adapter.setInput(B64("A"));
        QVERIFY(adapter.sign());
        QVERIFY(qml_test::PumpUntil([&] { return unlock.count() == 1; }, qml_test::WAIT_BOUND));
        adapter.detach();
        QVERIFY(!adapter.busy());
        const Shown before(adapter);
        QVERIFY(h.gate().answerUnlock(LastId(unlock), QString::fromStdString(PASSPHRASE)));
        QVERIFY(qml_test::PumpUntil([&] { return !h.gate().busy(); }, qml_test::WAIT_BOUND));
        QVERIFY(SerialProbe(h.fe.callRunner()));
        QCOMPARE(h.wallet.beginCalls(), 1);
        QCOMPARE(h.wallet.endCalls(), 1);
        QCOMPARE(h.pool.count(Method::Sign), 0);
        QCOMPARE(finished.count(), 0);
        QVERIFY(Shown(adapter) == before);
    }
    // The prompt cancelled afterwards tells nothing.
    {
        Harness h;
        PsgtWorkbench& adapter = h.adapter();
        h.wallet.setLockState(true, true, false);
        QSignalSpy unlock(&h.gate(), &WalletOpGate::unlockRequested);
        QSignalSpy finished(&adapter, &PsgtWorkbench::actionFinished);
        adapter.setInput(B64("A"));
        QVERIFY(adapter.sign());
        QVERIFY(qml_test::PumpUntil([&] { return unlock.count() == 1; }, qml_test::WAIT_BOUND));
        adapter.detach();
        QVERIFY(h.gate().cancelUnlock(LastId(unlock)));
        QVERIFY(!h.gate().busy());
        QCOMPARE(finished.count(), 0);
        QCOMPARE(adapter.statusText(), QString());
    }
}

void QmlPsgtWorkbenchTests::refusedAtQuit()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::refusedAtQuit");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    adapter.setInput(B64("A"));
    QSignalSpy finished(&adapter, &PsgtWorkbench::actionFinished);

    // The runner is closed: no action starts, and none is left running.
    h.fe.callRunner().close();
    QVERIFY(!adapter.inspect());
    QVERIFY(!adapter.busy());
    QVERIFY(!adapter.sign());
    QVERIFY(!adapter.busy());
    QVERIFY(!adapter.load(Pool::Bytes("B")));
    QVERIFY(!adapter.busy());
    QCOMPARE(adapter.input(), B64("A"));

    // The front end's detach takes the node away, and the texts stay.
    h.fe.detachModels();
    QCOMPARE(adapter.input(), B64("A"));
    QVERIFY(!adapter.inspect());
    QCOMPARE(adapter.statusText(), Tr("PSGT support is not available."));
    QCOMPARE(finished.count(), 0);
    QVERIFY(h.pool.log().empty());
}

void QmlPsgtWorkbenchTests::pageNavigation()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::pageNavigation");
    RootHarness h;
    QVERIFY2(h.Start(), "the root did not load");
    QObject* prompt = h.Item("outOfSyncPrompt");
    QVERIFY(prompt);
    QVERIFY(!h.fe.provider().clientStatus().inSync());

    // A page over the overview: the overview's tab stays marked.
    QVERIFY(QMetaObject::invokeMethod(h.Main(), "openPage", Q_ARG(QVariant, QVariant(QStringLiteral("MultisignView.qml")))));
    QVERIFY(h.Shows("MultisignView.qml"));
    QCOMPARE(h.MarkedTab(), 0);

    // Send while out of sync, answered No: the page stays, and the overview's
    // tab is marked again.
    QVERIFY(h.Select("SendView.qml"));
    QVERIFY(qml_test::PumpUntil([&] { return Visible(prompt); }, qml_test::WAIT_BOUND));
    QCOMPARE(h.MarkedTab(), 1);
    QVERIFY(Click(Child(prompt, "promptNo")));
    QVERIFY(qml_test::PumpUntil([&] { return !Visible(prompt); }, qml_test::WAIT_BOUND));
    qml_test::PumpFor(50ms);
    QVERIFY(h.Shows("MultisignView.qml"));
    QCOMPARE(h.MarkedTab(), 0);

    // A click on the marked tab leaves the page.
    QVERIFY(h.Select("OverviewView.qml"));
    QVERIFY(h.Shows("OverviewView.qml"));
    QCOMPARE(h.MarkedTab(), 0);

    // From Send and back, with no question on the way back.
    QVERIFY(h.Select("SendView.qml"));
    QVERIFY(qml_test::PumpUntil([&] { return Visible(prompt); }, qml_test::WAIT_BOUND));
    QVERIFY(Click(Child(prompt, "promptYes")));
    QVERIFY(h.Shows("SendView.qml"));
    QVERIFY(qml_test::PumpUntil([&] { return !Visible(prompt); }, qml_test::WAIT_BOUND));
    QVERIFY(h.OpenFromSend());
    QCOMPARE(h.MarkedTab(), 1);
    QVERIFY(Click(h.InView("backButton")));
    QVERIFY(h.Shows("SendView.qml"));
    QCOMPARE(h.MarkedTab(), 1);
    qml_test::PumpFor(50ms);
    QVERIFY(!Visible(prompt));
}

void QmlPsgtWorkbenchTests::lastTabStaysMarked()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::lastTabStaysMarked");
    RootHarness h;
    QVERIFY2(h.Start(), "the root did not load");
    QObject* prompt = h.Item("outOfSyncPrompt");
    QVERIFY(prompt);
    QVERIFY(!h.fe.provider().clientStatus().inSync());
    // Asks for Send, which a wallet that is out of sync questions, and answers.
    const auto ask_for_send = [&](const char* answer) {
        if (!h.Select("SendView.qml") || !qml_test::PumpUntil([&] { return Visible(prompt); }, qml_test::WAIT_BOUND)) return false;
        return Click(Child(prompt, answer)) && qml_test::PumpUntil([&] { return !Visible(prompt); }, qml_test::WAIT_BOUND);
    };

    // A page over the Receive tab. No to Send marks that tab again, not the
    // first one, and the page stays.
    QVERIFY(h.Select("ReceiveView.qml"));
    QVERIFY(h.Shows("ReceiveView.qml"));
    QCOMPARE(h.MarkedTab(), 2);
    QVERIFY(h.OpenPage());
    QCOMPARE(h.MarkedTab(), 2);
    QVERIFY(ask_for_send("promptNo"));
    QCOMPARE(h.MarkedTab(), 2);
    QVERIFY(h.Shows("MultisignView.qml"));

    // The page asked for again while it is on show: one step still leads back.
    QVERIFY(h.OpenPage());
    QVERIFY(Click(h.InView("backButton")));
    QVERIFY(h.Shows("ReceiveView.qml"));
    QCOMPARE(h.MarkedTab(), 2);

    // A tab chosen on the page ends the way back.
    QVERIFY(h.OpenPage());
    QVERIFY(h.Select("OverviewView.qml"));
    QVERIFY(h.Shows("OverviewView.qml"));
    QVERIFY(QMetaObject::invokeMethod(h.Main(), "goBack"));
    qml_test::PumpFor(50ms);
    QVERIFY(h.Shows("OverviewView.qml"));

    // Yes makes Send the last tab.
    QVERIFY(ask_for_send("promptYes"));
    QVERIFY(h.Shows("SendView.qml"));
    QVERIFY(h.OpenPage());
    QVERIFY(ask_for_send("promptNo"));
    QCOMPARE(h.MarkedTab(), 1);
    QVERIFY(h.Shows("MultisignView.qml"));
}

void QmlPsgtWorkbenchTests::textsSurvivePage()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::textsSurvivePage");
    RootHarness h;
    QVERIFY2(h.Start(), "the root did not load");
    QVERIFY(h.BringInSync());
    QVERIFY(h.Select("SendView.qml"));
    QVERIFY(h.Shows("SendView.qml"));
    QVERIFY(h.OpenFromSend());

    // The input and the co-signers' box are typed into; an action fills the
    // rest.
    QVERIFY(h.InView("psgtInput"));
    QVERIFY(h.InView("psgtInput")->setProperty("text", B64("A")));
    QCOMPARE(h.adapter().input(), B64("A"));
    h.pool.m_finalize.complete = true;
    h.pool.m_finalize.raw_tx_hex = "0123abcd";
    QVERIFY(Click(h.InView("inspectButton")));
    QVERIFY(qml_test::PumpUntil([&] { return !h.adapter().busy(); }, qml_test::WAIT_BOUND));
    QVERIFY(Click(h.InView("finalizeButton")));
    QVERIFY(qml_test::PumpUntil([&] { return !h.adapter().busy(); }, qml_test::WAIT_BOUND));
    QVERIFY(h.InView("psgtCosigners"));
    QVERIFY(h.InView("psgtCosigners")->setProperty("text", QStringLiteral("one\ntwo")));

    const QString report = Text(h.InView("psgtReport"));
    const QString status = Text(h.InView("statusLine"));
    QVERIFY(!report.isEmpty());
    QVERIFY(!status.isEmpty());
    QCOMPARE(Text(h.InView("psgtResult")), QStringLiteral("0123abcd"));

    QVERIFY(Click(h.InView("backButton")));
    QVERIFY(h.Shows("SendView.qml"));
    QVERIFY(h.OpenFromSend());
    QCOMPARE(Text(h.InView("psgtInput")), B64("A"));
    QCOMPARE(Text(h.InView("psgtCosigners")), QStringLiteral("one\ntwo"));
    QCOMPARE(Text(h.InView("psgtReport")), report);
    QCOMPARE(Text(h.InView("psgtResult")), QStringLiteral("0123abcd"));
    QCOMPARE(Text(h.InView("statusLine")), status);
}

void QmlPsgtWorkbenchTests::plainText()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::plainText");
    RootHarness h;
    QVERIFY2(h.Start(), "the root did not load");
    QVERIFY(QMetaObject::invokeMethod(h.Main(), "openPage", Q_ARG(QVariant, QVariant(QStringLiteral("MultisignView.qml")))));
    QVERIFY(h.Shows("MultisignView.qml"));

    h.pool.m_decode_error = "<b>bold</b>";
    h.adapter().setInput(B64("A"));
    QVERIFY(Click(h.InView("inspectButton")));
    QVERIFY(qml_test::PumpUntil([&] { return !h.adapter().busy(); }, qml_test::WAIT_BOUND));
    QObject* status = h.InView("statusLine");
    QVERIFY(status);
    QCOMPARE(Text(status), Tr("Could not decode PSGT: %1").arg(QStringLiteral("<b>bold</b>")));
    QCOMPARE(status->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));

    for (const char* box : {"psgtInput", "psgtReport", "psgtCosigners", "psgtResult"}) {
        QObject* area = h.InView(box);
        QVERIFY2(area, box);
        QVERIFY2(area->property("textFormat").toInt() == static_cast<int>(Qt::PlainText), box);
        // QQuickTextEdit::WrapMode has QTextOption's values.
        const QTextOption::WrapMode wrap = qstrcmp(box, "psgtReport") == 0 ? QTextOption::WrapAtWordBoundaryOrAnywhere : QTextOption::WrapAnywhere;
        QVERIFY2(area->property("wrapMode").toInt() == static_cast<int>(wrap), box);
        QCOMPARE(area->property("font").value<QFont>().family(), QFontInfo(GUIUtil::bitcoinAddressFont()).family());
    }

    // The main window's prompt for an outcome told after the page was left.
    QObject* prompt = h.Item("resultPrompt");
    QVERIFY(prompt);
    h.pool.hold(Method::Decode, h.latch);
    QVERIFY(Click(h.InView("inspectButton")));
    QVERIFY(Click(h.InView("backButton")));
    h.latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return Visible(prompt); }, qml_test::WAIT_BOUND));
    QCOMPARE(Text(prompt), Tr("Could not decode PSGT: %1").arg(QStringLiteral("<b>bold</b>")));
    QCOMPARE(prompt->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
}

void QmlPsgtWorkbenchTests::pageButtons()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::pageButtons");
    RootHarness h;
    h.wallet().setLockState(false, false, false);
    h.pool.m_description.outputs.resize(1);
    h.pool.m_description.outputs[0].amount = 150000000;
    h.pool.m_sign.ok = true;
    h.pool.m_sign.complete = true;
    h.pool.m_combine.ok = true;
    h.pool.m_status.active = true;
    h.pool.m_has_signature = true;
    h.pool.m_submit.decoded = true;
    h.pool.m_submit.add_status = interfaces::PSGTPoolAddStatus::ACCEPTED_NEW;
    h.pool.m_finalize.complete = true;
    h.pool.m_finalize.raw_tx_hex = "0123abcd";
    QVERIFY(h.models.options.setData(h.models.options.index(OptionsModel::DisplayUnit),
                                     QVariant(static_cast<int>(BitcoinUnits::mBTC)), Qt::EditRole));
    QVERIFY2(h.Start(), "the root did not load");
    QVERIFY(h.OpenPage());
    QObject* input = h.InView("psgtInput");
    QObject* cosigners = h.InView("psgtCosigners");
    QObject* report = h.InView("psgtReport");
    QObject* result = h.InView("psgtResult");
    QObject* copy = h.InView("copyButton");
    QVERIFY(input && cosigners && report && result && copy);
    QVERIFY(!Enabled(copy));

    // Clicks `button` and pumps until its action has ended; the calls it made.
    const auto calls = [&h](const char* button) {
        h.pool.clearLog();
        if (!Click(h.InView(button)) || !h.Ended()) return Methods();
        return h.pool.methods();
    };

    QVERIFY(Type(input, B64("A")));
    QVERIFY(calls("inspectButton") == Methods({Method::Decode, Method::Describe, Method::HasSignature}));
    QVERIFY2(Text(report).startsWith(ReportStart("A")), qPrintable(Text(report)));
    // The amounts are in the unit the user chose.
    QVERIFY2(Text(report).contains(BitcoinUnits::formatWithUnit(BitcoinUnits::mBTC, 150000000)), qPrintable(Text(report)));
    QVERIFY(!Enabled(copy));

    QVERIFY(calls("signButton") == Methods({Method::Decode, Method::Sign, Method::Describe, Method::HasSignature}));
    QCOMPARE(Text(input), B64("SIGNED"));
    QCOMPARE(Text(result), B64("SIGNED"));
    QVERIFY2(Text(report).startsWith(ReportStart("SIGNED")), qPrintable(Text(report)));
    QVERIFY(Enabled(copy));

    QVERIFY(calls("submitButton") == Methods({Method::Decode, Method::PoolStatus, Method::HasSignature, Method::Submit}));
    QCOMPARE(Text(h.InView("statusLine")), Tr("Submitted to the pool. Co-signers have been notified."));

    QVERIFY(Type(cosigners, B64("B")));
    QVERIFY(calls("combineButton") == Methods({Method::Decode, Method::Combine, Method::Describe, Method::HasSignature}));
    QCOMPARE(Text(input), B64("COMBINED"));
    QCOMPARE(Text(result), B64("COMBINED"));

    QVERIFY(calls("finalizeButton") == Methods({Method::Decode, Method::Finalize}));
    QCOMPARE(Text(result), QStringLiteral("0123abcd"));
    QCOMPARE(Text(input), B64("COMBINED"));

    // Neither the copying nor the clearing calls the node.
    h.pool.clearLog();
    QVERIFY(Click(copy));
    QCOMPARE(h.fe.provider().clipboard().lastText(), QStringLiteral("0123abcd"));
    QVERIFY(Click(h.InView("clearButton")));
    for (QObject* area : {input, cosigners, report, result}) QCOMPARE(Text(area), QString());
    QVERIFY(!Enabled(copy));
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QVERIFY(h.pool.log().empty());
}

void QmlPsgtWorkbenchTests::pageWhileBusy()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::pageWhileBusy");
    RootHarness h;
    QVERIFY2(h.Start(), "the root did not load");
    QVERIFY(h.OpenPage());
    QVERIFY(h.adapter().load(Pool::Bytes("A")));
    QVERIFY(h.Ended());

    // The first control that is not as it must be, or no text.
    const auto wrong = [&h](bool busy) {
        for (const char* name : {"inspectButton", "signButton", "submitButton", "finalizeButton", "clearButton",
                                 "combineButton"}) {
            QObject* button = h.InView(name);
            if (!button || Enabled(button) == busy) return QString::fromLatin1(name);
        }
        for (const char* name : {"psgtInput", "psgtCosigners"}) {
            QObject* area = h.InView(name);
            if (!area || ReadOnly(area) != busy) return QString::fromLatin1(name);
        }
        for (const char* name : {"psgtReport", "psgtResult"}) {
            if (!ReadOnly(h.InView(name))) return QString::fromLatin1(name);
        }
        for (const char* name : {"copyButton", "backButton"}) {
            if (!Enabled(h.InView(name))) return QString::fromLatin1(name);
        }
        return QString();
    };
    QCOMPARE(wrong(false), QString());

    h.pool.hold(Method::Decode, h.latch);
    QVERIFY(Click(h.InView("inspectButton")));
    QVERIFY(qml_test::PumpUntil([&] { return h.pool.count(Method::Decode) == 1; }, qml_test::WAIT_BOUND));
    QCOMPARE(wrong(true), QString());

    // Left and opened again, the page still shows the action running.
    QVERIFY(Click(h.InView("backButton")));
    QVERIFY(h.Shows("OverviewView.qml"));
    QVERIFY(h.OpenPage());
    QCOMPARE(wrong(true), QString());
    QCOMPARE(Text(h.InView("psgtInput")), B64("A"));

    h.latch.open = true;
    QVERIFY(h.Ended());
    QCOMPARE(wrong(false), QString());
    QVERIFY(Visible(h.InView("statusLine")));
}

void QmlPsgtWorkbenchTests::pageLabels()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::pageLabels");
    RootHarness h;
    QVERIFY2(h.Start(), "the root did not load");
    QVERIFY(h.BringInSync());
    QVERIFY(h.Select("SendView.qml"));
    QVERIFY(h.Shows("SendView.qml"));
    QObject* menu = h.InView("multisigMenu");
    QVERIFY(menu);
    QCOMPARE(Text(h.InView("multisigButton")), QStringLiteral("Multisig"));
    QQuickItem* first = nullptr;
    QVERIFY(QMetaObject::invokeMethod(menu, "itemAt", Q_RETURN_ARG(QQuickItem*, first), Q_ARG(int, 0)));
    QCOMPARE(Text(first), QStringLiteral("&Multisign (PSGT)..."));
    QVERIFY(h.OpenFromSend());

    // Each button with its own words, and no mark of a shortcut key.
    const struct {
        const char* name;
        const char* text;
        const char* hint;
    } buttons[] = {
        {"inspectButton", "Inspect", "Decode the PSGT and show its inputs, outputs and signing status"},
        {"signButton", "Sign with wallet", "Sign every input this wallet has keys for, then update the working PSGT"},
        {"submitButton", "Submit to pool",
         "Relay this PSGT to co-signers through the network PSGT pool (requires v15 and at least one of your signatures)"},
        {"finalizeButton", "Finalize \xE2\x86\x92 hex",
         "If fully signed, extract the completed raw transaction (hex) for broadcast"},
        {"clearButton", "Clear All", "Clear all fields"},
        {"combineButton", "Combine", "Merge the co-signers' PSGTs into the working PSGT (out-of-band)"},
        {"copyButton", "Copy", "Copy the result to the clipboard"},
    };
    for (const auto& button : buttons) {
        QObject* object = h.InView(button.name);
        QVERIFY2(object, button.name);
        QCOMPARE(Text(object), QString::fromUtf8(button.text));
        QCOMPARE(object->property("hint").toString(), QString::fromUtf8(button.hint));
    }
    const struct {
        const char* name;
        const char* placeholder;
    } boxes[] = {
        {"psgtInput", "Paste a base64 PSGT (e.g. from createpsgt)"},
        {"psgtReport", "Click \"Inspect\" to decode the PSGT"},
        {"psgtCosigners", "One base64 PSGT per line"},
    };
    for (const auto& box : boxes) {
        QObject* area = h.InView(box.name);
        QVERIFY2(area, box.name);
        QCOMPARE(area->property("placeholderText").toString(), QString::fromUtf8(box.placeholder));
    }

    // Each box comes after its own label.
    const QStringList labels_and_boxes{
        Tr("PSGT (base64):"), QStringLiteral("psgtInput"),
        Tr("Decoded:"), QStringLiteral("psgtReport"),
        Tr("Out-of-band: co-signers' PSGTs to combine (one base64 PSGT per line):"), QStringLiteral("psgtCosigners"),
        Tr("Result (signed PSGT base64, or finalized transaction hex):"), QStringLiteral("psgtResult"),
    };
    const QQuickItem* view = qobject_cast<QQuickItem*>(h.View());
    QVERIFY(view);
    std::vector<const QQuickItem*> items;
    Collect(view, items);
    QStringList found;
    for (const QQuickItem* item : items) {
        for (const QString& text : {item->objectName(), item->property("text").toString()}) {
            if (labels_and_boxes.contains(text)) found << text;
        }
    }
    QCOMPARE(found, labels_and_boxes);

    // A translation can put the mark in brackets, or show a "&".
    const auto unmarked = [&h](const char* text) {
        QVariant shown;
        QMetaObject::invokeMethod(h.View(), "mnemonicFree", Q_RETURN_ARG(QVariant, shown),
                                  Q_ARG(QVariant, QVariant(QString::fromLatin1(text))));
        return shown.toString();
    };
    QCOMPARE(unmarked("Inspect (&I)"), QStringLiteral("Inspect"));
    QCOMPARE(unmarked("Sign && &send"), QStringLiteral("Sign & send"));
}

void QmlPsgtWorkbenchTests::statusLineColor()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::statusLineColor");
    RootHarness h;
    QVERIFY2(h.Start(), "the root did not load");
    QVERIFY(h.OpenPage());
    QObject* status = h.InView("statusLine");
    QVERIFY(status);
    const QColor error = ThemeColor(status, "cCarminePink");
    const QColor plain = ThemeColor(status, "textColor");
    QVERIFY(error.isValid());
    QVERIFY(plain.isValid());
    QVERIFY(error != plain);
    QVERIFY(!Visible(status));

    QVERIFY(Click(h.InView("inspectButton")));
    QCOMPARE(Text(status), Tr("Paste a base64 PSGT first."));
    QVERIFY(Visible(status));
    QCOMPARE(status->property("color").value<QColor>(), error);

    QVERIFY(Type(h.InView("psgtInput"), B64("A")));
    QVERIFY(Click(h.InView("inspectButton")));
    QVERIFY(h.Ended());
    QCOMPARE(Text(status), Tr("Decoded %1 input(s), %2 output(s).").arg(0).arg(0));
    QVERIFY(Visible(status));
    QCOMPARE(status->property("color").value<QColor>(), plain);

    QVERIFY(Click(h.InView("clearButton")));
    QVERIFY(!Visible(status));
}

void QmlPsgtWorkbenchTests::pageSignsALockedWallet()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::pageSignsALockedWallet");
    GuiIpcWorker worker{GuiIpcWorker::Role::Modal};
    RootHarness h;
    h.wallet().setPassphrase(PASSPHRASE);
    h.wallet().setLockState(true, true, false);
    h.pool.m_sign.ok = true;
    h.pool.m_sign.complete = true;
    h.pool.m_sign.signed_now = 1;
    QVERIFY2(h.Start(), "the root did not load");
    QVERIFY(h.OpenPage());
    QObject* dialog = h.Item("unlockDialog");
    QVERIFY(dialog);
    QVERIFY(Type(h.InView("psgtInput"), B64("A")));

    // A locked wallet keeps nobody from asking to sign.
    QVERIFY(qml_test::PumpUntil(
        [&] { return h.fe.provider().walletSummary().encryptionStatus() == WalletSummary::Locked; }, qml_test::WAIT_BOUND));
    QVERIFY(Enabled(h.InView("signButton")));

    // Cancelled in the unlock dialog: nothing is signed, and the page says so.
    QVERIFY(Click(h.InView("signButton")));
    QVERIFY2(qml_test::PumpUntil([&] { return Visible(dialog); }, qml_test::WAIT_BOUND), "no passphrase was asked for");
    QVERIFY(!Enabled(h.InView("signButton")));
    QVERIFY(ReadOnly(h.InView("psgtInput")));
    QVERIFY(Click(Child(dialog, "unlockCancel")));
    QVERIFY(h.Ended());
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QCOMPARE(Text(h.InView("statusLine")), Tr("Wallet unlock was cancelled."));
    QCOMPARE(Text(h.InView("psgtInput")), B64("A"));
    QCOMPARE(h.pool.count(Method::Sign), 0);
    QVERIFY(qml_test::PumpUntil([&] { return !Visible(dialog); }, qml_test::WAIT_BOUND));

    // With the passphrase: signed once, and the authorisation ends.
    QVERIFY(Click(h.InView("signButton")));
    QVERIFY2(qml_test::PumpUntil([&] { return Visible(dialog); }, qml_test::WAIT_BOUND), "no passphrase was asked for again");
    QObject* field = Child(dialog, "unlockPassphrase");
    QVERIFY(field);
    QVERIFY(field->setProperty("text", QString::fromStdString(PASSPHRASE)));
    QVERIFY(Click(Child(dialog, "unlockOk")));
    QVERIFY(h.Ended());
    QCOMPARE(Text(h.InView("psgtInput")), B64("SIGNED"));
    QCOMPARE(Text(h.InView("psgtResult")), B64("SIGNED"));
    QCOMPARE(Text(h.InView("statusLine")),
             Tr("Signed %1 input(s) with this wallet. Complete: %2.").arg(1).arg(Tr("yes")));
    QVERIFY(qml_test::PumpUntil([&] { return h.wallet().endCalls() == 1 && !Visible(dialog); }, qml_test::WAIT_BOUND));
    // The end was posted once the signing had returned, so behind a second one.
    QCOMPARE(h.pool.count(Method::Sign), 1);
}

void QmlPsgtWorkbenchTests::resultAfterPageLeft()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::resultAfterPageLeft");
    RootHarness h;
    QVERIFY2(h.Start(), "the root did not load");
    QVERIFY(h.BringInSync());
    QVERIFY(h.Select("SendView.qml"));
    QVERIFY(h.Shows("SendView.qml"));
    QVERIFY(h.OpenFromSend());
    QObject* prompt = h.Item("resultPrompt");
    QVERIFY(prompt);
    QSignalSpy finished(&h.adapter(), &PsgtWorkbench::actionFinished);
    const QString outcome = Tr("Decoded %1 input(s), %2 output(s).").arg(0).arg(0);

    // With the page on show, its status line is enough.
    h.adapter().setInput(B64("A"));
    QVERIFY(Click(h.InView("inspectButton")));
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    qml_test::PumpFor(100ms);
    QVERIFY(!Visible(prompt));
    QCOMPARE(Text(h.InView("statusLine")), outcome);

    // Left by an accepted URI while the call is held: one prompt tells it.
    h.adapter().clear();
    h.adapter().setInput(B64("A"));
    h.pool.clearLog();
    h.pool.hold(Method::Decode, h.latch);
    QVERIFY(Click(h.InView("inspectButton")));
    QVERIFY(qml_test::PumpUntil([&] { return h.pool.count(Method::Decode) == 1; }, qml_test::WAIT_BOUND));
    emit h.fe.provider().sendAdapter().uriAccepted();
    QVERIFY(h.Shows("SendView.qml"));
    QVERIFY(!Visible(prompt));
    h.latch.open = true;
    QVERIFY2(qml_test::PumpUntil([&] { return Visible(prompt); }, qml_test::WAIT_BOUND), "the outcome was not told");
    QCOMPARE(prompt->property("title").toString(), Tr("Multisign (PSGT)"));
    QCOMPARE(Text(prompt), outcome);
    QVERIFY(QMetaObject::invokeMethod(prompt, "close"));
    QVERIFY(qml_test::PumpUntil([&] { return !Visible(prompt); }, qml_test::WAIT_BOUND));
    qml_test::PumpFor(100ms);
    QVERIFY(!Visible(prompt));
    QCOMPARE(finished.count(), 2);

    // The outcome is on the page as well.
    QVERIFY(h.OpenFromSend());
    QCOMPARE(Text(h.InView("statusLine")), outcome);
    QVERIFY(!Text(h.InView("psgtReport")).isEmpty());
}

void QmlPsgtWorkbenchTests::labelsKeepTheirHeight()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::labelsKeepTheirHeight");
    RootHarness h;
    QVERIFY2(h.Start(), "the root did not load");
    QQuickWindow* window = qobject_cast<QQuickWindow*>(h.Main());
    QVERIFY(window);
    // The offscreen platform does not apply the window's minimum size.
    QVERIFY(Resized(window, window->minimumSize()));
    const QString pasted(900, QLatin1Char('A'));

    // The page opens empty, with texts in its boxes, and empty again.
    for (const QString& text : {QString(), pasted, QString()}) {
        h.adapter().setInput(text);
        h.adapter().setCosigners(text);
        QVERIFY(h.OpenPage());
        QCOMPARE(Text(h.InView("psgtInput")), text);
        QStringList cut;
        int wrapped = 0;
        const bool settled = qml_test::PumpUntil(
            [&] {
                wrapped = 0;
                cut = CutTexts(qobject_cast<QQuickItem*>(h.View()), wrapped);
                QQuickItem* column = qobject_cast<QQuickItem*>(h.InView("multisignColumn"));
                return wrapped > 0 && cut.isEmpty() && column && Misplaced(column) == 0;
            },
            qml_test::WAIT_BOUND);
        QVERIFY2(settled, qPrintable(QStringLiteral("%1 wrapped, cut: %2").arg(wrapped).arg(cut.join(QLatin1String(" | ")))));
        QVERIFY(Click(h.InView("backButton")));
        QVERIFY(h.Shows("OverviewView.qml"));
    }
}

void QmlPsgtWorkbenchTests::lowWindowScrolls()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::lowWindowScrolls");
    RootHarness h;
    QVERIFY2(h.Start(), "the root did not load");
    QQuickWindow* window = qobject_cast<QQuickWindow*>(h.Main());
    QVERIFY(window);
    QVERIFY(h.OpenPage());
    QVERIFY(Resized(window, QSize(window->minimumWidth(), window->minimumHeight() / 2)));
    QQuickItem* flick = qobject_cast<QQuickItem*>(h.InView("multisignFlickable"));
    QQuickItem* column = qobject_cast<QQuickItem*>(h.InView("multisignColumn"));
    QQuickItem* last = qobject_cast<QQuickItem*>(h.InView("copyButton"));
    QQuickItem* status = qobject_cast<QQuickItem*>(h.InView("statusLine"));
    QQuickItem* area = qobject_cast<QQuickItem*>(h.InView("psgtInput"));
    QVERIFY(flick && column && last && status && area);
    // The part of the input box that scrolls.
    QQuickItem* box = area->parentItem();
    while (box && !box->property("contentY").isValid()) box = box->parentItem();
    QVERIFY(box && box != flick);
    const auto at = [](QQuickItem* item) { return item->property("contentY").toReal(); };
    const auto still = [&] { return !flick->property("moving").toBool() && !box->property("moving").toBool(); };
    const auto in_sight = [flick](QQuickItem* item) {
        const qreal top = item->mapToItem(flick, QPointF(0, 0)).y();
        return item->isVisible() && item->height() > 0 && top >= 0 && top + item->height() <= flick->height();
    };
    QVERIFY(qml_test::PumpUntil([&] { return flick->property("contentHeight").toReal() > flick->height() && Misplaced(column) == 0; },
                                qml_test::WAIT_BOUND));
    QVERIFY(!in_sight(last));

    // The wheel moves the page over a box that shows its whole text, too.
    WheelDown(box, QPointF(box->width() / 2, box->height() / 2));
    QVERIFY(qml_test::PumpUntil([&] { return at(flick) > 0 && still(); }, qml_test::WAIT_BOUND));
    for (int turn = 0; turn < 20 && !in_sight(last); ++turn) {
        WheelDown(flick, QPointF(3, flick->height() / 2));
        QVERIFY(qml_test::PumpUntil(still, qml_test::WAIT_BOUND));
    }
    QVERIFY(in_sight(last));

    // An outcome comes into sight.
    QVERIFY(Click(h.InView("combineButton")));
    QVERIFY(qml_test::PumpUntil([&] { return Text(status) != QString(); }, qml_test::WAIT_BOUND));
    QVERIFY(qml_test::PumpUntil([&] { return in_sight(status); }, qml_test::WAIT_BOUND));

    // Over a box with more text than it shows, the wheel moves that text.
    h.adapter().setInput(QString(3000, QLatin1Char('A')));
    QVERIFY(flick->setProperty("contentY", 0));
    QVERIFY(qml_test::PumpUntil([&] { return box->property("contentHeight").toReal() > box->height() && still(); }, qml_test::WAIT_BOUND));
    QVERIFY(box->setProperty("contentY", 0));
    WheelDown(box, QPointF(box->width() / 2, box->height() / 2));
    QVERIFY(qml_test::PumpUntil([&] { return at(box) > 0 && still(); }, qml_test::WAIT_BOUND));
    QCOMPARE(at(flick), 0.0);
}

void QmlPsgtWorkbenchTests::unreadablePsgtChangesNothing()
{
    qml_test::Watchdog watchdog("QmlPsgtWorkbenchTests::unreadablePsgtChangesNothing");
    Harness h;
    PsgtWorkbench& adapter = h.adapter();
    const QString reason = Tr("Could not decode PSGT: %1").arg(QStringLiteral("too large"));
    h.pool.m_sign.ok = true;
    h.pool.m_sign.signed_now = 1;
    h.pool.m_sign.complete = true;
    h.pool.m_combine.ok = true;
    adapter.setInput(B64("A"));
    adapter.setCosigners(B64("B"));
    QVERIFY(adapter.inspect());
    QVERIFY(h.Ended());
    const QString report = adapter.report();
    QVERIFY2(report.startsWith(ReportStart("A")), qPrintable(report));

    // The node signs or combines, but cannot read the new PSGT back: the PSGT
    // before it stays, with the report on it.
    h.pool.m_describe_error = "too large";
    QVERIFY(adapter.sign());
    QVERIFY(h.Ended());
    QCOMPARE(h.pool.count(Method::Sign), 1);
    QCOMPARE(adapter.statusText(), reason);
    QVERIFY(adapter.statusIsError());
    QCOMPARE(adapter.input(), B64("A"));
    QCOMPARE(adapter.result(), QString());
    QCOMPARE(adapter.report(), report);

    QVERIFY(adapter.combine());
    QVERIFY(h.Ended());
    QCOMPARE(h.pool.count(Method::Combine), 1);
    QCOMPARE(adapter.statusText(), reason);
    QVERIFY(adapter.statusIsError());
    QCOMPARE(adapter.input(), B64("A"));
    QCOMPARE(adapter.result(), QString());
    QCOMPARE(adapter.report(), report);

    // No report is made up for a PSGT the node cannot read.
    QVERIFY(adapter.inspect());
    QVERIFY(h.Ended());
    QCOMPARE(adapter.statusText(), reason);
    QVERIFY(adapter.statusIsError());
    QCOMPARE(adapter.report(), QString());
    QVERIFY(adapter.load(Pool::Bytes("C")));
    QVERIFY(h.Ended());
    QCOMPARE(adapter.input(), B64("C"));
    QCOMPARE(adapter.statusText(), reason);
    QCOMPARE(adapter.report(), QString());
}
