#!/usr/bin/env bash
#
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
#
# Checks on the QML front end's two trees.
#
# src/qt/quick, the C++ module, does not hold the GUI thread for a prompt or a
# long call: every prompt is a request, then a signal, then an answer, and a
# long call runs on one of QmlCallRunner's lanes, or on the modal GuiIpcWorker
# for a passphrase check. Two waits are by design: QmlCallRunner::drain(), where
# teardown waits for an in-flight serial call, and qml_main.cpp's start-up error
# box, shown before any event loop runs (the first check does not scan
# qml_main.cpp). WalletOpGate::detach(), which QmlFrontEnd::detachWallet calls
# after that drain, does not wait for a passphrase check still running: it
# cancels it, and ends a capability already granted with one wallet call on the
# GUI thread. The first check is a tripwire for the common
# constructs that block or spin a nested event loop, not a proof that none
# exists: QEventLoop, an exec call, a blocking queued connection (including
# GUIUtil's helper that returns one), waitForFinished, waitForDone,
# processEvents, qWait, a QFuture result, and the static dialogs of
# QMessageBox, QFileDialog, QInputDialog, QColorDialog and QFontDialog. The
# module's tests (src/qt/quick/test/) are not scanned: a test may run the
# application's own event loop, as the quit test does.
#
# The second check fails on the message, file and input dialog classes named
# anywhere in the module, qml_main.cpp included, and not only on the static
# calls the first check matches: the module's prompts are QML. The one
# allowed use is qml_main.cpp's start-up error box above, its include and its
# one call, matched by their text at any line, so another dialog in that file
# fails unless its line repeats one of those two texts. The third check fails
# on the Widgets models' synchronous unlock contract (the model's unlock
# request and its scoped unlock context), on the Widgets voting, address-book,
# options and sidestake-table calls that run it, and on the wallet interface's
# calls that unlock the wallet beyond one operation, or widen or narrow its
# unlock (unlockWallet, restrictToStakingOnly and the retired elevateWallet):
# the module asks for the passphrase through its wallet-operation gate instead,
# whose capability authorises one operation. The one allowed use, by its text,
# is SideStakeListModel's add: the sidestake table tries the node first and asks
# only after a refusal, nothing in the module answers that request, and under a
# capability the gate began the node does not refuse. The table's setData and
# removeRows reach the same request, and cannot be told by name from every other
# model's. All three grep the text, the third as whole words, so the module's
# comments name none of these words either.
#
# src/qt/qml, the carried QML front end, holds QML only, so the module's checks
# cannot be sidestepped there. Only the files listed below still bind the
# context properties of the branch they came from, and only they may; a change
# that binds a file to Gridcoin.Qml removes it from the list. A listed
# file that binds none of them fails too, so the list never outgrows the tree.
#
# The root, src/qt/qml/WindowManager.qml, restores its main window only from
# the tray: it binds no Qt.application state. It changes a window's state only
# through the QWindow methods, never by assigning visible or visibility: Qt 6.7
# and later defer that assignment for a window whose parent is the root Item.
#
# Neither tree may name Apple's SF Pro fonts: the QML front end takes its font
# family from Fonts.uiFamily (the platform's system font on Apple platforms,
# the bundled Inter elsewhere), and SF Pro's licence does not allow bundling
# it, so no file under src/qt may be one.

export LC_ALL=C

cd "$(git rev-parse --show-toplevel)" || exit 1

EXIT_CODE=0

if [ -z "$(git ls-files -- src/qt/quick ':!src/qt/quick/test')" ]; then
    echo "lint-qml-module: found no files under src/qt/quick; the pathspec is wrong."
    exit 1
fi
if [ -z "$(git ls-files -- src/qt/qml)" ]; then
    echo "lint-qml-module: found no files under src/qt/qml; the pathspec is wrong."
    exit 1
fi

