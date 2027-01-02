// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/psgtworkbench.h>

#include <interfaces/psgt.h>
#include <interfaces/wallet.h>
#include <qt/bitcoinunits.h>
#include <qt/multisigndialog.h>
#include <qt/optionsmodel.h>
#include <qt/quick/clipboard.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/walletopgate.h>

#include <QCoreApplication>
#include <QJSEngine>
#include <QStringList>

#include <memory>
#include <string>
#include <utility>

// The texts are the Widgets dialog's own, looked up in its context with its
// tr(), but for the one that another wallet operation is open, which is
// SendCoinsDialog's.

namespace {

QString YesNo(bool yes)
{
    return yes ? MultisignPSGTDialog::tr("yes") : MultisignPSGTDialog::tr("no");
}

QString DecodeFailed(const QString& reason)
{
    return MultisignPSGTDialog::tr("Could not decode PSGT: %1").arg(reason);
}

QString CosignerDecodeFailed(const QString& reason)
{
    return MultisignPSGTDialog::tr("Could not decode a co-signer PSGT: %1").arg(reason);
}

QString DecodedText(const interfaces::PSGTDescription& description)
{
    return MultisignPSGTDialog::tr("Decoded %1 input(s), %2 output(s).")
        .arg(description.inputs.size())
        .arg(description.outputs.size());
}

} // namespace

//! What an action's call read and did, each part set only by the actions that
//! take that step. A plain value.
struct PsgtWorkbench::Outcome {
    interfaces::PSGTDecodeResult decoded;
    interfaces::PSGTSignResult signing;
    interfaces::PSGTCombineResult combining;
    interfaces::PSGTPoolStatus pool;
    interfaces::PSGTSubmitResult submitting;
    interfaces::PSGTFinalizeResult finalizing;
    interfaces::PSGTDescription description;
    bool has_signature{false};

    //! Any thread but the GUI's: decodes `bytes`; false when the node refuses
    //! them.
    bool Decode(interfaces::PSGTPoolContext& context, const interfaces::PSGTBytes& bytes)
    {
        decoded = context.decodePSGT(bytes);
        return decoded.ok;
    }
    //! Any thread but the GUI's: reads what the report on `psgt` shows.
    void Describe(interfaces::PSGTPoolContext& context, const interfaces::PSGTBytes& psgt)
    {
        description = context.describePSGT(psgt);
        has_signature = context.walletHasSignature(psgt);
    }
};

PsgtWorkbench::PsgtWorkbench(int marker, WalletOpGate& gate, Clipboard& clipboard)
    : QObject(nullptr), m_marker(marker), m_gate(gate), m_clipboard(clipboard)
{
}

PsgtWorkbench::~PsgtWorkbench() = default;

PsgtWorkbench* PsgtWorkbench::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("PsgtWorkbench::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->psgtWorkbench(), QJSEngine::CppOwnership);
    return &provider->psgtWorkbench();
}

void PsgtWorkbench::attach(interfaces::PSGTPoolContext& context, OptionsModel* options, QmlCallRunner& runner)
{
    m_context = &context;
    m_options = options;
    m_runner = &runner;
}

void PsgtWorkbench::detach()
{
    m_context = nullptr;
    m_options = nullptr;
    m_runner = nullptr;
    // No outcome: the action ends silently, as the gate's request does.
    if (busy()) endAction();
}

void PsgtWorkbench::assign(QString& member, const QString& value, void (PsgtWorkbench::*changed)())
{
    if (member == value) return;
    member = value;
    emit (this->*changed)();
}

void PsgtWorkbench::setInput(const QString& text)
{
    if (busy()) return;
    // The report is on the input. It goes first, so that nobody sees it with
    // the new text.
    if (text != m_input) assign(m_report, QString(), &PsgtWorkbench::reportChanged);
    assign(m_input, text, &PsgtWorkbench::inputChanged);
}

void PsgtWorkbench::setCosigners(const QString& text)
{
    if (busy()) return;
    assign(m_cosigners, text, &PsgtWorkbench::cosignersChanged);
}

void PsgtWorkbench::setStatus(const QString& text, bool error)
{
    if (text == m_status_text && error == m_status_is_error) return;
    m_status_text = text;
    m_status_is_error = error;
    emit statusChanged();
}

void PsgtWorkbench::setWorking(const std::vector<unsigned char>& psgt)
{
    const QString text = MultisignPSGTDialog::EncodePSGTText(psgt);
    assign(m_input, text, &PsgtWorkbench::inputChanged);
    assign(m_result, text, &PsgtWorkbench::resultChanged);
}

