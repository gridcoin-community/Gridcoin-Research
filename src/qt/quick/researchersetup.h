// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_RESEARCHERSETUP_H
#define BITCOIN_QT_QUICK_RESEARCHERSETUP_H

#include <QtQml/qqmlregistration.h>

#include <QObject>
#include <QString>
#include <QtGlobal>

#include <memory>
#include <type_traits>
#include <vector>

class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class ResearcherModel;
class ShellAdapter;

namespace interfaces {
class ResearcherContext;
} // namespace interfaces

//! The QML singleton `ResearcherSetup`: the researcher wizard's pages, choices
//! and calls, for the window WindowManager.qml opens on openRequested(). It is
//! owned by QmlProvider, which hands QML this instance through create().
//!
//! It makes the wizard's slow calls itself, on the call runner:
//! ResearcherModel's own methods for them block the GUI thread. What a page
//! does next is decided from the adapter's own choice and the call's result,
//! never from a pushed state, which can be older than the call.
//!
//! Only the mode pages and the staking-only page exist yet: a wizard that
//! would start on another starts on the mode page, and solo and pool cannot be
//! chosen.
class ResearcherSetup : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(ResearcherSetup)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(Page page READ page NOTIFY viewChanged)
    Q_PROPERTY(bool saved READ saved NOTIFY viewChanged)
    Q_PROPERTY(Choice chosenMode READ chosenMode WRITE setChosenMode NOTIFY changed)
    Q_PROPERTY(QString unavailableText READ unavailableText CONSTANT)
    Q_PROPERTY(bool canGoBack READ canGoBack NOTIFY changed)
    Q_PROPERTY(bool canContinue READ canContinue NOTIFY changed)
    Q_PROPERTY(bool canStartOver READ canStartOver NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(QString errorText READ errorText NOTIFY changed)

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

    //! `marker` identifies the provider that owns this instance; `shell` tells
    //! whether a quit was requested and must outlive this object.
    ResearcherSetup(int marker, ShellAdapter& shell);
    ~ResearcherSetup() override;

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static ResearcherSetup* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! The model, the interface and the runner must outlive the matching
    //! detach().
    void attach(ResearcherModel& researcher, interfaces::ResearcherContext& context, QmlCallRunner& runner);
    //! Makes a save that the runner, drained before this, never started. Forgets
    //! the model and an open wizard, without a signal; a result that arrives
    //! later is dropped.
    void detach();

    //! Opens the wizard from its start: openRequested(), or notInSync() while
    //! the wallet is out of sync. An open wizard is kept and only
    //! openRequested() is emitted. Nothing unattached or after a quit request.
    Q_INVOKABLE void requestOpen();
    //! The user closed the wizard's window. A mode being saved is still saved.
    Q_INVOKABLE void close();
    Q_INVOKABLE void back();
    //! Continue. Staking only is saved at once.
    Q_INVOKABLE void next();
    //! Back to the mode page, with no way back to the pages before.
    Q_INVOKABLE void startOver();
    //! The help page about the modes, from the mode page.
    Q_INVOKABLE void showModeDetail();

    int marker() const { return m_marker; }
    Page page() const { return m_page; }
    //! On the staking-only page: the core has the mode.
    bool saved() const { return m_saved; }
    Choice chosenMode() const { return m_choice; }
    //! Refused while a call runs, and for a mode that is not available.
    void setChosenMode(Choice choice);
    //! One sentence for the mode pages about the modes that cannot be chosen.
    QString unavailableText() const;
    bool canGoBack() const;
    bool canContinue() const;
    bool canStartOver() const;
    //! The open wizard saves a mode.
    bool busy() const { return m_busy; }
    QString errorText() const { return m_error; }

signals:
    //! `page` or `saved` changed.
    void viewChanged();
    //! Any other property changed.
    void changed();
    //! Show the wizard's window, or bring the open one to the front.
    void openRequested();
    void notInSync(const QString& title, const QString& text);
    //! A save failed after its wizard was closed: for the main window.
    void resultAfterClose(const QString& title, const QString& text);

private:
    struct Save;

    bool attached() const { return m_researcher != nullptr; }
    //! Enters `page`, keeping the present one for back(), but for a page that
    //! ends the setup, which has no way back.
    void enter(Page page);
    //! Saves staking only; busy until the result is delivered.
    void post();
    void deliver(bool saved, quint64 epoch);
    static QString saveError();

    int m_marker;
    ShellAdapter& m_shell;
    ResearcherModel* m_researcher{nullptr};
    interfaces::ResearcherContext* m_context{nullptr};
    QmlCallRunner* m_runner{nullptr};

    //! Raised when the wizard closes and at detach: a result of an earlier
    //! epoch changes nothing in the wizard.
    quint64 m_epoch{0};
    bool m_open{false};
    Page m_page{ModePage};
    std::vector<Page> m_history;
    Choice m_choice{NoChoice};
    QString m_error;
    bool m_saved{false};
    bool m_busy{false};
    //! The last save that was posted, for detach().
    std::shared_ptr<Save> m_save;
};

static_assert(!std::is_default_constructible_v<ResearcherSetup>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_RESEARCHERSETUP_H