PATTERN='QEventLoop|\bexec[[:space:]]*\(|BlockingQueuedConnection|blockingGUIThreadConnection|waitForFinished|waitForDone|processEvents|qWait|(\.|->)result[[:space:]]*\(|QMessageBox::(critical|warning|information|question|about)|QFileDialog::get|QInputDialog::get|QColorDialog::getColor|QFontDialog::getFont'
OUTPUT=$(git grep -n -E "${PATTERN}" -- src/qt/quick ':!src/qt/quick/test' ':!src/qt/quick/qml_main.cpp')
RC=$? # 0: a match, 1: no match, anything else: git grep failed
if [ ${RC} -eq 0 ]; then
    echo "Blocking construct(s) in the QML module (src/qt/quick, tests excluded):"
    echo "${OUTPUT}"
    EXIT_CODE=1
elif [ ${RC} -ne 1 ]; then
    echo "lint-qml-module: git grep failed (exit ${RC})."
    exit 1
fi

DIALOG_PATTERN='QMessageBox|QFileDialog|QInputDialog'
# qml_main.cpp's start-up error box, by text: its include and its one call.
DIALOG_ALLOWED='^src/qt/quick/qml_main\.cpp:[0-9]+:(#include <QMessageBox>|[[:space:]]+QMessageBox::critical\(nullptr, PACKAGE_NAME,)$'
OUTPUT=$(git grep -n -E "${DIALOG_PATTERN}" -- src/qt/quick ':!src/qt/quick/test')
RC=$? # 0: a match, 1: no match, anything else: git grep failed
if [ ${RC} -gt 1 ]; then
    echo "lint-qml-module: git grep failed (exit ${RC})."
    exit 1
fi
OUTPUT=$(grep -v -E "${DIALOG_ALLOWED}" <<< "${OUTPUT}")
if [ -n "${OUTPUT}" ]; then
    echo "Widgets dialog(s) in the QML module (src/qt/quick, tests excluded; only qml_main.cpp's start-up error box is allowed); prompt through a request, a signal and an answer instead:"
    echo "${OUTPUT}"
    EXIT_CODE=1
fi

UNLOCK_PATTERN='\b(requestUnlock|UnlockContext|sendVote|sendPoll|addRow|elevateSettingsBeforeChange|elevateSettingsAfterRefusal|unlockWallet|elevateWallet|restrictToStakingOnly)\b'
# SideStakeListModel's add, by text.
UNLOCK_ALLOWED='^src/qt/quick/sidestakelistmodel\.cpp:[0-9]+:[[:space:]]+if \(m_table->addRow\(address, allocation, description\)\.isEmpty\(\)\) \{$'
OUTPUT=$(git grep -n -E "${UNLOCK_PATTERN}" -- src/qt/quick ':!src/qt/quick/test')
RC=$? # 0: a match, 1: no match, anything else: git grep failed
if [ ${RC} -gt 1 ]; then
    echo "lint-qml-module: git grep failed (exit ${RC})."
    exit 1
fi
OUTPUT=$(grep -v -E "${UNLOCK_ALLOWED}" <<< "${OUTPUT}")
if [ -n "${OUTPUT}" ]; then
    echo "The QML module reaches the synchronous unlock contract, or unlocks the wallet beyond one operation, or widens or narrows its unlock (src/qt/quick, tests excluded); ask through the wallet-operation gate instead:"
    echo "${OUTPUT}"
    EXIT_CODE=1
fi

# WalletModel drains the wallet's events and hands each batch to every reader
# (walletEventsDrained). A second drain would take events from the others.
OUTPUT=$(git grep -n -E '\bdrainEvents\b' -- src/qt/quick ':!src/qt/quick/test')
RC=$? # 0: a match, 1: no match, anything else: git grep failed
if [ ${RC} -eq 0 ]; then
    echo "The QML module drains wallet events itself (src/qt/quick, tests excluded); connect to WalletModel::walletEventsDrained instead:"
    echo "${OUTPUT}"
    EXIT_CODE=1
elif [ ${RC} -ne 1 ]; then
    echo "lint-qml-module: git grep failed (exit ${RC})."
    exit 1
fi