void PsgtWorkbench::setReport(const Outcome& outcome)
{
    if (!outcome.description.valid) {
        assign(m_report, QString(), &PsgtWorkbench::reportChanged);
        return;
    }
    const int unit = m_options ? m_options->getDisplayUnit() : static_cast<int>(BitcoinUnits::BTC);
    assign(m_report,
           MultisignPSGTDialog::DescribePSGT(outcome.description, unit) +
               MultisignPSGTDialog::tr("This wallet's signature present: %1\n").arg(YesNo(outcome.has_signature)),
           &PsgtWorkbench::reportChanged);
}

void PsgtWorkbench::endAction()
{
    m_action = 0;
    emit busyChanged();
}

void PsgtWorkbench::finish(const QString& text, bool error)
{
    setStatus(text, error);
    endAction();
    emit actionFinished(MultisignPSGTDialog::tr("Multisign (PSGT)"), text);
}

bool PsgtWorkbench::readInput(std::vector<unsigned char>& bytes)
{
    if (busy()) return false;
    if (!attached()) {
        setStatus(MultisignPSGTDialog::tr("PSGT support is not available."), true);
        return false;
    }
    if (m_input.trimmed().isEmpty()) {
        setStatus(MultisignPSGTDialog::tr("Paste a base64 PSGT first."), true);
        return false;
    }
    if (!MultisignPSGTDialog::DecodePSGTText(m_input, bytes)) {
        setStatus(DecodeFailed(MultisignPSGTDialog::tr("invalid base64")), true);
        return false;
    }
    return true;
}

bool PsgtWorkbench::start(Work work, Deliver deliver)
{
    const quint64 action = m_last_action + 1;
    // The context outlives the call, since the lane is drained before it is
    // detached.
    interfaces::PSGTPoolContext& context = *m_context;
    auto outcome = std::make_shared<Outcome>();
    if (!m_runner->postSerial([&context, outcome, work = std::move(work)] { work(context, *outcome); },
                              [this, action, outcome, deliver = std::move(deliver)] {
                                  if (m_action == action) deliver(*outcome);
                              })) {
        // Only a runner closed at quit refuses.
        return false;
    }
    m_last_action = action;
    m_action = action;
    emit busyChanged();
    setStatus(QString(), false);
    return true;
}

bool PsgtWorkbench::endedByDecode(const Outcome& outcome)
{
    if (outcome.decoded.ok) return false;
    finish(DecodeFailed(QString::fromStdString(outcome.decoded.error)), true);
    return true;
}

bool PsgtWorkbench::endedByDescription(const Outcome& outcome)
{
    if (outcome.description.valid) return false;
    finish(DecodeFailed(QString::fromStdString(outcome.description.error)), true);
    return true;
}

bool PsgtWorkbench::inspect()
{
    std::vector<unsigned char> bytes;
    if (!readInput(bytes)) return false;
    return start(
        [bytes](interfaces::PSGTPoolContext& context, Outcome& outcome) {
            if (outcome.Decode(context, bytes)) outcome.Describe(context, outcome.decoded.psgt);
        },
        [this](const Outcome& outcome) {
            if (endedByDecode(outcome)) return;
            setReport(outcome);
            if (endedByDescription(outcome)) return;
            finish(DecodedText(outcome.description), false);
        });
}

bool PsgtWorkbench::sign()
{
    std::vector<unsigned char> bytes;
    if (!readInput(bytes)) return false;
    // Only the decode: no passphrase is asked for a PSGT the node refuses.
    return start([bytes](interfaces::PSGTPoolContext& context, Outcome& outcome) { outcome.Decode(context, bytes); },
                 [this](const Outcome& outcome) {
                     if (!endedByDecode(outcome)) askToSign(outcome.decoded.psgt);
                 });
}

void PsgtWorkbench::askToSign(const std::vector<unsigned char>& psgt)
{
    const quint64 action = m_action;
    const quint64 gate_id = m_gate.begin(
        CapabilityKind::SignPSGT,
        [this, action, psgt](quint64 granted_id) { postSign(action, granted_id, psgt); },
        [this, action](quint64, WalletOpGate::Result) {
            if (m_action == action) finish(MultisignPSGTDialog::tr("Wallet unlock was cancelled."), true);
        });
    if (gate_id == 0) {
        // The prompt latch is held, or the runner, closed at quit, refused the
        // read. Neither callback runs.
        finish(QCoreApplication::translate("SendCoinsDialog", "Another wallet operation is in progress. Please try again when it has finished."), true);
    }
}

