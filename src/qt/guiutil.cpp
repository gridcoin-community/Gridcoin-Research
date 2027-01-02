#include "guiutil.h"
#include "bitcoinaddressvalidator.h"
#include "walletmodel.h"
#include "bitcoinunits.h"
#include "util.h"
// GUI-process-local network identity: GetAutoStartupArguments() must decide the
// autostart shortcut suffix / relaunch args, and AutoStartupAvailable() whether
// there is a login item at all, from the network THIS GUI process selected on
// its own command line. In the separated (multiprocess) build there
// is no core process yet to answer a Node::isTestNet() call -- resolving the
// GUI's own -testnet/-chain arg locally is precisely what tells the GUI which
// core (mainnet vs testnet) to connect to. So this file reads OnTestnet() and
// OnMainnet() (the GUI's own SelectParams() result) directly; chainparams.h is
// outside lint-qt-includes.sh's forbidden list.
#include "chainparams.h"
#include "clientversion.h"
#include "support/cleanse.h"
#include "util/strencodings.h" // For SanitizeString (per-node QSettings key).
#include <algorithm>           // For std::replace and std::max.

#include <QByteArray>
#include <QSettings>
#include <QString>
#include <QDateTime>
#include <QDoubleValidator>
#include <QFont>
#include <QLineEdit>
#include <QMessageBox>
#include <QProcess>
#include <QTextDocument> // For Qt::escape
#include <QUrl>
#include <QUrlQuery>
#include <QAbstractItemView>
#include <QApplication>
#include <QClipboard>
#include <QFileDialog>
#include <QDesktopServices>
#include <QThread>
#include <QStandardPaths>
#include <QRegularExpression>

#ifdef WIN32
#ifdef _WIN32_IE
#undef _WIN32_IE
#endif
#define _WIN32_IE 0x0501
#define WIN32_LEAN_AND_MEAN 1
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "shlwapi.h"
#include "shlobj.h"
#include "shellapi.h"
#endif