OUTPUT=$(git ls-files -- 'src/qt/qml/*.cpp' 'src/qt/qml/*.h')
if [ -n "${OUTPUT}" ]; then
    echo "C++ under the carried QML tree (src/qt/qml holds QML only):"
    echo "${OUTPUT}"
    EXIT_CODE=1
fi

LEGACY_PATTERN='_(initModel|clientModel|walletModel|researcherModel|mrcModel|votingModel|sendCoinsController|nativeDialog)\b'
LEGACY_ALLOWED=(
    src/qt/qml/EditAddressDialog.qml
    src/qt/qml/ReceiveView.qml
)
OUTPUT=$(git grep -l -E "${LEGACY_PATTERN}" -- src/qt/qml)
RC=$? # 0: a match, 1: no match, anything else: git grep failed
if [ ${RC} -gt 1 ]; then
    echo "lint-qml-module: git grep failed (exit ${RC})."
    exit 1
fi
while IFS= read -r FILE; do
    [ -n "${FILE}" ] || continue
    LISTED=0
    for ALLOWED in "${LEGACY_ALLOWED[@]}"; do
        if [ "${FILE}" = "${ALLOWED}" ]; then
            LISTED=1
            break
        fi
    done
    if [ ${LISTED} -eq 0 ]; then
        echo "${FILE} uses a context property of the branch the QML came from; bind it to Gridcoin.Qml instead:"
        git grep -n -E "${LEGACY_PATTERN}" -- "${FILE}"
        EXIT_CODE=1
    fi
done <<< "${OUTPUT}"
for ALLOWED in "${LEGACY_ALLOWED[@]}"; do
    if ! grep -q -x -F -- "${ALLOWED}" <<< "${OUTPUT}"; then
        echo "${ALLOWED} is listed but binds no legacy name; remove it from LEGACY_ALLOWED."
        EXIT_CODE=1
    fi
done

OUTPUT=$(git grep -n 'Qt\.application' -- src/qt/qml/WindowManager.qml)
RC=$? # 0: a match, 1: no match, anything else: git grep failed
if [ ${RC} -eq 0 ]; then
    echo "WindowManager.qml binds Qt.application; the root restores its main window from the tray only:"
    echo "${OUTPUT}"
    EXIT_CODE=1
elif [ ${RC} -ne 1 ]; then
    echo "lint-qml-module: git grep failed (exit ${RC})."
    exit 1
fi

OUTPUT=$(git grep -n -E '\.(visible|visibility)[[:space:]]*=([^=]|$)' -- src/qt/qml/WindowManager.qml)
RC=$? # 0: a match, 1: no match, anything else: git grep failed
if [ ${RC} -eq 0 ]; then
    echo "WindowManager.qml assigns visible or visibility on a window; Qt 6.7+ defers that assignment for a window parented to the root Item (doc/qml-module-api.md section 8), so call show(), showNormal(), showMinimized(), showMaximized(), setVisible() or hide() instead:"
    echo "${OUTPUT}"
    EXIT_CODE=1
elif [ ${RC} -ne 1 ]; then
    echo "lint-qml-module: git grep failed (exit ${RC})."
    exit 1
fi

OUTPUT=$(git grep -n -i -E 'SF[ -]Pro' -- src/qt/qml src/qt/quick)
RC=$? # 0: a match, 1: no match, anything else: git grep failed
if [ ${RC} -eq 0 ]; then
    echo "SF Pro named under src/qt/qml or src/qt/quick (its licence does not allow embedding it):"
    echo "${OUTPUT}"
    EXIT_CODE=1
elif [ ${RC} -ne 1 ]; then
    echo "lint-qml-module: git grep failed (exit ${RC})."
    exit 1
fi
OUTPUT=$(git ls-files -- 'src/qt/*SF-Pro*')
if [ -n "${OUTPUT}" ]; then
    echo "SF Pro font file(s) under src/qt:"
    echo "${OUTPUT}"
    EXIT_CODE=1
fi

exit ${EXIT_CODE}