void PsgtWorkbench::postSign(quint64 action, quint64 gate_id, const std::vector<unsigned char>& psgt)
{
    if (m_action != action) {
        m_gate.end(gate_id);
        return;
    }
    interfaces::PSGTPoolContext& context = *m_context;
    auto outcome = std::make_shared<Outcome>();
    // A refused post leaves the action running; detach drops it.
    (void)m_gate.post(
        gate_id,
        [&context, outcome, psgt](interfaces::Wallet&) {
            outcome->signing = context.signPSGT(psgt);
            if (outcome->signing.ok) outcome->Describe(context, outcome->signing.psgt);
        },
        [this, action, gate_id, outcome] {
            m_gate.end(gate_id);
            if (m_action == action) deliverSign(*outcome);
        });
}

void PsgtWorkbench::deliverSign(const Outcome& outcome)
{
    const interfaces::PSGTSignResult& signing = outcome.signing;
    if (!signing.ok) {
        finish(MultisignPSGTDialog::tr("Signing failed: %1").arg(QString::fromStdString(signing.error)), true);
        return;
    }
    // A PSGT the node cannot read back, as one above its size limit, is of no
    // use to any action: the texts stay as they are.
    if (endedByDescription(outcome)) return;
    // The signed PSGT is the new working one, so it can be combined, submitted
    // or finalized.
    setWorking(signing.psgt);
    setReport(outcome);

    QString text = MultisignPSGTDialog::tr("Signed %1 input(s) with this wallet. Complete: %2.")
                       .arg(signing.signed_now)
                       .arg(YesNo(signing.complete));
    if (signing.needs_data > 0) {
        text += QStringLiteral(" ") + MultisignPSGTDialog::tr("%n input(s) still need a previous transaction or redeem "
                                                              "script before they can be signed.", nullptr, signing.needs_data);
    }
    if (signing.could_not_sign > 0) {
        text += QStringLiteral(" ") + MultisignPSGTDialog::tr("%n input(s) the wallet holds keys for could not be signed.",
                                                              nullptr, signing.could_not_sign);
    }
    finish(text, signing.could_not_sign > 0 || !signing.complete);
}

bool PsgtWorkbench::combine()
{
    std::vector<unsigned char> bytes;
    if (!readInput(bytes)) return false;

    std::vector<interfaces::PSGTBytes> others;
    bool others_valid = true;
    const QStringList lines = m_cosigners.split(QLatin1Char('\n'));
    for (const QString& line : lines) {
        if (line.trimmed().isEmpty()) continue;
        interfaces::PSGTBytes other;
        if (!MultisignPSGTDialog::DecodePSGTText(line, other)) {
            others_valid = false;
            break;
        }
        others.push_back(std::move(other));
    }

    // The input is checked first, as in Widgets, so its fault is the one told
    // when both have one.
    const auto count = others.size() + 1;
    const bool can_combine = others_valid && !others.empty();
    return start(
        [bytes, others, can_combine](interfaces::PSGTPoolContext& context, Outcome& outcome) {
            if (!outcome.Decode(context, bytes) || !can_combine) return;
            std::vector<interfaces::PSGTBytes> psgts{outcome.decoded.psgt};
            psgts.insert(psgts.end(), others.begin(), others.end());
            outcome.combining = context.combinePSGTs(psgts);
            if (outcome.combining.ok) outcome.Describe(context, outcome.combining.psgt);
        },
        [this, count, others_valid](const Outcome& outcome) {
            if (endedByDecode(outcome)) return;
            if (!others_valid) {
                finish(CosignerDecodeFailed(MultisignPSGTDialog::tr("invalid base64")), true);
                return;
            }
            if (count < 2) {
                finish(MultisignPSGTDialog::tr("Add at least one co-signer PSGT to combine."), true);
                return;
            }
            const interfaces::PSGTCombineResult& combining = outcome.combining;
            if (!combining.ok) {
                // No reason means the PSGTs are not of one transaction.
                finish(combining.error.empty()
                           ? MultisignPSGTDialog::tr("PSGTs do not refer to the same transaction.")
                           : CosignerDecodeFailed(QString::fromStdString(combining.error)),
                       true);
                return;
            }
            // As after a signing.
            if (endedByDescription(outcome)) return;
            setWorking(combining.psgt);
            setReport(outcome);
            finish(MultisignPSGTDialog::tr("Combined %1 PSGT(s).").arg(count), false);
        });
}

bool PsgtWorkbench::submitToPool()
{
    std::vector<unsigned char> bytes;
    if (!readInput(bytes)) return false;
    return start(
        [bytes](interfaces::PSGTPoolContext& context, Outcome& outcome) {
            if (!outcome.Decode(context, bytes)) return;
            outcome.pool = context.poolStatus();
            if (!outcome.pool.active) return;
            // As in Widgets, a PSGT this wallet has not signed is not
            // submitted.
            outcome.has_signature = context.walletHasSignature(outcome.decoded.psgt);
            if (!outcome.has_signature) return;
            outcome.submitting = context.submitPSGTToPool(outcome.decoded.psgt);
        },
        [this](const Outcome& outcome) { deliverSubmit(outcome); });
}