namespace GUIUtil {

QString dateTimeStr(const QDateTime &date)
{
    return QLocale::system().toString(date.date(), QLocale::ShortFormat) + QString(" ") + date.toString("hh:mm");
}

QString dateTimeStr(qint64 nTime)
{
    return dateTimeStr(QDateTime::fromSecsSinceEpoch(nTime));
}

QString formatPingTime(double dPingTime)
{
    return (dPingTime >= static_cast<double>(std::numeric_limits<int64_t>::max()) / 1e6 || dPingTime <= 0) ?
        QObject::tr("N/A") : 
        QObject::tr("%1 ms").arg(QString::number((int)(dPingTime * 1000), 10));
}

QString formatTimeOffset(int64_t nTimeOffset)
{
  return QObject::tr("%1 s").arg(QString::number((int)nTimeOffset, 10));
}

QString formatNiceTimeOffset(qint64 secs)
{
    // Represent time from last generated block in human readable text
    QString timeBehindText;
    const int HOUR_IN_SECONDS = 60*60;
    const int DAY_IN_SECONDS = 24*60*60;
    const int WEEK_IN_SECONDS = 7*24*60*60;
    const int YEAR_IN_SECONDS = 31556952; // Average length of year in Gregorian calendar

    constexpr auto round_half_up = [](int secs, int timeframe_secs)
    {
        return (secs + (timeframe_secs / 2)) / timeframe_secs;
    };

    if(secs < 60)
    {
        timeBehindText = QObject::tr("%n second(s)", "", secs);
    }
    else if(secs < 2*HOUR_IN_SECONDS)
    {
        timeBehindText = QObject::tr("%n minute(s)", "", round_half_up(secs, 60));
    }
    else if(secs < 2*DAY_IN_SECONDS)
    {
        timeBehindText = QObject::tr("%n hour(s)", "", round_half_up(secs, HOUR_IN_SECONDS));
    }
    else if(secs < 2*WEEK_IN_SECONDS)
    {
        timeBehindText = QObject::tr("%n day(s)", "", round_half_up(secs, DAY_IN_SECONDS));
    }
    else if(secs < YEAR_IN_SECONDS)
    {
        timeBehindText = QObject::tr("%n week(s)", "", round_half_up(secs, WEEK_IN_SECONDS));
    }
    else
    {
        qint64 years = secs / YEAR_IN_SECONDS;
        qint64 remainder = secs % YEAR_IN_SECONDS;
        timeBehindText = QObject::tr("%1 and %2")
            .arg(QObject::tr("%n year(s)", "", years),
                 QObject::tr("%n week(s)","", round_half_up(remainder, WEEK_IN_SECONDS)));
    }

    return timeBehindText;
}

QString formatBytes(uint64_t bytes)
{
    if(bytes < 1024)
        return QObject::tr("%1 B").arg(bytes);
    if(bytes < 1024 * 1024)
        return QObject::tr("%1 KB").arg(bytes / 1024);
    if(bytes < 1024 * 1024 * 1024)
        return QObject::tr("%1 MB").arg(bytes / 1024 / 1024);

    return QObject::tr("%1 GB").arg(bytes / 1024 / 1024 / 1024);
}

QString formatDurationStr(int secs)
{
    QStringList strList;
    int days = secs / 86400;
    int hours = (secs % 86400) / 3600;
    int mins = (secs % 3600) / 60;
    int seconds = secs % 60;

    if (days)
        strList.append(QObject::tr("%1 d").arg(days));
    if (hours)
        strList.append(QObject::tr("%1 h").arg(hours));
    if (mins)
        strList.append(QObject::tr("%1 m").arg(mins));
    if (seconds || (!days && !hours && !mins))
        strList.append(QObject::tr("%1 s").arg(seconds));

    return strList.join(" ");
}

QString formatServicesStr(quint64 mask)
{
    QStringList strList;

    // Just scan the last 8 bits for now.
    for (int i = 0; i < 8; i++) {
        uint64_t check = 1 << i;
        if (mask & check)
        {
            switch (check)
            {
            case NODE_NETWORK:
                strList.append("NETWORK");
                break;
            // These are for Bitcoin and are unused right now.
            //case NODE_GETUTXO:
            //    strList.append("GETUTXO");
            //    break;
            //case NODE_BLOOM:
            //    strList.append("BLOOM");
            //   break;
            //case NODE_WITNESS:
            //    strList.append("WITNESS");
            //    break;
            //case NODE_XTHIN:
            //    strList.append("XTHIN");
            //    break;
            default:
                strList.append(QString("%1[%2]").arg("UNKNOWN").arg(check));
            }
        }
    }

    if (strList.size())
        return strList.join(" & ");
    else
        return QObject::tr("None");
}

QFont bitcoinAddressFont()
{
    QFont font("Monospace");
    font.setStyleHint(QFont::Monospace);
    return font;
}

void setupAddressWidget(QLineEdit *widget, QWidget *parent)
{
    widget->setMaxLength(BitcoinAddressValidator::MaxAddressLength);
    widget->setValidator(new BitcoinAddressValidator(parent));
    widget->setFont(bitcoinAddressFont());
}

void setupAmountWidget(QLineEdit *widget, QWidget *parent)
{
    QDoubleValidator *amountValidator = new QDoubleValidator(parent);
    amountValidator->setDecimals(8);
    amountValidator->setBottom(0.0);
    widget->setValidator(amountValidator);
    widget->setAlignment(Qt::AlignRight|Qt::AlignVCenter);
}

bool parseBitcoinURI(const QUrl &uri, SendCoinsRecipient *out)
{
    // NovaCoin: check prefix
    if(uri.scheme() != QString("gridcoin"))
        return false;

    SendCoinsRecipient rv;
    rv.address = uri.path();
    rv.amount = 0;
    QUrlQuery uriQuery(uri);
    QList<QPair<QString, QString> > items = uriQuery.queryItems();
    for (QList<QPair<QString, QString> >::iterator i = items.begin(); i != items.end(); i++)
    {
        bool fShouldReturnFalse = false;
        if (i->first.startsWith("req-"))
        {
            i->first.remove(0, 4);
            fShouldReturnFalse = true;
        }

        if (i->first == "label")
        {
            rv.label = i->second;
            fShouldReturnFalse = false;
        }
        else if (i->first == "amount")
        {
            if(!i->second.isEmpty())
            {
                if(!BitcoinUnits::parse(BitcoinUnits::BTC, i->second, &rv.amount))
                {
                    return false;
                }
            }
            fShouldReturnFalse = false;
        }

        if (fShouldReturnFalse)
            return false;
    }
    if(out)
    {
        *out = rv;
    }
    return true;
}

bool parseBitcoinURI(QString uri, SendCoinsRecipient *out)
{
    // Convert gridcoin:// to gridcoin:
    //
    //    Cannot handle this later, because bitcoin:// will cause Qt to see the part after // as host,
    //    which will lower-case it (and thus invalidate the address).

    if(uri.startsWith("gridcoin://"))
    {
        uri.replace(0, 11, "gridcoin:");
    }
    QUrl uriInstance(uri);
    return parseBitcoinURI(uriInstance, out);
}

QString HtmlEscape(const QString& str, bool fMultiLine)
{
    QString escaped = str.toHtmlEscaped();
    if(fMultiLine)
    {
        escaped = escaped.replace("\n", "<br>\n");
    }
    return escaped;
}

QString HtmlEscape(const std::string& str, bool fMultiLine)
{
    return HtmlEscape(QString::fromStdString(str), fMultiLine);
}

QString WebLinkTarget(const QString& url)
{
    const QUrl parsed(url, QUrl::StrictMode);
    const QString scheme = parsed.scheme();

    if (!parsed.isValid()
        || parsed.host().isEmpty()
        || (scheme != QLatin1String("http") && scheme != QLatin1String("https")))
    {
        return QString();
    }

    return QString::fromUtf8(parsed.toEncoded());
}

QString WebLinkHtml(const QString& url)
{
    const QString text = url.toHtmlEscaped();
    const QString target = WebLinkTarget(url);

    if (target.isEmpty()) {
        return text;
    }

    return QStringLiteral("<a href=\"%1\">%2</a>").arg(target.toHtmlEscaped(), text);
}

SecureString SecureStringFromQString(const QString& text)
{
    QByteArray utf8 = text.toUtf8();

    // Overwritten however this returns: reserve() throws std::bad_alloc past the
    // secure pool's limit.
    struct Utf8Cleanser {
        QByteArray& bytes;
        ~Utf8Cleanser()
        {
            if (!bytes.isEmpty()) memory_cleanse(bytes.data(), static_cast<size_t>(bytes.size()));
        }
    } utf8_cleanser{utf8};

    const size_t size = static_cast<size_t>(utf8.size());

    // The buffer is reserved before the bytes go in, past the inline capacity of
    // every standard library, so a short text is in secure memory too.
    SecureString out;
    out.reserve(std::max<size_t>(size, 100));
    out.assign(utf8.constData(), size);

    return out;
}

void copyEntryData(QAbstractItemView *view, int column, int role)
{
    if(!view || !view->selectionModel())
        return;
    QModelIndexList selection = view->selectionModel()->selectedRows(column);

    if(!selection.isEmpty())
    {
        // Copy first item
        QApplication::clipboard()->setText(selection.at(0).data(role).toString());
    }
}

QList<QModelIndex> getEntryData(QAbstractItemView *view, int column)
{
    if(!view || !view->selectionModel())
        return QList<QModelIndex>();
    return view->selectionModel()->selectedRows(column);
}

fs::path qstringToBoostPath(const QString &path)
{
    // On Windows, toStdWString() hands boost::filesystem::path the UTF-16 that Windows paths are,
    // so the result does not depend on how Boost decodes a narrow string: as UTF-8 once
    // SetupEnvironment() has run, and in the system code page before that.
#ifdef WIN32
    return fs::path(path.toStdWString());
#else
    return fs::path(path.toStdString());
#endif
}

QString boostPathToQString(const fs::path &path)
{
    // On Windows, wstring() is the path's own UTF-16, which QString takes as it is, so the result
    // does not depend on how Boost encodes path.string(): UTF-8 once SetupEnvironment() has run,
    // and the system code page before that.
#ifdef WIN32
    return QString::fromStdWString(path.wstring());
#else
    return QString::fromStdString(path.string());
#endif
}

QString getDefaultDataDirectory()
{
    return boostPathToQString(GetDefaultDataDir());
}

namespace {
//! The per-node QSettings group: "" for the default datadir (keep the existing
//! flat keys), "node_<sanitized datadir>" otherwise. Path separators are
//! flattened so the datadir becomes one group level rather than nested QSettings
//! groups.
QString NodeSettingsGroup()
{
    // Compare the NON-net-specific datadir against the default. The network is
    // already separated by the QSettings ApplicationName, so the group only needs
    // to distinguish datadirs. GetDataDir() (net-specific) includes the
    // "testnet"/"regtest" subdir, which would make even the default datadir look
    // non-default on those networks -- breaking the "primary node keeps flat keys"
    // goal. GetDataDir(false) answers "did the user override -datadir?" regardless
    // of network.
    if (GetDataDir(false) == GetDefaultDataDir()) {
        return QString();
    }
    // Convert via boostPathToQString(), not fs::path::string(): a raw narrowing
    // can corrupt non-codepage path characters on Windows (see boostPathToQString).
    std::string dd = SanitizeString(boostPathToQString(GetDataDir(false)).toStdString());
    std::replace(dd.begin(), dd.end(), '/', '_');
    std::replace(dd.begin(), dd.end(), '\\', '_');
    return "node_" + QString::fromStdString(dd);
}
} // namespace

QString nodeSettingsKey(const QString& key)
{
    const QString group = NodeSettingsGroup();
    return group.isEmpty() ? key : group + "/" + key;
}

QString ExtractFirstSuffixFromFilter(const QString& filter)
{
    /* Extract first suffix from filter pattern "Description (*.foo)" or "Description (*.foo *.bar ...) */
    // Unanchored and lazy, so a multi-extension filter yields its first extension, as in Bitcoin Core.
    QRegularExpression filter_re(QStringLiteral(".* \\(\\*\\.(.*)[ \\)]"), QRegularExpression::InvertedGreedinessOption);
    QString selectedSuffix;
    const QRegularExpressionMatch filter_match = filter_re.match(filter);
    if(filter_match.hasMatch())
    {
        selectedSuffix = filter_match.captured(1);
    }
    return selectedSuffix;
}

QString getSaveFileName(QWidget *parent, const QString &caption,
                                 const QString &dir,
                                 const QString &filter,
                                 QString *selectedSuffixOut)
{
    QString selectedFilter;

    // Default to user documents location
    QString myDir = dir.isEmpty()
                    ? QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation)
                    : dir;
    QString result = QFileDialog::getSaveFileName(parent, caption, myDir, filter, &selectedFilter);

