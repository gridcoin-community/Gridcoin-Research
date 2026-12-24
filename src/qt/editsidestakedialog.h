// Copyright (c) 2014-2024 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_EDITSIDESTAKEDIALOG_H
#define BITCOIN_QT_EDITSIDESTAKEDIALOG_H

#include <QDialog>

QT_BEGIN_NAMESPACE
class QDataWidgetMapper;
QT_END_NAMESPACE

namespace Ui {
class EditSideStakeDialog;
}
class SideStakeTableModel;

/** Dialog for editing an address and associated information.
 */
class EditSideStakeDialog : public QDialog
{
    Q_OBJECT

public:
    enum Mode {
        NewSideStake,
        EditSideStake
    };

    explicit EditSideStakeDialog(Mode mode, QWidget* parent = nullptr);
    ~EditSideStakeDialog();

    void setModel(SideStakeTableModel* model);
    void loadRow(int row);

public slots:
    void accept();

private:
    bool saveCurrentRow();

    //! Refresh the "UTC: ..." echo label under a date picker so each window is
    //! auditable in both times (the value the node stores is the UTC one).
    void updateStartUtcEcho();
    void updateEndUtcEcho();

    Ui::EditSideStakeDialog *ui;
    Mode mode;
    SideStakeTableModel *model;
    int m_row;

    // The rule this dialog edits, by address: committed commands refresh the
    // model and the table may re-sort, so every write re-resolves its row from
    // this address instead of trusting m_row. In add mode it carries the raw
    // address the user typed, then the encoded address the add returned.
    QString address;

    // True while loadRow() drives the widgets: the pickers' signals must not
    // mistake a load for a user edit.
    bool m_loading{false};

    // The date pickers as the user left them. A side is written only when the
    // user touched it, so opening a rule whose stored epoch predates the picker
    // range cannot rewrite it: setDateTime() clamps the display, and the clamped
    // value differs from the stored one without any user intent.
    bool m_start_edited{false};
    bool m_end_edited{false};

    // Save failures decided in the dialog, before any node command runs.
    bool m_rule_gone{false};
    bool m_invalid_window{false};

    //! The loaded row's remainder flag and window (UTC epoch seconds, 0 =
    //! unconstrained), so the save issues only the commands that changed.
    bool m_loaded_remainder{false};
    qint64 m_loaded_start{0};
    qint64 m_loaded_end{0};
};
#endif // BITCOIN_QT_EDITSIDESTAKEDIALOG_H
