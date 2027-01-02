// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_PSGTWORKBENCH_H
#define BITCOIN_QT_QUICK_PSGTWORKBENCH_H

#include <QtQml/qqmlregistration.h>

#include <QObject>
#include <QString>
#include <QtGlobal>

#include <functional>
#include <type_traits>
#include <vector>

class Clipboard;
class OptionsModel;
class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class WalletOpGate;

namespace interfaces {
class PSGTPoolContext;
} // namespace interfaces

//! The QML singleton `PsgtWorkbench`: the Multisign page, which works on one
//! partially signed transaction (PSGT) as base64 text. It has the actions, the
//! texts and the report of the Widgets dialog MultisignPSGTDialog; only the text
//! that another wallet operation is open is SendCoinsDialog's. It holds the
//! page's texts, so they outlive the page, and an action goes on when its page
//! is left. It is owned by QmlProvider, which hands QML this instance through
//! create().
//!
//! Every action but sign() is one call on the serial lane that takes all its
//! steps in the node. sign() decodes there first, so that a bad input asks for
//! no passphrase, then asks WalletOps for the wallet and signs. One action
//! runs at a time: `busy` is true from its start to its end, and meanwhile
//! every other action, load() and every edit is refused.
class PsgtWorkbench : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(PsgtWorkbench)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(QString input READ input WRITE setInput NOTIFY inputChanged)
    Q_PROPERTY(QString cosigners READ cosigners WRITE setCosigners NOTIFY cosignersChanged)
    Q_PROPERTY(QString report READ report NOTIFY reportChanged)
    Q_PROPERTY(QString result READ result NOTIFY resultChanged)
    Q_PROPERTY(QString statusText READ statusText NOTIFY statusChanged)
    Q_PROPERTY(bool statusIsError READ statusIsError NOTIFY statusChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)

public:
    //! `marker` identifies the provider that owns this instance; `gate` and
    //! `clipboard` must outlive this object.
    PsgtWorkbench(int marker, WalletOpGate& gate, Clipboard& clipboard);
    ~PsgtWorkbench() override;

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static PsgtWorkbench* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! `options` (the display unit) may be null. `runner` is the one the gate
    //! was attached with. All three must outlive the matching detach().
    void attach(interfaces::PSGTPoolContext& context, OptionsModel* options, QmlCallRunner& runner);
    //! Marks the adapter unattached and drops the running action without its
    //! outcome. The texts are kept.
    void detach();

    //! The page's actions. Each of the five that call the node returns true
    //! when it has started, and then ends with actionFinished(), unless
    //! detach() or the runner's close at quit cuts it off. False, with the
    //! reason in the status line, when the adapter is unattached or the input
    //! is empty or not base64; false and nothing else while busy, and once the
    //! runner is closed at quit.
    //!
    //! inspect() reports on the input and leaves it as it was typed.
    Q_INVOKABLE bool inspect();
    //! sign() and combine() put the new PSGT in the input and the result. If the
    //! node cannot read it back, the texts stay as they are.
    Q_INVOKABLE bool sign();
    Q_INVOKABLE bool combine();
    Q_INVOKABLE bool submitToPool();
    //! finalize() puts the raw transaction, as hex, in the result only.
    Q_INVOKABLE bool finalize();
    //! Copies the result; false when it is empty.
    Q_INVOKABLE bool copyResult();
    //! Empties every text; false while busy.
    Q_INVOKABLE bool clear();

    //! Takes `psgt`, a serialized PSGT, as the input and the result, with its
    //! report if the node can read it (C++ only). The status line is emptied at the start. The texts
    //! change together with it once the node has described the PSGT, and no
    //! actionFinished() follows. False, and nothing changes, while busy,
    //! unattached, for no bytes, or once the runner is closed at quit.
    bool load(const std::vector<unsigned char>& psgt);

    int marker() const { return m_marker; }
    QString input() const { return m_input; }
    QString cosigners() const { return m_cosigners; }
    //! The report on the PSGT in the input, empty until an action has described
    //! it; an edit of the input empties it. Plain text: it holds strings that
    //! come from the PSGT.
    QString report() const { return m_report; }
    QString result() const { return m_result; }
    //! How the last action or load() ended, or why an action could not start;
    //! empty while one runs. Plain text: it can hold the node's words.
    QString statusText() const { return m_status_text; }
    bool statusIsError() const { return m_status_is_error; }
    bool busy() const { return m_action != 0; }

    //! Edits of the two boxes, refused while busy.
    void setInput(const QString& text);
    void setCosigners(const QString& text);

signals:
    void inputChanged();
    void cosignersChanged();
    void reportChanged();
    void resultChanged();
    void statusChanged();
    void busyChanged();
    //! An action has ended, and every property holds its outcome. `text` is the
    //! status line.
    void actionFinished(const QString& title, const QString& text);

private:
    struct Outcome;

    //! A call's steps, on the serial lane. It must capture neither this adapter
    //! nor a model.
    using Work = std::function<void(interfaces::PSGTPoolContext&, Outcome&)>;
    //! What the GUI thread makes of the outcome.
    using Deliver = std::function<void(const Outcome&)>;

    bool attached() const { return m_context != nullptr; }
    //! Reads the input's bytes. False when an action cannot start.
    bool readInput(std::vector<unsigned char>& bytes);
    //! Opens an action and posts its call.
    bool start(Work work, Deliver deliver);
    //! The outcome's decode failed: ends the action with the reason.
    bool endedByDecode(const Outcome& outcome);
    //! The node could not read the PSGT the outcome describes: ends the action
    //! with the reason.
    bool endedByDescription(const Outcome& outcome);

    void askToSign(const std::vector<unsigned char>& psgt);
    void postSign(quint64 action, quint64 gate_id, const std::vector<unsigned char>& psgt);
    void deliverSign(const Outcome& outcome);
    void deliverSubmit(const Outcome& outcome);

    //! Puts `psgt` in the input and the result.
    void setWorking(const std::vector<unsigned char>& psgt);
    //! Without a description the report is empty.
    void setReport(const Outcome& outcome);
    void setStatus(const QString& text, bool error);
    //! Ends the action with its status line and emits actionFinished().
    void finish(const QString& text, bool error);
    //! Clears busy.
    void endAction();
    //! Stores `value` and emits `changed`, unless `member` holds it already.
    void assign(QString& member, const QString& value, void (PsgtWorkbench::*changed)());

    int m_marker;
    WalletOpGate& m_gate;
    Clipboard& m_clipboard;
    interfaces::PSGTPoolContext* m_context{nullptr};
    OptionsModel* m_options{nullptr};
    QmlCallRunner* m_runner{nullptr};

    QString m_input;
    QString m_cosigners;
    QString m_report;
    QString m_result;
    QString m_status_text;
    bool m_status_is_error{false};

    quint64 m_last_action{0};
    //! The running action, 0 when idle. A delivery for any other one is
    //! dropped.
    quint64 m_action{0};
};

static_assert(!std::is_default_constructible_v<PsgtWorkbench>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_PSGTWORKBENCH_H