    QString selectedSuffix = ExtractFirstSuffixFromFilter(selectedFilter);

    /* Add suffix if needed */
    QFileInfo info(result);
    if(!result.isEmpty())
    {
        if(info.suffix().isEmpty() && !selectedSuffix.isEmpty())
        {
            /* No suffix specified, add selected suffix */
            if(!result.endsWith("."))
                result.append(".");
            result.append(selectedSuffix);
        }
    }

    /* Return selected suffix if asked to */
    if(selectedSuffixOut)
    {
        *selectedSuffixOut = selectedSuffix;
    }
    return result;
}

Qt::ConnectionType blockingGUIThreadConnection()
{
    if(QThread::currentThread() != QCoreApplication::instance()->thread())
    {
        return Qt::BlockingQueuedConnection;
    }
    else
    {
        return Qt::DirectConnection;
    }
}

bool checkPoint(const QPoint &p, const QWidget *w)
{
    QWidget *atW = qApp->widgetAt(w->mapToGlobal(p));
    if (!atW) return false;
    return atW->window() == w;
}

bool isObscured(QWidget *w)
{
    return !(checkPoint(QPoint(0, 0), w)
        && checkPoint(QPoint(w->width() - 1, 0), w)
        && checkPoint(QPoint(0, w->height() - 1), w)
        && checkPoint(QPoint(w->width() - 1, w->height() - 1), w)
        && checkPoint(QPoint(w->width() / 2, w->height() / 2), w));
}

