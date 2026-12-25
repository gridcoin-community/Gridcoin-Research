// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_RESEARCHERSETUP_H
#define BITCOIN_QT_QUICK_RESEARCHERSETUP_H

#include <QtQml/qqmlregistration.h>

#include <QAbstractItemModel>
#include <QMetaObject>
#include <QObject>
#include <QString>
#include <QtGlobal>

#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

class OptionsModel;
class ProjectTableModel;
class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class ResearcherModel;
class ShellAdapter;

namespace interfaces {
class ResearcherContext;
struct ResearcherProjectRow;
} // namespace interfaces

//! The QML singleton `ResearcherSetup`: the researcher wizard's pages, choices
//! and calls, for the window WindowManager.qml opens on openRequested(). It is
//! owned by QmlProvider, which hands QML this instance through create().
//!
//! It makes the wizard's slow calls itself, on the call runner:
//! ResearcherModel's own methods for them, except reload(), block the GUI
//! thread. What a page does next is decided from the adapter's own choice and
//! from a snapshot read after the call, never from a pushed state, which can
//! be older than the call. A push repaints the page and may change whether
//! Continue is offered.
//!
//! The beacon, pool and summary pages do not exist yet: a wizard that would
//! start on one starts on the mode page, the pool cannot be chosen, and a solo
//! setup ends after the project table.
class ResearcherSetup : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(ResearcherSetup)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(Page page READ page NOTIFY viewChanged)
    Q_PROPERTY(bool boincMissing READ boincMissing NOTIFY viewChanged)
    Q_PROPERTY(bool saved READ saved NOTIFY viewChanged)
    Q_PROPERTY(Choice chosenMode READ chosenMode WRITE setChosenMode NOTIFY changed)
    Q_PROPERTY(QString unavailableText READ unavailableText CONSTANT)
    Q_PROPERTY(QString email READ email WRITE setEmail NOTIFY changed)
    Q_PROPERTY(bool canGoBack READ canGoBack NOTIFY changed)
    Q_PROPERTY(bool canContinue READ canContinue NOTIFY changed)
    Q_PROPERTY(bool canStartOver READ canStartOver NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool loadingProjects READ loadingProjects NOTIFY changed)
    Q_PROPERTY(QString errorText READ errorText NOTIFY changed)
    Q_PROPERTY(bool eligible READ eligible NOTIFY changed)
    Q_PROPERTY(QString cpid READ cpid NOTIFY changed)
    Q_PROPERTY(QString boincPath READ boincPath NOTIFY changed)
    Q_PROPERTY(QAbstractItemModel* projects READ projects CONSTANT)

public:
    //! The Widgets wizard's pages.
    enum Page {
        ModePage,
        ModeDetailPage,
        EmailPage,
        ProjectsPage,
        BeaconPage,
        AuthPage,
        SummaryPage,
        NoncruncherPage,
        PoolPage,
        PoolSummaryPage,
        ProofPage
    };
    Q_ENUM(Page)
    //! The participation modes the user chooses from.
    enum Choice { NoChoice, SoloChoice, PoolChoice, NoncruncherChoice };
    Q_ENUM(Choice)

    //! What the wizard's start depends on.
    struct StartState {
        bool noncruncher{false};
        bool pool_mode{false};
        bool split_cpid{false};
        bool renewable_beacon{false};
        bool action_needed{false};
        bool eligible_projects{false};
        bool pool_projects{false};
    };

    //! What the model's last pushed state says.
    static StartState StateOf(const ResearcherModel& researcher);
    //! The page the Widgets wizard starts on in this state.
    static Page StartPage(const StartState& state);
    //! The page the mode pages lead to with this choice; any other page leads
    //! to itself here, because its next page depends on a call.
    static Page NextPage(Page page, Choice choice);
    //! The mode the Widgets wizard opens with: staking only if configured,
    //! else solo with an eligible project, else pool with a pool project.
    static Choice PreselectedChoice(const StartState& state);
    //! Whether the pages `choice` leads to exist yet. A mode without them
    //! cannot be chosen, so there is no way to continue with it.
    Q_INVOKABLE static bool modeAvailable(Choice choice);
    //! Whether `email` has the form the BOINC server accepts.
    static bool EmailAccepted(const QString& email);

    //! `marker` identifies the provider that owns this instance; `shell` tells
    //! whether a quit was requested and must outlive this object.
    ResearcherSetup(int marker, ShellAdapter& shell);
    ~ResearcherSetup() override;

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static ResearcherSetup* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! Follows `researcher` and the mask of `options` (null: unmasked).
    //! `is_disconnect` tells a lost connection's text from any other failure's.
    //! The models, the interface and the runner must outlive the matching
    //! detach(); the interface also a project read still running then.
    void attach(ResearcherModel& researcher, interfaces::ResearcherContext& context, OptionsModel* options,
                QmlCallRunner& runner, std::function<bool(const std::string&)> is_disconnect);
    //! Makes a save that the runner, drained before this, never started.
    //! Disconnects from the models and forgets an open wizard, without a
    //! signal; a result that arrives later is dropped.
    void detach();

    //! Opens the wizard from its start: openRequested(), or notInSync() while
    //! the wallet is out of sync. An open wizard is kept and only
    //! openRequested() is emitted. Nothing unattached or after a quit request.
    Q_INVOKABLE void requestOpen();
    //! The user closed the wizard's window. A mode or email being saved is
    //! still saved; every other late result is dropped.
    Q_INVOKABLE void close();
    Q_INVOKABLE void back();
    //! Continue. On the email page and for staking only this saves first; on
    //! the project page it reads the state once more and ends the wizard with
    //! finished() if a project is eligible and the wallet is in sync.
    Q_INVOKABLE void next();
    //! Back to the mode page, with no way back to the pages before.
    Q_INVOKABLE void startOver();
    //! The help page about the modes, from the mode page.
    Q_INVOKABLE void showModeDetail();
    //! The project page's Refresh and Try Again: the core reads the BOINC
    //! folder again.
    Q_INVOKABLE void refresh();
    //! Sorts the project table by `column`, the other way round when it is
    //! sorted by it already.
    Q_INVOKABLE void sortProjects(int column);

    int marker() const { return m_marker; }
    Page page() const { return m_page; }
    //! On the project page: the read after the save or the last refresh() found
    //! no BOINC folder and no eligible project, and the core is not in
    //! staking-only mode.
    bool boincMissing() const { return m_boinc_missing; }
    //! On the staking-only page: the core has the mode.
    bool saved() const { return m_saved; }
    Choice chosenMode() const { return m_choice; }
    //! Refused while a call runs, and for a mode that is not available.
    void setChosenMode(Choice choice);
    //! One sentence for the mode pages about the modes that cannot be chosen.
    QString unavailableText() const;
    QString email() const { return m_email; }
    void setEmail(const QString& email);
    bool canGoBack() const;
    bool canContinue() const;
    bool canStartOver() const;
    //! A save, a reload or a state read of the open wizard runs.
    bool busy() const { return m_busy; }
    bool loadingProjects() const { return m_loading; }
    QString errorText() const { return m_error; }
    bool eligible() const { return m_eligible; }
    //! Masked with the mask of ResearcherSummary's CPID.
    QString cpid() const;
    QString boincPath() const { return m_boinc_path; }
    //! ProjectTableModel's columns and roles, with the magnitude cells, and the
    //! CPID cells that are not empty, masked as cpid() is.
    QAbstractItemModel* projects() const;