void PsgtWorkbench::deliverSubmit(const Outcome& outcome)
{
    if (endedByDecode(outcome)) return;
    if (!outcome.pool.active) {
        finish(MultisignPSGTDialog::tr("The PSGT pool is unavailable: block v15 has not activated on "
                                       "this network, or this node is still syncing."), true);
        return;
    }
    if (!outcome.has_signature) {
        finish(MultisignPSGTDialog::tr("Sign the PSGT with this wallet before submitting it to the pool."), true);
        return;
    }
    const interfaces::PSGTSubmitResult& submitting = outcome.submitting;
    const QString reason = QString::fromStdString(submitting.error);
    if (!submitting.decoded) {
        finish(DecodeFailed(reason), true);
        return;
    }
    if (!submitting.validated) {
        finish(MultisignPSGTDialog::tr("The pool rejected this PSGT (%1): %2")
                   .arg(QString::fromStdString(submitting.reject_text), reason),
               true);
        return;
    }
    switch (submitting.add_status) {
    case interfaces::PSGTPoolAddStatus::ACCEPTED_NEW:
        finish(MultisignPSGTDialog::tr("Submitted to the pool. Co-signers have been notified."), false);
        return;
    case interfaces::PSGTPoolAddStatus::ACCEPTED_REPLACEMENT:
        finish(MultisignPSGTDialog::tr("Submitted to the pool, superseding your earlier PSGT. "
                                       "Co-signers have been notified."), false);
        return;
    case interfaces::PSGTPoolAddStatus::DUPLICATE:
    case interfaces::PSGTPoolAddStatus::REJECTED_POOL_FULL:
    case interfaces::PSGTPoolAddStatus::REJECTED_NOT_BETTER:
    case interfaces::PSGTPoolAddStatus::REJECTED_NOT_INITIATOR:
        break;
    }
    // Also a status this build does not know, so that the action always ends.
    finish(MultisignPSGTDialog::tr("The pool did not accept this PSGT: %1").arg(reason), true);
}

bool PsgtWorkbench::finalize()
{
    std::vector<unsigned char> bytes;
    if (!readInput(bytes)) return false;
    return start(
        [bytes](interfaces::PSGTPoolContext& context, Outcome& outcome) {
            if (!outcome.Decode(context, bytes)) return;
            outcome.finalizing = context.finalizeToRawTxHex(outcome.decoded.psgt);
            if (!outcome.finalizing.complete) outcome.Describe(context, outcome.decoded.psgt);
        },
        [this](const Outcome& outcome) {
            if (endedByDecode(outcome)) return;
            const interfaces::PSGTFinalizeResult& finalizing = outcome.finalizing;
            if (!finalizing.complete) {
                // No reason means that signatures are missing.
                setReport(outcome);
                finish(finalizing.error.empty()
                           ? MultisignPSGTDialog::tr("PSGT is not complete yet; cannot finalize.")
                           : DecodeFailed(QString::fromStdString(finalizing.error)),
                       true);
                return;
            }
            assign(m_result, QString::fromStdString(finalizing.raw_tx_hex), &PsgtWorkbench::resultChanged);
            finish(MultisignPSGTDialog::tr("Finalized. Raw transaction hex is ready to broadcast (e.g. via sendrawtransaction)."), false);
        });
}

bool PsgtWorkbench::copyResult()
{
    if (m_result.isEmpty()) return false;
    m_clipboard.setText(m_result);
    return true;
}

bool PsgtWorkbench::clear()
{
    if (busy()) return false;
    assign(m_input, QString(), &PsgtWorkbench::inputChanged);
    assign(m_cosigners, QString(), &PsgtWorkbench::cosignersChanged);
    assign(m_report, QString(), &PsgtWorkbench::reportChanged);
    assign(m_result, QString(), &PsgtWorkbench::resultChanged);
    setStatus(QString(), false);
    return true;
}

bool PsgtWorkbench::load(const std::vector<unsigned char>& psgt)
{
    if (busy() || !attached() || psgt.empty()) return false;
    return start([psgt](interfaces::PSGTPoolContext& context, Outcome& outcome) { outcome.Describe(context, psgt); },
                 [this, psgt](const Outcome& outcome) {
                     setWorking(psgt);
                     setReport(outcome);
                     if (outcome.description.valid) {
                         setStatus(DecodedText(outcome.description), false);
                     } else {
                         setStatus(DecodeFailed(QString::fromStdString(outcome.description.error)), true);
                     }
                     endAction();
                 });
}