OpenAction DecideCoreFileOpen(bool core_other_account, const fs::path& path)
{
    if (core_other_account) return OpenAction::ShowAdminMessage;

    return fs::exists(path) ? OpenAction::OpenFile : OpenAction::Missing;
}

QString AdminReadMessage(const QString& what, const QString& reported_path)
{
    // The path comes from the core. It is shown on a line of its own and in no
    // command, and a control character in it is shown as "?", so a core that
    // reports a crafted path cannot add lines that read as advice or reorder
    // what is shown: the C0 and C1 controls, the Unicode line and paragraph
    // separators, and the bidirectional formatting characters.
    QString path = reported_path;
    for (QChar& c : path) {
        const char16_t u = c.unicode();
        if (u < 0x20 || (u >= 0x7f && u <= 0x9f) || u == 0x2028 || u == 0x2029 || u == 0x200e || u == 0x200f
            || (u >= 0x202a && u <= 0x202e) || (u >= 0x2066 && u <= 0x2069)) {
            c = QLatin1Char('?');
        }
    }

#ifdef WIN32
    return QObject::tr("The core runs under the service account, so its %1 is not readable from your account. "
                       "Open it from an administrator account. It is at:\n%2")
        .arg(what, path);
#else
    return QObject::tr("The core runs under the service account, so its %1 is not readable from your account. "
                       "Read it as an administrator. It is at:\n%2")
        .arg(what, path);
#endif
}