signals:
    //! `page`, `boincMissing` or `saved` changed.
    void viewChanged();
    //! Any other property changed.
    void changed();
    //! Show the wizard's window, or bring the open one to the front.
    void openRequested();
    void notInSync(const QString& title, const QString& text);
    //! The setup is complete: the window closes itself.
    void finished();
    //! A save failed after its wizard was closed: for the main window.
    void resultAfterClose(const QString& title, const QString& text);

private:
    struct Save;
    class MaskedProjects;
    struct StateRead;

    //! What one job of the serial lane does before its snapshot read.
    enum class Step { SaveSolo, SaveNoncruncher, Reload, Check };

    bool attached() const { return m_researcher != nullptr; }
    //! Enters `page`, keeping the present one for back(), but for a page that
    //! ends the setup, which has no way back.
    void enter(Page page);
    //! Posts `step` and the snapshot read after it, in one job; busy until the
    //! read is delivered.
    void post(Step step);
    void deliver(Step step, const StateRead& read, quint64 epoch);
    //! Asks for the project rows, one read at a time: a request during a read
    //! makes one more read follow it.
    void readProjects();
    void deliverProjects(const std::vector<interfaces::ResearcherProjectRow>& rows, quint64 epoch);
    void onPushed();
    void onMaskValuesChanged(bool masked);
    static QString saveError(Step step);

    int m_marker;
    ShellAdapter& m_shell;
    ResearcherModel* m_researcher{nullptr};
    interfaces::ResearcherContext* m_context{nullptr};
    QmlCallRunner* m_runner{nullptr};
    std::function<bool(const std::string&)> m_is_disconnect;
    std::vector<QMetaObject::Connection> m_connections;
    //! Built at the first attach, when the translations are installed.
    std::unique_ptr<ProjectTableModel> m_table;
    std::unique_ptr<MaskedProjects> m_projects;

    //! Raised when the wizard closes and at detach: a result of an earlier
    //! epoch changes nothing in the wizard.
    quint64 m_epoch{0};
    bool m_open{false};
    Page m_page{ModePage};
    std::vector<Page> m_history;
    Choice m_choice{NoChoice};
    QString m_email;
    QString m_error;
    bool m_boinc_missing{false};
    bool m_saved{false};
    bool m_busy{false};
    //! The last save that was posted, until the model shows it: for
    //! requestOpen(), and for detach().
    std::shared_ptr<Save> m_save;
    //! The open wizard waits for project rows.
    bool m_loading{false};
    //! A project read runs, whichever wizard asked for it.
    bool m_reading{false};
    bool m_read_again{false};
    bool m_eligible{false};
    QString m_cpid;
    QString m_boinc_path;
    bool m_masked{false};
    int m_sort_column{0};
    Qt::SortOrder m_sort_order{Qt::AscendingOrder};
};

static_assert(!std::is_default_constructible_v<ResearcherSetup>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_RESEARCHERSETUP_H
