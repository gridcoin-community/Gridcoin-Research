// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_POLLTESTUTIL_H
#define BITCOIN_QT_QUICK_TEST_POLLTESTUTIL_H

#include "qmltestutil.h"

#include <amount.h>
#include <interfaces/voting.h>
#include <qt/guiipcworker.h>
#include <qt/quick/polllistmodel.h>
#include <qt/quick/qmlcallrunner.h>

#include <QAbstractItemModel>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QVariant>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace poll_test {

//! 2100-01-01: no test's clock passes it by itself.
constexpr int64_t FAR_END = 4102444800;

//! A version 3 poll with two answers and some votes.
inline interfaces::PollTableItem Poll(const std::string& txid, const std::string& title, int64_t expiration = FAR_END)
{
    interfaces::PollTableItem item;
    item.txid = txid;
    item.payload_version = 3;
    item.type_str = "Survey";
    item.title = title;
    item.question = "Question of " + title;
    item.url = "https://example.com/" + txid;
    item.start_time = 1700000000;
    item.expiration = expiration;
    item.duration_days = 21;
    item.weight_type = static_cast<int>(interfaces::PollWeightType::BALANCE_AND_MAGNITUDE);
    item.weight_type_str = "Magnitude+Balance";
    item.response_type = "Yes/No/Abstain";
    item.top_answer = "Yes";
    item.total_votes = 4;
    item.total_weight = 1000;
    item.active_weight = 4000;
    item.vote_percent_avw = 25.0;
    item.choices = {{"Yes", 3.0, 750}, {"No", 1.0, 250}};
    return item;
}

inline QVariant Value(const QAbstractItemModel* model, int row, int role)
{
    return model->data(model->index(row, 0), role);
}

//! The ids of the polls a list shows, in its order.
inline QStringList Ids(const QAbstractItemModel* model)
{
    QStringList ids;
    for (int row = 0; row < model->rowCount(); ++row) ids << Value(model, row, PollListModel::IdRole).toString();
    return ids;
}

//! The value a list holds for the poll `id`, or an invalid one.
inline QVariant ValueOf(const QAbstractItemModel* model, const QString& id, int role)
{
    const int row = Ids(model).indexOf(id);
    return row < 0 ? QVariant() : Value(model, row, role);
}

//! Runs every pooled read to its delivery, with the one more a delivery may
//! post. No read may be held.
inline void Settle()
{
    for (int i = 0; i < 3; ++i) {
        QThreadPool::globalInstance()->waitForDone();
        qml_test::PumpFor(std::chrono::milliseconds(10));
    }
}

//! Runs what the modal worker and the serial lane were given to its delivery,
//! and what those deliveries ask of them in turn: a passphrase check, the call
//! it allows, and one that follows its result. False when the lane takes no
//! call or does not end. Neither may be held.
inline bool SettleCalls(GuiIpcWorker& worker, QmlCallRunner& runner)
{
    for (int i = 0; i < 3; ++i) {
        worker.Drain();
        const auto done = std::make_shared<bool>(false);
        if (!runner.postSerial([] {}, [done] { *done = true; })) return false;
        if (!qml_test::PumpUntil([&done] { return *done; }, qml_test::WAIT_BOUND)) return false;
    }
    // What the last delivery queued.
    qml_test::PumpFor(std::chrono::milliseconds(30));
    return true;
}

} // namespace poll_test

#endif // BITCOIN_QT_QUICK_TEST_POLLTESTUTIL_H