std::unique_ptr<QMessageBox> MakeCoreFileBox(QMessageBox::Icon icon, QWidget* parent, const QString& title,
                                             const QString& text)
{
    // A path the core reported is shown, so the text is never rendered as rich
    // text.
    auto box = std::make_unique<QMessageBox>(icon, title, text, QMessageBox::Ok, parent);
    box->setTextFormat(Qt::PlainText);
    return box;
}

void openCoreFile(const GuiIpcInfo& info, const QString& what, const std::string& path, QWidget* parent)
{
    const QString qpath = QString::fromStdString(path);

    switch (DecideCoreFileOpen(info.core_other_account, fs::path(path))) {
    case OpenAction::ShowAdminMessage:
        MakeCoreFileBox(QMessageBox::Information, parent, QObject::tr("Core %1").arg(what),
                        AdminReadMessage(what, qpath))->exec();
        return;
    case OpenAction::Missing:
        MakeCoreFileBox(QMessageBox::Information, parent, QObject::tr("Core %1").arg(what),
                        QObject::tr("The file %1 does not exist yet.").arg(qpath))->exec();
        return;
    case OpenAction::OpenFile:
        break;
    }

    // Open the file with the associated application.
    bool res = QDesktopServices::openUrl(QUrl::fromLocalFile(qpath));

#ifdef Q_OS_WIN
    // Workaround for Windows specific behaviour
    if (!res) {
        res = QProcess::startDetached("C:\\Windows\\system32\\notepad.exe", QStringList{qpath});
    }
#endif
#ifdef Q_OS_MACOS
    // Workaround for macOS-specific behaviour; see https://github.com/bitcoin/bitcoin/issues/15409
    if (!res) {
        res = QProcess::startDetached("/usr/bin/open", QStringList{"-t", qpath});
    }
#endif

    if (!res) {
        LogPrintf("GUI: no application could open a core file; check the operating system file associations");
        MakeCoreFileBox(QMessageBox::Critical, parent, QObject::tr("File Association Error"),
                        QObject::tr("Unable to open the %1. Please check your operating system"
                                    " file associations.").arg(what))->exec();
    }
}

void openDebugLogfile(const GuiIpcInfo& info, QWidget* parent)
{
    openCoreFile(info, QObject::tr("debug log"), info.core_paths.debug_log, parent);
}

ToolTipToRichTextFilter::ToolTipToRichTextFilter(int size_threshold, QObject *parent) :
    QObject(parent), size_threshold(size_threshold)
{

}

bool ToolTipToRichTextFilter::eventFilter(QObject *obj, QEvent *evt)
{
    if(evt->type() == QEvent::ToolTipChange)
    {
        QWidget *widget = static_cast<QWidget*>(obj);
        QString tooltip = widget->toolTip();
        if(tooltip.size() > size_threshold && !tooltip.startsWith("<qt>") && !Qt::mightBeRichText(tooltip))
        {
            // Prefix <qt/> to make sure Qt detects this as rich text
            // Escape the current message as HTML and replace \n by <br>
            tooltip = "<qt>" + HtmlEscape(tooltip, true) + "<qt/>";
            widget->setToolTip(tooltip);
            return true;
        }
    }
    return QObject::eventFilter(obj, evt);
}

WindowContextHelpButtonHintFilter::WindowContextHelpButtonHintFilter(QObject *parent) :
    QObject(parent)
{

}

bool WindowContextHelpButtonHintFilter::eventFilter (QObject *obj, QEvent *event)
{
    if (event->type () == QEvent::Create)
    {
        if (obj->isWidgetType ())
        {
            auto w = static_cast<QWidget *> (obj);
            w->setWindowFlags (w->windowFlags () & (~Qt::WindowContextHelpButtonHint));
        }
    }
    return QObject::eventFilter (obj, event);
}


struct AutoStartupArguments
{
    std::string link_name_suffix;
    fs::path data_dir;
    std::string arguments;
};

// Whether this GUI process has an OS login item to manage. The item is named and
// relaunched for mainnet or testnet only (GetAutoStartupArguments()), so on any
// other chain -- regtest, a private and usually disposable one -- it would start a
// mainnet node. Regtest also shares mainnet's QSettings store and so its flat
// fStartAtStartup key, and the GUI regenerates the item at every start-up. Off
// mainnet and testnet, Get/SetStartOnSystemStartup therefore do nothing: no entry
// of their own, and no rewrite or removal of the mainnet one. The options dialog
// hides the checkboxes on the same condition.
[[maybe_unused]] static bool AutoStartupAvailable()
{
    return OnMainnet() || OnTestnet();
}

AutoStartupArguments GetAutoStartupArguments(bool fStartMin = true)
{
    // This helper function checks for the presence of certain startup arguments
    // to the current running instance that should be relevant for automatic restart
    // (currently testnet, datadir, scraper, explorer). It adds -testnet
    // to the link name as a suffix if -testnet is specified otherwise adds mainnet,
    // and then adds the other three as arguments if they were specified for the
    // running instance. This allows two different automatic startups, one for
    // mainnet, and the other for testnet, and each of them can have different datadir,
    // scraper, and/or explorer arguments. Its callers run only where
    // AutoStartupAvailable() holds, so the else branch below is mainnet.

    AutoStartupArguments result;

    // We do NOT want testnet appended here for the path in the autostart
    // shortcut, so use false in GetDataDir().
    result.data_dir = GetDataDir(false);

    result.arguments = {};

    if (OnTestnet())
    {
        result.link_name_suffix += "-testnet";
        result.arguments = "-testnet";
    }
    else
    {
        result.link_name_suffix += "-mainnet";
    }

    if (fStartMin)
    {
        result.arguments += " -min";
    }

    for (const auto& flag : { "-scraper", "-explorer" })
    {
        if (gArgs.GetBoolArg(flag))
        {
            (result.arguments += " ") += flag;
        }
    }

    // The login item keeps the multiprocess mode this process runs in, and the
    // directory and service account it connects to.
    if (gArgs.GetBoolArg("-multiprocess", false))
    {
        result.arguments += " -multiprocess";

        for (const auto& option : { "-ipcdir", "-ipcserviceuser" })
        {
            if (gArgs.IsArgSet(option) && !gArgs.IsArgNegated(option))
            {
                (((result.arguments += " ") += option) += "=") += gArgs.GetArg(option, "");
            }
        }
    }

    return result;
}

#ifdef WIN32
fs::path static StartupShortcutLegacyPath()
{
    return GetSpecialFolderPath(CSIDL_STARTUP) / "Gridcoin.lnk";
}

fs::path static StartupShortcutPath()
{
    std::string link_name_suffix = GetAutoStartupArguments().link_name_suffix;
    std::string link_name_root = "Gridcoin";

    return GetSpecialFolderPath(CSIDL_STARTUP) / (link_name_root + link_name_suffix + ".lnk");
}

bool GetStartOnSystemStartup()
{
    if (!AutoStartupAvailable()) return false;

    // check for Gridcoin.lnk
    return fs::exists(StartupShortcutPath());
}

bool SetStartOnSystemStartup(bool fAutoStart, bool fStartMin)
{
    // Touch nothing off mainnet and testnet; see AutoStartupAvailable().
    if (!AutoStartupAvailable()) return false;

    // Remove the legacy shortcut whether or not autostart is on.
    fs::remove(StartupShortcutLegacyPath());

    // If the shortcut exists already, remove it for updating
    fs::remove(StartupShortcutPath());

    // Get auto startup arguments
    AutoStartupArguments autostartup = GetAutoStartupArguments(fStartMin);

    if (fAutoStart)
    {
        CoInitialize(nullptr);

        // Get a pointer to the IShellLink interface.
        IShellLinkW* psl = nullptr;
        HRESULT hres = CoCreateInstance(CLSID_ShellLink, nullptr,
                                        CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                        reinterpret_cast<void**>(&psl));

        if (SUCCEEDED(hres))
        {
            // Get the current executable path
            WCHAR pszExePath[MAX_PATH];
            GetModuleFileNameW(nullptr, pszExePath, MAX_PATH);

            std::wstring autostartup_arguments;

            if (!autostartup.data_dir.empty())
            {
                // The started process splits its command line with CommandLineToArgvW()
                // (WinCmdLineArgs), which reads backslashes just before a quote as escapes:
                // 2n of them give n and leave the quote ending the argument; 2n+1 give n
                // and a literal quote. A data directory ending in a backslash, such as a
                // drive root (E:\), would escape its closing quote and take in the
                // arguments after it. Doubled, its trailing backslashes stay as they are
                // and the quote stays a quote.
                std::wstring data_dir = autostartup.data_dir.wstring();
                const size_t last = data_dir.find_last_not_of(L'\\');
                const size_t trailing = last == std::wstring::npos ? data_dir.size() : data_dir.size() - last - 1;
                data_dir.append(trailing, L'\\');
                autostartup_arguments = L"-datadir=\"" + data_dir + L"\" ";
            }

            autostartup_arguments += Utf8ToWide(autostartup.arguments);

            LPCTSTR pszArgs = autostartup_arguments.c_str();

            // Set the path to the shortcut target
            psl->SetPath(pszExePath);
            PathRemoveFileSpecW(pszExePath);
            psl->SetWorkingDirectory(pszExePath);

            if (fStartMin)
            {
                psl->SetShowCmd(SW_SHOWMINNOACTIVE);
            }
            else
            {
                psl->SetShowCmd(SW_SHOWNORMAL);
            }

            psl->SetArguments(pszArgs);

            // Query IShellLink for the IPersistFile interface for
            // saving the shortcut in persistent storage.
            IPersistFile* ppf = nullptr;
            hres = psl->QueryInterface(IID_IPersistFile,
                                       reinterpret_cast<void**>(&ppf));
            if (SUCCEEDED(hres))
            {
                // Save the link by calling IPersistFile::Save.
                hres = ppf->Save(StartupShortcutPath().wstring().c_str(), TRUE);
                ppf->Release();
                psl->Release();
                CoUninitialize();
                return true;
            }
            psl->Release();
        }
        CoUninitialize();
        return false;
    }
    return true;
}

#elif defined(Q_OS_LINUX)

// Follow the Desktop Application Autostart Spec:
//  https://standards.freedesktop.org/autostart-spec/autostart-spec-latest.html

fs::path static GetAutostartDir()
{
    char* pszConfigHome = getenv("XDG_CONFIG_HOME");
    if (pszConfigHome) return fs::path(pszConfigHome) / "autostart";
    char* pszHome = getenv("HOME");
    if (pszHome) return fs::path(pszHome) / ".config" / "autostart";
    return fs::path();
}

fs::path static GetAutostartLegacyFilePath()
{
    return GetAutostartDir() / "gridcoin.desktop";
}

fs::path static GetAutostartFilePath()
{
    std::string link_name_suffix = GetAutoStartupArguments().link_name_suffix;
    std::string link_name_root = "gridcoin";

    return GetAutostartDir() / (link_name_root + link_name_suffix + ".desktop");
}

bool GetStartOnSystemStartup()
{
    if (!AutoStartupAvailable()) return false;

    fsbridge::ifstream optionFile(GetAutostartFilePath());
    if (!optionFile.good())
        return false;
    // Scan through file for "Hidden=true":
    std::string line;
    while (!optionFile.eof())
    {
        getline(optionFile, line);
        if (line.find("Hidden") != std::string::npos &&
            line.find("true") != std::string::npos)
            return false;
    }
    optionFile.close();

    return true;
}

bool SetStartOnSystemStartup(bool fAutoStart, bool fStartMin)
{
    // Touch nothing off mainnet and testnet; see AutoStartupAvailable().
    if (!AutoStartupAvailable()) return false;

    // Remove legacy autostart path if it exists.
    if (fs::exists(GetAutostartLegacyFilePath()))
    {
        fs::remove(GetAutostartLegacyFilePath());
    }

    if (!fAutoStart)
        fs::remove(GetAutostartFilePath());
    else
    {
        char pszExePath[MAX_PATH+1];
        memset(pszExePath, 0, sizeof(pszExePath));
        if (readlink("/proc/self/exe", pszExePath, sizeof(pszExePath)-1) == -1)
            return false;

        AutoStartupArguments autostartup = GetAutoStartupArguments(fStartMin);

        fs::create_directories(GetAutostartDir());

        fsbridge::ofstream optionFile(GetAutostartFilePath(), std::ios_base::out|std::ios_base::trunc);
        if (!optionFile.good())
            return false;
        // Write a bitcoin.desktop file to the autostart directory:
        optionFile << "[Desktop Entry]\n";
        optionFile << "Type=Application\n";
        optionFile << "Name=Gridcoin" + autostartup.link_name_suffix + "\n";
        optionFile << "Exec=" << static_cast<fs::path>(pszExePath);

        if (!autostartup.data_dir.empty())
        {
            optionFile << " -datadir=" << autostartup.data_dir;
        }

        optionFile << " " << autostartup.arguments << "\n";
        optionFile << "Terminal=false\n";
        optionFile << "Hidden=false\n";
        optionFile.close();
    }
    return true;
}
#else

// TODO: OSX startup stuff; see:
// https://developer.apple.com/library/mac/#documentation/MacOSX/Conceptual/BPSystemStartup/Articles/CustomLogin.html

bool GetStartOnSystemStartup() { return false; }
bool SetStartOnSystemStartup(bool fAutoStart, bool fStartMin) { return false; }

#endif

HelpMessageBox::HelpMessageBox(QWidget *parent) :
    QMessageBox(parent)
{
    header = "gridcoinresearch " + tr("version") + ": " +
        QString::fromStdString(FormatFullVersion()) + "\n\n" +
        tr("Usage:") + " gridcoinresearch [" + tr("command-line options") + "]\n";

    options = QString::fromStdString(gArgs.GetHelpMessage());

    setWindowTitle(tr("Gridcoin"));
    setTextFormat(Qt::PlainText);
    setText(header);
    setDetailedText(options);

    setStandardButtons(QMessageBox::Ok);
    setDefaultButton(QMessageBox::Ok);
    setEscapeButton(QMessageBox::Ok);
}

void HelpMessageBox::printToConsole()
{
    // On other operating systems, the expected action is to print the message to the console.
    QString strUsage = header + "\n" + options;
    tfm::format(std::cout, "%s", strUsage.toStdString().c_str());
}

void HelpMessageBox::showAndPrint()
{
    // The proper behavior here is for all environments to dump the help to the console and
    // present a model dialog box with the same information. The GUI program could have been
    // started from a command line, in which case the console output is visible, or from an
    // icon, which means it would not be.
    printToConsole();
    exec();
}

QDateTime StartOfDay(const QDate& date)
{
#if (QT_VERSION >= QT_VERSION_CHECK(5, 14, 0))
    return date.startOfDay();
#else
    return QDateTime(date);
#endif
}

void ApplyPersistedLaunchMode(QSettings& settings, ArgsManager& args)
{
    // Called before the config files are read, so only command-line values are
    // seen as set. A value the command line sets is remembered for the next
    // launch from a login item that cannot carry arguments; one it leaves out is
    // taken from what was remembered.
    if (args.IsArgSet("-multiprocess")) {
        settings.setValue("launchMultiprocess", args.GetBoolArg("-multiprocess", false));
    } else if (settings.contains("launchMultiprocess")) {
        args.SoftSetBoolArg("-multiprocess", settings.value("launchMultiprocess").toBool());
    }

    const struct {
        const char* option;
        const char* key;
    } string_options[] = {{"-ipcdir", "launchIpcDir"}, {"-ipcserviceuser", "launchIpcServiceUser"}};

    // A negated value (-noipcdir) or an empty one means the option's default, as
    // GetConfiguredOption() reads them. It clears what was remembered, and nothing
    // empty is restored; GetArg() alone would store a negation as "0".
    for (const auto& entry : string_options) {
        if (args.IsArgSet(entry.option)) {
            const std::string value = args.IsArgNegated(entry.option) ? std::string() : args.GetArg(entry.option, "");

            if (value.empty()) {
                settings.remove(entry.key);
            } else {
                settings.setValue(entry.key, QString::fromStdString(value));
            }
        } else if (settings.contains(entry.key)) {
            const std::string value = settings.value(entry.key).toString().toStdString();

            if (!value.empty()) args.SoftSetArg(entry.option, value);
        }
    }
}

} // namespace GUIUtil
