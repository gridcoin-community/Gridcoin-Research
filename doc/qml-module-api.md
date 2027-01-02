# The Gridcoin.Qml module

This document records the names, units and threading rules of `Gridcoin.Qml`, the C++ side
of a QML front end (`src/qt/quick`). It describes what the module provides now and which
names later changes will add.

## 1. Building

- Configure with `-DENABLE_QML=ON`. It needs `-DENABLE_GUI=ON -DUSE_QT6=ON` and Qt 6.4 or
  later with the Qml and Quick components. The option is off by default.
- The module is `Gridcoin.Qml`: the backing library is `gridcoinqml` and the plugin target is
  `gridcoinqmlplugin`.
- The tests are `test_gridcoin-qml`, built into `<build>/qmltest/`. It is registered with
  CTest as `gridcoin_qml_tests`.
- With the option the build also produces `gridcoinresearch-qml` in `<build>/bin/`: the GUI
  with the QML front end (section 8). Without the option the module is not built; the default
  build still changes in the core-message routing, the detach step, the detach guard's reap of
  the global thread pool, and the process's exit status, which is now the one
  `StartGridcoinQt` returns.
- On Debian 12 or later and Ubuntu 24.04 or later (Ubuntu 22.04's Qt 6.2 is below the 6.4
  floor) the module needs `qt6-declarative-dev` to build. At run time the module
  needs `qml6-module-qtquick`; the carried tree also needs `qml6-module-qtquick-controls`,
  `-layouts`, `-templates`, `-window`, `-shapes`, `qml6-module-qt-labs-platform`,
  `qml6-module-qtqml-models`, `qml6-module-qtqml-workerscript`,
  `qml6-module-qt5compat-graphicaleffects` and `libqt6shadertools6`. For its SVG icons it also
  needs `qt6-svg-plugins` where the archive ships Qt's SVG image plugin as a package of its
  own (`install_deps` installs it there). Five carried files import
  `QtQml`, among them the root `WindowManager.qml` that `gridcoinresearch-qml` loads, the theme
  and the clock, so the executable and `test_gridcoin-qml` (which loads them) need
  `qml6-module-qtqml-models`. Three carried files import `Qt5Compat.GraphicalEffects`
  (section 8), whose types do not load without Qt Shader Tools. The backup's folder button
  needs `qml6-module-qtquick-dialogs` and `qml6-module-qt-labs-folderlistmodel`; without them
  only that button is missing.
- `install_dependencies.sh` with `ENABLE_QML=true` installs the Qt5Compat GraphicalEffects
  module and the folder button's two modules only on Debian, Ubuntu and Linux Mint. On every
  other system a QML build installs them, with Qt Shader Tools, by hand.
- `gridcoinresearch-qml` compiles its QML root at start, before it opens its log or connects
  to a daemon, and exits with a message naming what failed when the root does not compile;
  when the Qt5Compat effects module is the cause, the message says so.

## 2. Names available now

Units rule: an amount is exposed as a `qint64` count of halfords plus a formatted string,
never as a floating-point GRC value. An enumeration is a `Q_ENUM` of the module, never an
integer literal.

The status singletons below are owned by the provider, as `Shell` and `Splash` are, and are
attached to the models by `QmlFrontEnd::attachModels` and detached by the matching detach
hooks. Unattached, every invokable is safe and does nothing, or returns 0 or false, except that
`DebugInfo.openDebugLog()` opens the log when a connection has told its path, `Network`
keeps the range and the count of visible windows, `Polls.chooseSort` still sorts, and
`Polls.snapshot` still returns a poll that a list holds. The
"Lane" of a name is where the read behind it runs (section 6): serial, pooled, or none (a
model signal's argument, the model's cached state or the state the core pushes, read on the
GUI thread). The state the core pushes (`GuiStateCache`, GUI thread only) is read on the GUI
thread, when a read is delivered.

`ClientStatus` (singleton): the block height, sync, connections, staking, warnings and
scraper state.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `numBlocks`, `numBlocksPeers` | properties, int | The height and the peers' height. Lane: none (`numBlocksChanged`), seeded at attach from the pushed state when the attach read is delivered; the height is -1 before the first push. |
| `blocksText` | property, string | The height, plus " of <peers> (<p>%)" while not in sync and behind the peers, as `OverviewPage::setHeight` shows it. |
| `inSync` | property, bool | `BitcoinGUI::setNumBlocks`'s rule: connected, a tip under 90 minutes old, and the peers' height reached. Lane: serial (the status read's connection count), with the pushed tip time read at its delivery. |
| `syncState` | property, enum `SyncState` | `NoConnections`, `CatchingUp` or `UpToDate`, by the same rule. Lane: serial. |
| `syncProgress` | property, int | 0, 25, 50, 75 or 90: the largest not above the height's percentage of the peers' height. |
| `syncToolTip` | property, string | `setNumBlocks`'s tooltip (rich text). Lane: serial. |
| `numConnections`, `connectionLevel`, `connectionToolTip` | properties | The connection count, its icon level (0 to 4, as `setNumConnections`) and its tooltip. Lane: none (`numConnectionsChanged`) and serial (the status read). |
| `difficulty`, `networkWeight`, `coinWeight` | properties, double | Not amounts. Lane: none (`difficultyChanged`, `minerStatusChanged`), seeded at attach from the pushed state when the attach read is delivered. |
| `coinWeightText` | property, string | The coin weight with no decimals, "#.##" while masked. |
| `stakingState` | property, enum `StakingState` | `Staking`, `NotStaking` or `UnableToStake`: `updateStakingIcon`'s three arms. Lane: none (`minerStatusChanged`), seeded at attach from the pushed state when the attach read is delivered. |
| `stakingToolTip` | property, string | `updateStakingIcon`'s tooltip (rich text, the miner warnings escaped), formatted again at each status read and at each change of the mask. While values are masked the coin weight and the estimated staking frequency in it read "#.##". |
| `statusBarWarnings`, `minerWarnings` | properties, string | `ClientModel::getStatusBarWarnings`' rule, copied, over the node's warnings (read on the serial lane) and the pushed difficulty, staking flag and miner errors; and `getMinerWarnings`. Both are formed when each status read is delivered, whatever the sync state; shown as plain text. Lane: serial (the node's warnings). |
| `isTestNet` | property, bool | Lane: serial (the read at attach). |
| `scraperState` | property, enum `ScraperState` | `Waiting`, `Inactive`, `Downloading`, `Converged` or `NoConvergence`: `updateScraperIcon`'s arms. Lane: pooled (the scraper snapshot). |
| `scraperToolTip` | property, string | `updateScraperIcon`'s tooltip (rich text, names escaped). The read at attach starts it with the waiting tooltip when the node has had no scraper event, as `BitcoinGUI::setClientModel` does, or when its last event is an out-of-sync one. Empty until that read is delivered, and after it while the node's last event has no arm of `updateScraperIcon`, until an event that has one. Lane: pooled. |
| `blocksChanged`, `syncChanged`, `connectionsChanged`, `weightsChanged`, `stakingChanged`, `warningsChanged`, `networkChanged`, `scraperChanged` | signals | The matching group of properties changed. |

`WalletSummary` (singleton): the balances, the display unit, the mask state and the wallet's
lock state.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `balance`, `stake`, `unconfirmedBalance`, `immatureBalance`, `total` | properties, qint64 halfords | The four balances and their sum (the total includes the immature balance). Lane: none (`balanceChanged`), seeded by a serial read at attach. |
| `balanceText`, `stakeText`, `unconfirmedBalanceText`, `immatureBalanceText`, `totalText` | properties, string | Each amount in the display unit, masked while `maskValues` holds, as `OverviewPage::setBalance` formats it. |
| `balanceRoundedText` | property, string | The overview header's rounded balance. |
| `immatureVisible` | property, bool | The immature balance is not zero. |
| `displayUnit` | property, enum `Unit` | `GRC`, `MilliGRC` or `MicroGRC`, from the options model. |
| `displayUnitName` | property, string | The unit's name. |
| `maskValues` | property, bool | The options model's mask state. |
| `setMaskValues(masked)` | invokable | Sets the options model's mask state. |
| `encryptionStatus` | property, enum `EncryptionStatus` | `Unencrypted`, `Locked`, `Unlocked` or `UnlockedForStakingOnly`. Lane: none (`encryptionStatusChanged`), seeded by a serial read at attach. |
| `encryptionToolTip` | property, string | `BitcoinGUI::setEncryptionStatus`'s tooltip (rich text). |
| `encryptionStatusKnown` | property, bool | False until the lock state has been read or signalled. |
| `copyAmount(field)` | invokable, enum `AmountField` | Copies `Balance`, `Stake`, `Unconfirmed`, `Immature` or `Total` in the display unit through `Clipboard`; false while masked or unattached. |
| `balancesChanged`, `displayUnitChanged`, `maskValuesChanged`, `encryptionStatusChanged`, `encryptionStatusKnownChanged` | signals | The matching properties changed. |

`ResearcherSummary` (singleton): the researcher and beacon state. Lane: none for every name:
the values come from `ResearcherModel`'s cached snapshot, and the mask state and unit from
the options model.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `mode` | property, enum `Mode` | `StakingOnly`, `Pool` or `Solo`. |
| `modeText` | property, string | "CPID", "Pool" or "Staking Only", as `OverviewPage::updateResearcherStatus` labels the modes. |
| `cpid`, `magnitudeText` | properties, string | Masked with `ResearcherModel`'s mask strings; the magnitude reads "..." while out of sync. |
| `showMagnitude` | property, bool | Solo mode. |
| `statusText` | property, string | The researcher status. |
| `accrualText` | property, string | The pending accrual in the display unit, masked; "..." while out of sync. |
| `accrualNearLimit` | property, bool | The accrual is near its limit. |
| `beaconVisible`, `beaconActive`, `beaconToolTip` | properties | The beacon icon: hidden for a non-cruncher and in pool mode; its tooltip (rich text, values escaped) is refreshed every 60 s for the beacon age. |
| `actionNeeded` | property, bool | The overview's "Action Needed" label, as `OverviewPage::updateResearcherAlert` shows it. |
| `summaryChanged` | signal | Any property changed. |

`ResearcherSetup` (singleton): the researcher wizard's pages, choices and calls. Lane: serial for `next()` on the
email page, for staking only and on the project page, and for `refresh()`; pooled for the project rows those lead to;
none for the rest. The beacon, summary and pool pages do not exist yet: a wizard that would start on one starts on the
mode page, the pool cannot be chosen, and a solo setup ends after the project table.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `page` | property, enum `Page` | `ModePage`, `ModeDetailPage`, `EmailPage`, `ProjectsPage`, `BeaconPage`, `AuthPage`, `SummaryPage`, `NoncruncherPage`, `PoolPage`, `PoolSummaryPage` or `ProofPage`, the Widgets wizard's pages. |
| `boincMissing` | property, bool | On the project page: the read after the save or the last `refresh()` found no BOINC folder and no eligible project, and the core is not in staking-only mode. The window shows its "BOINC installation required" page then. |
| `saved` | property, bool | On the staking-only page: the core has the mode. |
| `chosenMode` | property, read and write, enum `Choice` | `NoChoice`, `SoloChoice`, `PoolChoice` or `NoncruncherChoice`. Refused while `busy`, and for a mode that is not available. |
| `modeAvailable(choice)` | method, returns bool | Whether the mode's pages exist: false for the pool for now. |
| `unavailableText` | property, constant, string | The sentence on the mode pages about the mode that cannot be chosen. |
| `email` | property, read and write, string | The email typed. |
| `canGoBack`, `canContinue`, `canStartOver` | properties, bool | Whether `back()`, `next()` and `startOver()` do anything; false while `busy`. |
| `busy` | property, bool | A save, a reload or a state read of the wizard runs. |
| `loadingProjects` | property, bool | The page waits for its project rows. |
| `errorText` | property, string | Why the last step failed, or empty. Plain text. |
| `eligible`, `cpid`, `boincPath` | properties | The researcher as last read or pushed; the CPID is masked as `ResearcherSummary.cpid` is. |
| `projects` | property, constant, list model | `ProjectTableModel`'s columns, with its `stateIcon` role ("check", "warning", "cross" or empty) and the magnitude cells, and the CPID cells that are not empty, masked with `cpid`. |
| `requestOpen()` | method | Opens the wizard from its start, or brings the open one to the front. Does nothing unattached or after a quit request. |
| `close()` | method | The user closed the window; only the root calls it. A mode being saved is still saved, also when the wallet quits before the call has started (section 5). |
| `back()`, `next()`, `startOver()`, `showModeDetail()` | methods | Move between the pages. |
| `refresh()` | method | On the project page: the core reads the BOINC folder again. |
| `sortProjects(column)` | method | Sorts the table, the other way round the second time. |
| `openRequested()` | signal | The root shows or raises the window. |
| `notInSync(title, text)` | signal | `requestOpen()` was refused because the wallet is out of sync; shown in the main window. |
| `finished()` | signal | The setup is complete: the window closes itself. |
| `resultAfterClose(title, text)` | signal | A save failed after its wizard was closed; shown in the main window, which the root brings up for it. |
| `viewChanged()`, `changed()` | signals | `page`, `boincMissing` or `saved` changed; any other property changed. |

`RecentTransactions` (singleton): the overview's recent transaction list, a list model over
the `VIEW_OVERVIEW` cursor.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `iconSource` | role, url string | The transaction type's icon. |
| `amount` | role, qint64 halfords | The net amount. |
| `amountText` | role, string | The net amount in the display unit with the unit's name. |
| `negative` | role, bool | The amount is below zero. |
| `address` | role, string | The record's address, not the address-book label. |
| `addressText` | role, string | The address column's text as the Widgets overview paints it, with the label taken from the record's snapshot (no wallet call). For a received-with-address, sent-to-address, generated, send-to-self or message record: the label followed by a space when there is one, then the address when there is no label or the display-addresses option is set. For a received-from-other or sent-to-other record: the address alone, whatever its label. For any other type (beacon, poll, vote, MRC, other): "(n/a)". A change of the display-addresses option re-reads it on every row. |
| `date` | role, date | The transaction time. |
| `confirmed` | role, bool | The record counts for the balance. |
| `masked` | property, bool | The options model masks values; the list is hidden. |
| `setVisibleRows(n)` | invokable | The list shows `n` rows: `OverviewPage::updateTransactions`' stairstep sets the served-row limit. Lane: serial (`setViewLimit`). |
| `txidAt(row)` | invokable, string | The row's transaction id in hex, "" for a row out of range or while unattached. No wallet call. |
| `maskedChanged` | signal | `masked` changed. |

These eight roles are the only ones: the model makes no address-book call; `addressText`
reads the label each record carries. Its other calls on the transaction source run on the GUI
thread (section 4).

`TransactionHistory` (singleton): the history page's transaction list, a list model over
`DetailedTxModel` (the `VIEW_DETAILED` cursor), with the page's filters, sort and current row.
They live here and not in the page, so they are the same after a visit to another tab; a new
attach starts from the defaults.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `loaded` | role, bool | The row is in the window the GUI holds. A row that is not gives an empty value of the role's own type for every other role. |
| `statusIcon` | role, url string | The status' icon: a level from 1 to 6, or the alert icon for a conflicted or not accepted transaction. It follows the chain's tip. |
| `statusText` | role, string | The status as the Widgets tooltip names it, without markup. |
| `date` | role, date | The transaction time. |
| `typeText`, `typeIcon` | roles, string and url string | The type as the Widgets page names it, and its icon. |
| `addressText` | role, string | As for `RecentTransactions`. |
| `amountText` | role, string | The net amount in the display unit, without the unit's name, in brackets while it does not count for the balance. |
| `negative` | role, bool | The amount is below zero. |
| `counted` | role, bool | The record counts for the balance. |
| `toolTipText` | role, string | The Widgets tooltip without markup. Show it as plain text: it holds the address label. |
| `accessibleText` | role, string | Date, type, address, amount and state in one sentence, for screen readers. |
| `dateChoices`, `typeChoices` | properties, constant string lists | The date presets and the types, in the Widgets page's order and words. |
| `dateIndex`, `typeIndex` | properties, int, writable | The choice in the list of the same name; 0 is all. An index out of range is ignored. |
| `searchText` | property, string, writable | Part of an address or a label. |
| `minAmountText` | property, string, writable | The smallest amount, read in the display unit when it is written, and rounded up when it has more decimals than the unit; a text that is no amount is 0. |
| `sortIndex`, `sortAscending` | properties | The sort column (0 status, 1 date, 2 type, 3 address, 4 amount) and its direction. |
| `currentRow` | property, int, writable | The selected row, -1 for none. It follows its transaction when other rows come and go; when its own row is removed or moved (a new status under the status sort, a new label under the address sort) it is -1. After a filter change it is -1, unless a loaded row was chosen or a transaction asked for meanwhile; after a sort it is the transaction that was selected, or else the first visible one, at its new row, or -1 when that is not found or was not loaded yet. |
| `setSort(index, ascending)` | invokable | Lane: serial (`setViewSort`, then `rowForKey`). |
| `focusTransaction(txid)` | invokable | Makes the first row of a transaction current. A text that is no transaction id is ignored, and an id the filter hides changes nothing. Lane: serial (`rowForKey`). |
| `reportVisibleRows(first, last)` | invokable | The rows on screen. The rows near them are read from the wallet when they are not loaded. |
| `showRow(row)` | signal | The transaction of a sort, of `focusTransaction` or of a row chosen during a view change is at this row: scroll to it. |
| `dateIndexChanged`, `typeIndexChanged`, `searchTextChanged`, `minAmountTextChanged`, `sortChanged`, `currentRowChanged` | signals | The matching property changed. |

Its roles are these twelve only, and none makes an address-book call.

`VotingSummary` (singleton): the overview's current poll title.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `currentPollTitle` | property, string | `VotingManager::currentPollTitle()` with `VotingModel::getCurrentPollTitle`'s rule (cut to 80 characters, '_' shown as ' '), read while polls are available (`VotingModel::available`, read on the GUI thread): at attach, when they become available, on each new poll and every 60 s. While they are unavailable no read is posted. When they stop being available the title is emptied without a read; if a read is in flight then, it is emptied when that read is delivered, if they are still unavailable. Shown as plain text. Lane: serial. |
| `currentPollTitleChanged` | signal | `currentPollTitle` changed. |

`Polls` (singleton): the voting page's polls, and what the page keeps while another view is
on show.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `available` | property, bool | `VotingModel::available`. While false nothing is read and both lists are empty. Lane: none. |
| `activePolls`, `completedPolls` | models | One row per poll, with `PollCard`'s texts and markers as roles (`PollListModel::roleNames`); `accessibleText` is the Widgets table's row summary. A read is merged by poll id, without a reset. The active polls are read at attach, when polls become available, on a new poll or vote and every 60 s; the completed ones only by `refresh()`. A read that fails is logged and keeps the rows. Lane: pooled (`VotingManager::buildPollTable`). |
| `activeCount`, `completedCount` | properties, int | The polls the last read found, whatever the search hides; -1 while the list has not been read. |
| `completedShown`, `searchText` | properties, bool and string | The tab on show, and the text looked for in the titles. |
| `busy`, `refresh()` | property, bool; invokable | The tab on show is being read; read it. |
| `columnNames`, `sortColumn`, `sortAscending`, `chooseSort(column)` | properties; invokable | The sort of both lists, at first by expiration, ascending. A column chosen again turns the order round. |
| `snapshot(id)` | invokable | The poll as plain values for a window, which later reads do not change; empty when no list holds it. `urlTarget` is the only address to open: it is empty unless the poll's own, with `http://` put before one without a web scheme, is a valid http or https address. `ballot` holds the answers in the poll's own order, by which `PollActions.vote` names them, and `multipleChoice` whether several can be picked; `choices` has the most weight first. |
| `notice(title, text)` | signal | A notice to show the user, with the Widgets texts: a new poll, and once per run the active polls about to end that the wallet has not voted on, the stored `Settings.pollExpireNotification` hours before. The held polls are judged every 60 s, and the ones that read finds when it is delivered. Nothing while poll notifications are disabled; no poll counts as named then. |

A property's change signal has its name, except `countsChanged` and `sortChanged`. Texts of a
poll come from anyone: show them with `Text.PlainText`.

`PollActions` (singleton): sends a vote for the vote window and a new poll for the create
window. One request at a time; the request lives here, not in the window, which the user can
close at any time.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `requestId`, `unlockId` | properties, quint64 | The open request, and its id at `WalletOps`; 0 when there is none. |
| `Outcome` | enum | `Sent`, `Aborted`, `Failed` or `Busy`. |
| `vote(pollId, title, choices)` | invokable | Starts a vote for the answers at `choices`, places in the snapshot's `ballot`, and returns its id; `finished` comes later, never from inside the call. 0 while unattached, when `choices` is empty, or when one of them is below 0 or above 255. Asks `WalletOps` for the wallet, which may ask for the passphrase, and then sends the vote once. While polls are not available, at the call or once the wallet is granted, nothing is sent. Lane: serial (`VotingManager::submitVote`). |
| `readPollForm()` | invokable | Reads what the create window offers and returns the read's id; `pollFormRead` comes later, but not after a lost connection. 0 while unattached. It is no request. One job. Lane: serial (`VotingManager::getPollTypes`, `pollV3Enabled`, `ResearcherContext::whitelistProjects` and its two project limits). Nothing is read while polls are not available. |
| `pollFormRead(id, form)` | signal | `form.types` has the core's poll types, without the unknown one, each with `type`, `name`, `description`, `minDays`, `isProject`, `weightLocked` and `responseLocked`; it is empty when polls are not available or the read failed, which is logged. `form.projects` has the listed projects, each with a `name` and a `url`; `form.extraFields` says whether a project poll carries both as fields. The limits are `maxDays`, `maxTitle`, `maxQuestion`, `maxUrl`, `maxChoice`, `maxChoices`, `maxProjectName` and `maxProjectUrl`. |
| `createPoll(poll)` | invokable | Starts a poll and returns its id; `finished` comes later, never from inside the call. 0 while unattached. `poll` has `type`, `title`, `days`, `question`, `url`, `weightType` (0 Balance, 1 Magnitude+Balance), `responseType` (0 Yes/No/Abstain, 1 Single Choice, 2 Multiple Choice), `choices`, and `fields` with a `name` and a `value` each. The core checks them all. The fee is read first; `WalletOps` is asked only after the user agreed to it, and the poll is then sent once. As for a vote, nothing is sent while polls are not available. Lane: serial (`VotingManager::estimatePollFee`, `submitPoll`). |
| `feeConfirmationRequested(id, title, text)` | signal | The fee question, with the Widgets texts. |
| `confirmFee(id, yes)` | invokable | Answers it. False when the request does not wait for that answer. `finished` may come from inside the call: `Aborted` for no, `Busy` when another wallet operation is open. |
| `windowClosed(id)` | invokable | The user closed the window of the request `id`. Nothing is sent unless the send was under way already; its result is then told through `resultAfterClose`. Not to be called for a window that is only hidden. |
| `finished(id, outcome, text, txid)` | signal | The request ended. `text` is the reason for `Failed` and `Busy`; `txid` is set for `Sent`. A connection lost during the send, or while a poll's fee is read, brings no signal, and the request stays open until the detach; the vote or the poll may have been sent. |
| `resultAfterClose(title, text)` | signal | The result of a send whose window was closed. Plain text. |
| `requestChanged` | signal | `requestId` or `unlockId` changed. |

`AboutInfo` (singleton): the About window's version, copyright and version-information
check.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `fullVersion` | property, string | The node's client version. Lane: serial (the read at attach). |
| `copyrightText` | property, constant | `AboutDialog`'s copyright line. |
| `updateCheckAvailable` | property, bool | Mainnet, and neither this process's `-disableupdatecheck` nor the node's `disableupdatecheck` setting is set. |
| `updateCheckDisabledReason` | property, string | Empty when available; else `AboutDialog`'s configuration or mainnet text. |
| `updateCheckRunning`, `pendingRequestId` | properties, bool and quint64 | A check is running, and its request id (0 when idle). |
| `checkForUpdate()` | invokable | Starts a check and returns its request id, or 0 when unattached, unavailable or already running. Lane: pooled. |
| `refreshUpdateCheck()` | invokable | Re-reads this process's flag at once and the node's setting. Lane: serial. |
| `updateCheckFinished(id, version, details, upgradeType)` | signal | A check finished; `upgradeType` is an `UpgradeType` value (`Unknown`, `Leisure`, `Mandatory`, `Unsupported`). An empty result reads as the configuration reason when the node's setting is set, else as no response. |
| `fullVersionChanged`, `updateCheckAvailableChanged`, `updateCheckRunningChanged` | signals | The matching properties changed. |

`Network` (singleton): the debug window's peers, bans and network traffic. The C++ class is
`NetworkAdapter`, because `Network` is an enum of the node.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `peers` | property, constant, list model | `PeerTableModel`'s rows, with the roles `nodeId`, `address`, `ping`, `sent`, `received` and `userAgent`. A refresh of the table changes the rows in place, so a view stays where it was scrolled to. Lane: none (section 4). |
| `bans`, `bansVisible` | properties, list model and bool | `BanTableModel`'s rows, with the roles `subnet` and `bannedUntil`, and whether there are any. Lane: none (section 4). |
| `selectedPeerId`, `peerDetail` | properties, qint64 and map | The selected peer, -1 for none, and the strings of the Widgets peer detail, each plain text. They follow each refresh, and are emptied when the peer has gone. |
| `selectPeer(id)`, `clearSelection()` | invokables | Lane: none. |
| `disconnectPeer(id)`, `banPeer(id, seconds)`, `unban(subnet)` | invokables | Each returns whether the call was posted. A disconnect that worked, or a ban, clears the selection if the peer is still the selected one; a ban, or an unban that worked, reads the bans again. Lane: serial. |
| `setWindowVisible(visible)` | invokable | A debug window was shown or hidden. The peer table is read every 4 s while at least one is visible. Neither this refresh nor the traffic sampler runs once the core has stopped. |
| `samplesIn`, `samplesOut`, `maxRate` | properties, lists and double | Up to 800 samples of the traffic received and sent, in kB/s, the newest first, and the largest of them. Unless `trafficSuppressed`, the sampler runs from the attach, whether or not a window is open. Lane: serial. |
| `rangeSteps`, `rangeText`, `setRangeSteps(steps)` | properties, int and string, and invokable | The time the 800 samples cover, in steps of 5 minutes from 1 to 288; 6 at first. A change empties the graph. |
| `clearTraffic()` | invokable | Empties the graph and starts it again. |
| `trafficSuppressed` | property, bool | `-suppressnetworkgraph` turned the sampler off. |
| `bytesInText`, `bytesOutText` | properties, string | The totals that `ClientModel`'s poll reads. |
| `bansVisibleChanged`, `selectedPeerIdChanged`, `peerDetailChanged`, `samplesChanged`, `rangeChanged`, `trafficSuppressedChanged`, `bytesChanged` | signals | The matching properties were set; `samplesChanged`, `trafficSuppressedChanged` and `bytesChanged` also come when the value is the same. |

`DebugInfo` (singleton): the facts of the debug window's Information tab, the scraper log and
the command-line options text.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `clientName`, `openSslVersion`, `qtVersion`, `boostVersion`, `startupTime` | properties, string | Of this process, as in `RPCConsole`; empty before the attach. Lane: none. |
| `clientVersion` | property, string | The node's client version, as `RPCConsole` shows it. Lane: serial (the read at attach). |
| `lastBlockTimeText` | property, string | The last block's time, from the pushed state; the genesis block's before the first push. Lane: none. |
| `scraperLog` | property, constant, list model | The scraper's log since the attach, one role `line`, the last 10000 messages. |
| `commandLineHelpHeader`, `commandLineHelpOptions` | properties, constant | The two texts of `GUIUtil::HelpMessageBox`. |
| `openDebugLog()` | invokable | Opens the core's debug log in the system's handler, as `GUIUtil::openDebugLogfile` does, at the path the core reports. False when it was not opened, which is told as for `Settings.openConfigFile()`; false with no message while the path is not known. Lane: none; without a connection to the core the path is from the serial read at attach. |
| `factsChanged`, `lastBlockTimeTextChanged` | signals | `factsChanged`: the first six texts were set, whether or not they differ. |

`Diagnostics` (singleton): the node's diagnostic tests.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `rows` | property, constant, list model | Twelve rows in the order of `interfaces::DiagnosticTest`, with the roles `testId`, `status`, `resultText` and `tipText`. |
| `run()` | invokable | Starts the tests and returns the run's id, or 0 when unattached, already running or refused by a closed runner. Lane: pooled. |
| `running` | property, bool | A run was started and its results have not been delivered. |
| `overallStatus`, `overallText`, `overallTip` | properties | A `Status` value (`Unknown`, `Testing`, `NA`, `Passed`, `Warning`, `Failed`) and its texts: `Unknown` before the first run and after an attach that cleared a cut-off run, `Testing` until every test has a result, then the highest of the rows'. |
| `runningChanged`, `overallChanged` | signals | The matching properties changed. |

`Clipboard` (singleton): the system clipboard for QML. Lane: none; it has no attach.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `setText(text)` | invokable | Writes `text` without its thin spaces (U+2009), the digit-group separators of a formatted amount. |
| `text()` | invokable | The clipboard's text. |

`WalletOps` (singleton): the wallet-operation gate. One operation of the gate at a time across the module, through the
prompt latch the gate takes; its `Security` owner is `Security`'s, for the encrypt, change-passphrase and
unlock-for-staking prompts. Lane: the modal `GuiIpcWorker` for the passphrase check and the lock-state read after a
refusal; serial for the other wallet calls, except some ends of a capability (section 6).

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `busy` | property, bool | A request of the gate holds the shared prompt latch. |
| `Failure` | enum | `WrongPassphrase`, `WrongPassphraseNul` (the passphrase holds a zero byte) or `ExpiredDuringPrompt` (a wrong passphrase, and a wallet that was unlocked for staking when the prompt opened has locked itself since). |
| `Result` | enum | `Completed` or `Cancelled`. |
| `unlockRequested(id, title, text)` | signal | The request `id` needs the passphrase. It can come more than once for an id: an operation asks again when the wallet no longer authorises it, with a text that says so. |
| `answerUnlock(id, passphrase)` | invokable | Answers the request with a passphrase. Returns false, and makes no call, unless `id` is waiting for that answer. The passphrase becomes a `SecureString` at once and is kept nowhere else. A wrong one is held back for up to thirty seconds. |
| `cancelUnlock(id)` | invokable | Cancels the request, whether it is waiting or its answer is running; the latter ends with `finished` once the check has returned. Returns false in any other state, and for any other id. |
| `unlockFailed(id, reason, text)` | signal | The answer failed; the request waits for another answer. |
| `unlockAccepted(id)` | signal | The passphrase authorised the request's operation, and nothing else. A wallet that was locked is unlocked for staking only until that authorisation ends. |
| `finished(id, result)` | signal | The request ended. |

`SendCoins` (singleton): the send page. An amount is halfords plus a text in the display unit; the confirmation, the
fee question and the text of a failure are those of the Widgets send dialog, and the text of `Busy` is the module's own.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `recipients` | property, list model | The rows, always at least one. Roles: `recipient`, `label`, `amount` (halfords), `amountText`, `message`, `subtractFee`, `addressValid`, `amountValid`. |
| `busy` | property, bool | True from a non-zero `send()` until its `finished` (or, when a disconnect ended the send, until detach). Meanwhile `send()` returns 0, every row edit is refused, and a URI waits in the core bridge. |
| `messageAllowed` | property, bool | Whether a transaction message can be sent at the next block (`-messagecontractdisableheight`); evaluated at attach and at each new block. Only the first row's message is sent. Lane: none (the state the core pushes). |
| `unitName` | property, string | The display unit's name. |
| `Outcome` | enum | `Sent`, `Aborted`, `Failed`, or `Busy` (the gate refused to begin: the prompt latch is held, or the runner, closed at quit, refused the read). |
| `addRecipient()`, `removeRecipient(row)`, `clearRecipients()` | invokables | Row edits; false when refused (a send in progress, unattached, an invalid row, or the last row). |
| `updateRecipient(row, map)` | invokable | Sets any of `recipient`, `label`, `amount` (text in the display unit), `message` and `subtractFee`; false when refused. When `recipient` changes to another address, the new address's saved label replaces the row's, as in Widgets, unless the same map brings a typed one: not empty, and not the label the row has. For an address without a saved label, a typed label (or a URI's own) stays and one filled in from the address book is emptied; Widgets keeps that one too. A label cleared for the same address stays empty and is sent so. The saved label is read from the model's address table in memory, not from the wallet. |
| `send()` | invokable | Validates every row and marks the invalid ones; returns 0 if any is invalid, a send is in progress, the adapter is unattached or the runner, closed at quit, refuses the read, else copies the rows, posts the read of the wallet's fee rate and returns the request id. |
| `sendConfirmationRequested(id, title, text)` | signal | The send confirmation, once the fee rate it shows has been read; the text is `SendCoinsDialog::FormatSendConfirmation`'s, rich text with each label and address escaped. |
| `confirmSend(id, yes)` | invokable | Answers the confirmation. Yes asks `WalletOps` for the wallet, which may ask for the passphrase. |
| `feeConfirmationRequested(id, fee, title, text)` | signal | The wallet needs a fee (halfords) above the one accepted so far. The authorisation is held while the question is open. |
| `confirmFee(id, yes)` | invokable | Answers the fee question; yes sends again with that fee accepted. At most ten fees are asked per send. |
| `finished(id, outcome, title, message, txid)` | signal | The request ended. The message is empty for `Sent` and `Aborted`; `txid` is set for `Sent`. |
| `acceptUri(url)` | invokable | Hands a dropped URL to the core bridge, the path a received URI takes. |
| `claimPendingUri()` | invokable | Takes the bridge's pending URI unless a send is in progress: a valid one fills the page, with the address's saved label if the URI has none, and emits `uriAccepted()`, an invalid one emits `uriRejected(title, text)`. A finished send claims a URI that waited for it. |
| `outOfSyncTitle()`, `outOfSyncText()` | invokables | The Widgets warning shown before the send page while the wallet is out of sync. |

`Security` (singleton): the wallet's passphrase prompts (encrypt, change the passphrase, unlock for staking) and the
lock. Lane: the modal `GuiIpcWorker` for the change and the unlock, with the autounlock status read that follows a
change; serial for every other wallet call below except the encryption itself, which `confirmEncrypt` runs on the GUI
thread (section 6). The three prompts take the shared prompt latch as its `Security` owner, so one passphrase prompt or
wallet operation runs at a time across the module; the lock takes no latch. The prompts' titles, texts, labels and
captions are QML's; one with a Widgets twin is in its twin's context.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `busy` | property, bool | A prompt of `Security` is open: from a request that took the latch until its `finished`. After an unlock's error, or a connection lost during the lock-state read, no `finished` comes and it stays true. It reads `Security`'s own request, not the latch, which `WalletOps` may hold. |
| `inFlight` | property, bool | The open prompt's change or unlock is running; after an unlock's error it stays true until detach. Every further answer is refused meanwhile. |
| `cancelling` | property, bool | That call was cancelled by `cancel`; true until the request finishes, or, after an unlock's error, until detach. |
| `quitHeld` | property, bool | The user asked to quit while the passphrase change runs; the quit waits for its result (section 6). |
| `encrypting` | property, bool | The wallet was encrypted, and the request has not finished yet: the list of old backups is being read. |
| `oldBackups` | property, list of strings | The paths of the automatic backups made before the encryption, which still hold unencrypted keys. Set before `finished(id, Encrypted, ...)`; empty when the list could not be read. Show them as plain text. |
| `capsLockOn` | property, bool | Inferred, as `AskPassphraseDialog` infers it, from the key presses a window receives while a prompt is open; false at each prompt's start. |
| `Op` | enum | `Encrypt`, `ChangePassphrase` or `UnlockStaking`. |
| `Result` | enum | `NotReady` (unattached, or the runner, closed at quit, refused the call), `Busy` (the prompt latch is held), `NotApplicable` (the wallet's state does not allow it, or an encryption succeeded or threw and the application must quit first), `Cancelled`, `Encrypted`, `Changed`, `NotChanged` (the change was refused, and a quit waits for its result), `Unknown` (the encryption or the change threw: it may have happened), `Unlocked`, `Locked` or `Failed`. |
| `Failure` | enum | `Empty`, `Mismatch`, `WrongPassphrase` or `WrongPassphraseNul` (the passphrase holds a zero byte). |
| `requestEncrypt()`, `requestChangePassphrase()`, `requestStakingUnlock()` | invokables | Start a prompt and return its id at once. A request that cannot take the latch finishes `Busy`. One lock-state read then decides whether it applies (an encryption while unencrypted, a change once encrypted, an unlock while locked); one that does not finishes `NotApplicable`, and a read that threw finishes `Failed`. After a lost connection the request finishes nothing: the front end's `on_disconnect` has it. |
| `passphraseRequested(id, op)` | signal | The request `id` needs its passphrase. An answer sent before this signal arrived is refused. |
| `answerEncrypt(id, passphrase, repeat)` | invokable | An empty field or a mismatch emits `passphraseFailed`; a match holds the passphrase in a `SecureString` and emits `encryptConfirmationRequested(id)`. Returns false, and changes nothing, unless `id` waits for that answer. |
| `encryptConfirmationRequested(id)` | signal | Widgets' warning before an encryption is to be asked. |
| `confirmEncrypt(id, yes)` | invokable | No finishes `Cancelled`. Yes runs the encryption, and returns only after that call has returned (section 6). When it succeeded the request finishes `Encrypted` later, once the list of old backups was read, or before this returns, with no list, when the runner was closed during the call; when it was refused or threw, the request has finished `Failed` or `Unknown` before this returns. |
| `answerChangePassphrase(id, oldPassphrase, newPassphrase, repeat)` | invokable | An empty old or new passphrase fails as `Empty`, and a repeat that differs, an empty one too, as `Mismatch`; otherwise the change runs. A wrong old passphrase emits `passphraseFailed`, and the request waits for another answer; a right one finishes `Changed`, and an error `Unknown`. |
| `answerUnlock(id, passphrase, stakingOnly)` | invokable | An empty field fails as above; otherwise the unlock runs, for staking only when `stakingOnly`. A wrong passphrase emits `passphraseFailed`; a right one finishes `Unlocked`; an error finishes nothing and goes to the front end's `on_failure` or `on_disconnect`. The unlock stands until the user locks the wallet: it is no capability. |
| `passphraseFailed(id, reason)` | signal | The answer failed; the request waits for another answer. |
| `cancel(id)` | invokable | Finishes the open request `Cancelled`. While its change or unlock runs, it asks the call to stop and returns true, and the request finishes when the call has returned: `Cancelled`; `Changed` or `Unlocked` when the cancel came too late; for a change also `NotChanged`, in place of `Cancelled`, when a quit waits for its result, and `Unknown` when it threw. An unlock that threw finishes nothing. Under `-multiprocess` the core does not see the cancel, so the wait can last as long as the call. Returns false, and changes nothing, when `id` is not open, once the encryption was confirmed, or once an unlock's call has failed with an error. |
| `finished(id, result, message)` | signal | The request ended; a prompt has released the latch. The message is empty except for `Encrypted`, `Changed`, `NotChanged`, `Unknown` and an encryption's `Failed`. `Changed`'s can name a file and is plain text; the others are fixed texts for styled display. |
| `acknowledge(id)` | invokable | The user closed the notice of `finished(id, ...)`, or it could not be shown. QML calls it for every notice; an id that owes nothing is ignored. After `Encrypted` the application quits, once; without it, in the single-process build, 120 seconds after the encryption. After an encryption's `Unknown` the error goes to the front end's `on_failure` or `on_disconnect`. After the change's three endings a quit that waited is made; a change that ended with a lost connection quits in any case. |
| `quitNow()` | invokable | Quits at once, whatever holds a quit: "Close now" in the passphrase window. |
| `lock()` | invokable | Locks the wallet on the serial lane and returns an id: `finished(id, Locked)`, or `Failed` when the call returned false or threw. A lost connection finishes nothing: the front end's `on_disconnect` has it. |
| `busyChanged`, `inFlightChanged`, `cancellingChanged`, `quitHeldChanged`, `encryptingChanged`, `oldBackupsChanged`, `capsLockOnChanged` | signals | The matching property changed. |

`PsgtWorkbench` (singleton): the Multisign page, which works on one partially signed transaction (PSGT) as base64 text.
It has the actions, the texts and the report of the Widgets dialog `MultisignPSGTDialog`; only the text that
another wallet operation is open is `SendCoinsDialog`'s. It holds the page's
texts, so they outlive the page, and an action goes on when its page is left. Lane: serial for every
call of its own to the node; the gate checks the passphrase on the modal worker.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `input`, `cosigners` | properties, string, writable | The PSGT being worked on, and the co-signers' PSGTs to combine, one per line. A write while `busy` is ignored. |
| `report` | property, string | The report on the PSGT in `input`, amounts in the display unit of the moment it was made. Empty until an action has described that PSGT; an edit of `input` empties it, and a PSGT the node cannot read has none. It holds strings from the PSGT: show it as plain text. |
| `result` | property, string | The PSGT the last `sign()` or `combine()` made, or the raw transaction hex of `finalize()`. |
| `statusText`, `statusIsError` | properties, string, bool | How the last action or `load()` ended, or why an action could not start; empty while one runs. It can hold the node's words: show it as plain text. |
| `busy` | property, bool | An action runs, from its start to its end; for `sign()` that includes the passphrase prompt. Meanwhile every action and `clear()` return false. |
| `inspect()` | invokable | Reports on the input, and leaves it as it was typed. |
| `sign()` | invokable | Decodes the input, asks `WalletOps` for the wallet, which may ask for the passphrase, and signs. The new PSGT replaces the input and the result; if the node cannot read it back, as one above its size limit, the texts stay and the status line says so. |
| `combine()` | invokable | Combines the input with the co-signers' PSGTs; blank lines are skipped. The new PSGT replaces the input and the result, or nothing changes, as for `sign()`. |
| `submitToPool()` | invokable | Submits the input to the network's PSGT pool, if the pool is active and this wallet has signed the PSGT. |
| `finalize()` | invokable | Puts a complete PSGT's raw transaction, as hex, in the result. Nothing is broadcast. |
| `copyResult()`, `clear()` | invokables | Copies the result through `Clipboard` (false when it is empty); empties every text. Both work unattached. |
| `actionFinished(title, text)` | signal | An action that returned true has ended; `text` is the status line, plain text. An action the detach or the runner's close at quit cut off emits none. |

The five actions return true when they have started. They return false, with the reason in the status line, when the
adapter is unattached or the input is empty or not base64. The C++-only `load(psgt)` takes a serialized PSGT as input
and result, with its report if the node can read it; it returns false and changes nothing while `busy`.

`AddressBook` (singleton): the receiving and the sending addresses, and the changes to them. Lane: none for the lists,
which read the wallet model's address table, held in memory; pooled for `requestUnbooked`; serial for the wallet calls of
every other request, but for the passphrase check, which is `WalletOps`', and a change made at detach (section 5).

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `busy` | property, bool | A change runs. A request for another one returns 0 meanwhile. |
| `receiving`, `sending` | properties, constant, address lists | The receiving and the sending entries. |
| `picker` | property, constant, address list | The sending entries again, with a search and an order of its own, for `AddressPicker.qml`. |
| `pickerReceiving` | property, constant, address list | The receiving entries again, in the same way, for a picker whose `list` is set to it. |
| `Outcome` | enum | `Done` (the wallet was called: it does not say whether its database took the change), `Unchanged` (nothing differed), `Invalid`, `Duplicate`, `NotMine`, `Cancelled` (the passphrase prompt, or an abandoned new address that needed one), `Busy` (another wallet operation or passphrase prompt is open) or `Failed`. |
| `requestNewReceiving(label)` | invokable | Draws a new receiving address and books it with the label, also an empty one. It asks for the passphrase, through `WalletOps`, only when the key pool is empty and the wallet needs one to fill it. `Busy` while `WalletOps` is busy. |
| `requestAddExisting(label, address)` | invokable | Books an address of this wallet that is not in the book. |
| `requestNewSending(label, address)` | invokable | Books an address that is not in the book yet, meant for somebody else's: it does not check whose it is. |
| `requestEdit(address, newLabel, newAddress)` | invokable | Changes the entry `address`: its label, and for a sending entry also its address. The new entry is written before the old one is deleted. |
| `requestDelete(address)` | invokable | Deletes a sending entry. It is unattended from its start. |
| `requestUnbooked()` | invokable | Reads the wallet's own addresses that hold a balance and are not in the book; answered by `unbookedReady`. It neither takes nor looks at `busy`. |
| `abandon(id)` | invokable | Nobody waits for the change `id` any more. A new address whose first draw has not ended yet then asks for no passphrase, and a failure is told through `failedUnattended`. A change already sent goes on. |
| `finished(id, outcome, message, address)` | signal | The change `id` ended. The message is plain text, empty for `Done`, `Unchanged` and `Cancelled`; the address is the entry's when the outcome is `Done`. |
| `unbookedReady(id, addresses)` | signal | The answer to `requestUnbooked`, sorted. |
| `failedUnattended(title, message)` | signal | A change nobody waited for ended in a failure. `WalletPrompts.qml` shows it. |
| `busyChanged` | signal | The matching property changed. |

Each request returns an id from 1, or 0 when unattached, when the runner, closed at quit, refuses it, or, but for
`requestUnbooked`, while a change runs. An address list has the roles `label` (as saved, empty for an entry without one),
`address` and `accessibleText`; the properties `filterText` (a search in the label as the table shows it and in the
address, without regard to case) and `count` (the entries listed); and the invokables `sortBy(column, ascending)`, with
column 0 the label and 1 the address, and `rowOf(address)`, -1 when it is not listed. The lists outlive a page, so a page
resets the search and the order when it is made, and `AddressPicker.qml` resets its list's each time it opens.

`WalletBackup` (singleton): saves the wallet file and the configuration file, or the settings file when the core runs as
another account, as `BitcoinGUI::backupWallet` does. An existing file is never replaced. Lane: serial for the core's
paths, the modal `GuiIpcWorker` for the copy, and none for the checks of a path, which look at the disk on the GUI
thread. It asks for the passphrase through `WalletOps`, and only when the wallet needs one. A backup never holds a quit.
From an accepted `submit` until `finished`, or until detach when an error keeps `finished` away, the backup holds the
prompt latch: sends, settings changes that ask the wallet, and `Security`'s encryption, passphrase change and unlock are
refused as busy; the lock is not. While only the form is open, just a second backup is refused.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `walletPath`, `secondPath` | properties, string | The form's two paths: suggested at `formRequested`, then as the last `setFolder` or `submit` left them. |
| `settingsInstead` | property, bool | The second file is the settings file: the configuration file is then the administrator's, and the core does not send it. |
| `folderOnly` | property, bool | The application runs in a Flatpak, where a typed path can lead into the sandbox. The paths start empty, and the form only offers the folder dialog. |
| `problem` | property, string | Why the last `setFolder` or `submit` was refused. Plain text. |
| `cancelling` | property, bool | The copy was asked to stop and has not returned yet. |
| `statusText`, `progress` | properties | What the copy is doing, as plain text, and how much of the current file has arrived: 0 to 1, or -1 when that is not known. |
| `Result` | enum | `NotReady` (unattached, or the runner, closed at quit, refused the call), `Busy` (a backup is open, the prompt latch is held, or the runner, closed at quit, refused the read before the passphrase), `Cancelled`, `Failed` or `Done`. |
| `start()` | invokable | Starts a backup and returns its id at once. |
| `formRequested(id)` | signal | The form is to be shown. |
| `startFolder(path)`, `localFolder(url)` | invokables | Where a folder dialog starts for a field that holds `path`, and the local folder a dialog's URL names, or an empty string. |
| `setFolder(id, folder, wallet, second)` | invokable | Moves both paths, given as they are in the fields, to a folder. Each keeps the name the user typed; a path without a name gets the core's, and a suggestion is made again. A name that is taken is numbered. False, with `problem` set, when `folder` is no local folder. |
| `submit(id, wallet, second)` | invokable | Checks both paths. False, with `problem` set and nothing written, when one is refused; otherwise the form is to be closed, because the passphrase is asked in the main window. |
| `copyStarted(id)` | signal | The copy runs. |
| `cancel(id)` | invokable | Finishes the backup while it waits at its form. While the paths are read or the passphrase is asked it returns false; `WalletOps` cancels the latter. During the copy it asks the copy to stop and returns true, and the backup finishes when the copy has returned: `Cancelled`, or as the copy ended when the cancel came too late; after a lost connection it does not finish. The core first makes a copy of the wallet for itself, and that does not see the cancel. At any other time, and for an id that is not open, it returns false and changes nothing; so do `setFolder` and `submit` unless the backup waits at its form. |
| `finished(id, result, title, text)` | signal | The backup ended. The text is plain: what became of each file that was tried, or why the copy did not begin; it is empty when there is nothing to tell. After a failure or a cancel the files that follow are neither tried nor named. After a lost connection a backup finishes nothing: the front end's `on_disconnect` has it, and the log names the files that were saved. Any other exception from reading the core's paths, or while `WalletOps` asks for the passphrase, goes to `on_failure` in the same way. In both cases the backup stays open until detach. |
| `formChanged`, `progressChanged` | signals | A matching property changed. |

`PsgtPool` (singleton): the network's pool of PSGTs, as a list model, and the notice that one of them wants this wallet's
signature. The pooled entries come first, then up to 20 of this wallet's that have left the pool, newest first. It has the
rules and texts of the Widgets table `PSGTPoolTableModel`, and follows the pool for the whole session, whether anything
shows it or not. It also has the pool page's selected row and actions, which go on when the page is left. Lane: serial.

| Name | Kind | Meaning |
|---|---|---|
| `active` | property, bool | Block v15 has activated and the node is in sync, as the core last pushed it. |
| `bannerText` | property, string | Why the pool is not active; empty while it is. |
| `statusText` | role, string | Who has yet to sign or, for an entry that has left, how it ended. |
| `destination`, `amountText`, `address` | roles, string | Where the largest payment goes, how much in the display unit, and the multisig address. The destination comes from the network: show it as plain text. |
| `signaturesText`, `ageText` | roles, string | The signatures present, needed and possible; the time since the entry arrived, as of when the text was last asked for: at a read of the pool, or when the row comes into view. |
| `pooled` | role, bool | False for an entry that has left the pool. |
| `accessibleText` | role, string | The six texts of the row in one, for a screen reader. |
| `selectedRow` | property, int | The selected row, or -1. After a read it is the row of the same multisig address. |
| `select(row)` | invokable | Selects a row; a row that is not there selects none. |
| `canSign`, `canRemove`, `canShowDetails` | properties, bool | Whether the action can start: the pool is active, the selected entry is still pooled and no signing runs. Signing also needs an entry that waits for this wallet, the details a `PsgtWorkbench` that is not busy. |
| `refresh()` | invokable | Reads the pool again. |
| `sign()` | invokable | Signs the selected entry through the gate, and sends it on or broadcasts it. Ends with `actionFinished`, but silently when the passphrase prompt is cancelled. False when it cannot start. |
| `remove()` | invokable | Asks whether to remove the selected entry from this node's pool. False when it cannot start. |
| `confirmRemove(id, yes)` | invokable | Answers that question; an id that is not the latest one's does nothing. |
| `details()` | invokable | Loads the selected entry's PSGT in `PsgtWorkbench`. Ends with `detailsReady` or, when the entry is gone or the workbench has become busy, with `actionFinished`. False when it cannot start. |
| `dropDetails()` | invokable | Forgets a `details()` that has not been answered. `MainWindow.qml` calls it when the pool page is left. |
| `removeConfirmationRequested(id, title, text)` | signal | The question of `remove()`. `WalletPrompts.qml` asks it, with No as the answer Return gives. |
| `actionFinished(title, text)` | signal | An action has something to tell. The text is plain and can hold the node's words. `WalletPrompts.qml` shows it. |
| `detailsReady()` | signal | The workbench has taken the PSGT. `MainWindow.qml` opens the Multisign page over the pool page. |
| `signatureRequested(title, text)` | signal | An entry waits for this wallet's signature. Emitted once per spend, not for each co-signer's signature on it. The root shows it through `showNotice` (section 7). |

One read of the pool runs at a time. It takes every change reported since the one before, asks for each new revision whether
this wallet has to sign it, and then reads the entries once. A removal names only a revision, so an entry that was added and
removed between two reads usually does not reach the list of finished ones. In rare cases the notice comes twice for one spend.

### `Shell` (singleton)

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | Identifies the provider that owns the instance; used by the identity tests. |
| `shown` | property | True once the composition root asked the root to show its main window (`showMain`). |
| `startMinimized` | property | True when the main window was asked to show minimized (`-min`). |
| `quitRequested` | property | True once a quit was made (one that waits, section 6, is made later); from then on `requestClose()` returns true, so the main window's close handler accepts every close. |
| `ipcActive` | property | True in a split (`-multiprocess`) build, where the IPC facts below are set. |
| `ipcGitCommitMismatch` | property | True when the GUI and the node were built from different commits. |
| `ipcGuiVersion` | property | The GUI process's own version. |
| `ipcNodeVersion` | property | The connected daemon's version. |
| `ipcNodeBuiltAt` | property | The daemon's build timestamp. |
| `ipcSchema` | property | The negotiated IPC schema, "major.minor". |
| `ipcProtocol` | property | The negotiated IPC protocol version. |
| `ipcSocketPath` | property | The socket the GUI connected on. |
| `ipcNodeIdentity` | property | The node's raw identity token; empty means unavailable. |
| `ipcNetwork` | property | The node's chain network ("main", "test", ...). |
| `requestQuit()` | invokable | The user asks to quit. The front end quits at once, unless a passphrase change is running or an encryption's message has not opened yet: then it quits once the message about how that ended is closed (section 6). `Qt.quit()` and `Qt.exit()` do the same. |
| `requestClose()` | invokable | For the main window's close handler. Returns true when the window may close and the application quits; false when it was hidden to the tray instead, or when a passphrase change is still running, or an encryption's message has not opened yet, in which case the quit is made once the message about how that ended is closed, or, while a change runs, when the user chooses "Close now". It hides through `hideToTrayRequested`; a hidden window with no tray could not be restored, so there is no hide without a tray. |
| `raiseModalWindow()` | invokable | Raises and activates the application's modal window, if one is open, and restores it first when it is minimized; of several, the one opened last, which blocks the others. A dialog open on top of that window, as Qt's own folder dialog, is raised after it and activated in its place. False when none is open, and the caller then activates its own window. The root calls it after raising the main window, after opening a core message or the About window, and when the last core message is closed; the security host, the backup host and the main window's `openWindow()` after showing one of their windows; and the About window after opening its version window. |
| `shownChanged`, `startMinimizedChanged`, `quitRequestedChanged`, `ipcInfoChanged` | signals | The matching property changed; `ipcInfoChanged` is emitted each time the IPC details are set, whether or not they differ. |
| `coreMessage(caption, message, modal)` | signal | A core message, delivered queued: the thread that raised it never waits for QML. `Settings.openConfigFile()` and `DebugInfo.openDebugLog()` also emit it, non-modal, on the GUI thread, for a file they cannot open. |
| `updateAvailable(caption, version, updateVersion, message)` | signal | The core found a newer version. |
| `buildMismatchWarning(guiCommit, nodeCommit)` | signal | The mixed-build banner. |
| `showMainRequested(minimized)` | signal | The root should show its main window. |
| `hideMainRequested()` | signal | The first step of the detach: the root hides every window it shows, not only the main window. Qt's quit closes none of them, and the GUI thread pumps no events for the rest of the teardown. `QmlFrontEnd::hideMain()` then hides any top-level window still visible. |
| `hideToTrayRequested()` | signal | Emitted by `requestClose()` when it hides to the tray. |

On the C++ side, `ShellAdapter::setWindowOptions(minimizeToTray, minimizeOnClose,
confirmOnClose)` stores the three window options; `Settings` calls it at attach and after
each Apply. Only minimise-on-close is read today, by `requestClose()`.

### `Settings` (singleton)

The settings screen's options. Each staged property shows a value the user may still
change: a write stages it (a write of the value already staged does nothing), `apply()`
submits the staged values, and `discard()` drops them. A seed (the stored values, read
again) is copied into every property that is not staged, or whose staged value equals the
previous seed. A value that `apply()` stored is its property's seed at once.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `startAtStartup`, `startAtStartupMinimized` | properties, bool | The login item and its minimised start. Never submitted while `startupOptionsAvailable` is false. Lane: none (the options model's getters). |
| `disableUpdateCheck`, `enableStaking`, `enableStakeSplit`, `enableSideStaking`, `contractChangeToInput` | properties, bool | The node's settings of those names. Lane: serial (the seed). |
| `sideStakingStored` | property, bool, read-only | The stored `enablesidestaking`, from the last seed or a later Save, whatever `enableSideStaking` stages: the node lists local sidestakes only while it is set. Lane: serial (the seed). |
| `stakingEfficiency`, `minStakeSplitValue` | properties, string | Whole numbers as text; checked on Apply only while `enableStakeSplit` is staged true (75 to 98, and 800 GRC up to the money supply), and otherwise put back to the seed. Lane: serial. |
| `reserveBalance` | property, string | The reserve in the staged display unit. Staged as halfords; a text that does not parse, or a negative amount, is refused on Apply. Lane: serial. |
| `mapPortUpnp` | property, bool | Lane: none (`OptionsModel::data`, a node read). |
| `proxyUse`, `proxyIp`, `proxyPort` | properties, bool, string, int | The proxy; the address and the port (1 to 65535) are checked on Apply only while `proxyUse` is staged true, and otherwise put back to the seed and not submitted. `proxyUse` reads as on only when the options model has it on and the core has a proxy, so a proxy an earlier version kept and the core was never given reads as off, with its address. Staging it on sends that address to the core on Apply; staging it on and off again drops the kept setting on Apply. Lane: none, but for the core's proxy, read with the seed (serial). |
| `minimizeToTray`, `minimizeOnClose`, `confirmOnClose` | properties, bool | The window options pushed to `Shell`. Lane: none. |
| `disableTrxNotifications`, `disablePollNotifications`, `displayAddresses`, `coinControlFeatures` | properties, bool | Lane: none. |
| `pollExpireNotification` | property, string | How many hours before its end a poll is named in a notice, 0.25 to 168. Checked on Apply only while `disablePollNotifications` is staged false, and otherwise put back to the seed. Lane: none. |
| `displayUnit` | property, int | A `displayUnits` value. Staging it formats `reserveBalance` again. Lane: none. |
| `language` | property, string | A `languages` value; "" is the system default. Lane: none. |
| `theme` | property, string | "dark" or "light", the stored stylesheet. Lane: none. |
| `loaded` | property, bool | A seed has been delivered since the last attach. |
| `seedGeneration` | property, int | Counts the delivered seeds. |
| `dirty` | property, bool | A staged value differs from its seed. |
| `saving` | property, bool | A Save or a sidestake edit waits for the wallet-operation gate. Also true after a write, or a read on the GUI thread, threw (section 5), until `discard()`, a `leave()` with no request open, or the detach. |
| `restartRequired` | property, bool | A proxy or language change was saved; it takes effect after a restart. |
| `lastError` | property, string | The first refusal of the last Apply, or why it submitted nothing: a value that fails its check, a cancelled passphrase prompt, or another wallet operation under way. |
| `appliedTheme` | property, string | The stored theme, set at attach and when the stored theme changes; the root's `MMPTheme` follows it. Empty before the first attach. |
| `trayAvailable`, `startupOptionsAvailable`, `updateCheckOptionAvailable`, `upnpAvailable`, `confirmOnCloseAvailable`, `configFileAvailable` | properties, bool | Whether each control applies here: a system tray; the login item (always false in this front end); mainnet, read with the seed and false before it; UPnP compiled in; not macOS; the core has told its config file path. |
| `languages`, `displayUnits` | properties, constant | Lists of `{value, text}`: the default and each translation the resources hold, as `OptionsDialog` lists them; the display units. |
| `sideStakes` | property, constant | The sidestake list model, below. |
| `apply()` | invokable | Checks every staged value; when a check fails it submits nothing, sets `lastError` and returns false. Otherwise it submits each staged value that differs from its seed through `OptionsModel::setData`, in the options model's order: a row the model refuses keeps its text in `lastError`, the rest are still submitted, and the call returns false. Then it drops the staged values and reads the seed again. A Save that changes UPnP, the proxy or side staking first asks `WalletOps`, which asks for the passphrase if the wallet needs one; a cancel submits nothing and keeps the staged values. It returns true: saved, or started; `saving` tells when it has ended, `lastError` how. While another wallet operation runs, such a Save submits nothing and returns false with a text; while `saving`, every call returns false. Lane: none (the GUI thread), but for the gate's own wallet calls (section 6). |
| `discard()` | invokable | Puts every property back to its seed, and gives up a save or sidestake edit that waits for the wallet-operation gate. Lane: none. |
| `leave()` | invokable | The settings screen has closed. A save or sidestake edit that waits for the gate goes on: its passphrase prompt stays open and can be answered or cancelled over the next screen, and what is still staged when it ends is dropped. A refusal that comes when the screen is gone is kept in `lastError` (the list's own for a sidestake) and shows when the screen next opens; it is not logged. With nothing waiting, the same as `discard()`. Lane: none. |
| `reload()` | invokable | Reads the seed again. The settings screen calls it when it opens, so it also cancels a `leave()` that has not taken effect: the staged values stay. Lane: serial. |
| `openConfigFile()` | invokable | Opens the core's config file in the system's handler, as `GUIUtil::openCoreFile` does. False when it was not opened: the core runs under another account, the file does not exist, or nothing could open it. Each of these is told through `Shell.coreMessage`, in that function's words. Lane: none. |
| `changed`, `loadedChanged`, `seedGenerationChanged`, `savingChanged`, `restartRequiredChanged`, `lastErrorChanged`, `appliedThemeChanged`, `configFileAvailableChanged` | signals | The matching properties changed (`changed` for every staged property and `dirty`). |

`Settings.sideStakes` is a list model over `SideStakeTableModel`, reset whenever the table's
layout changes. Lane: none for all of it: each call below is a `SideStakeTableModel` call on
the GUI thread. When the node refuses an add, edit or remove for want of the wallet
passphrase, the call returns false with no text and the edit is repeated once `WalletOps` has
been given it; `Settings.saving` is true meanwhile, and while it is, these three return false
without a call.

| Name | Kind | Meaning |
|---|---|---|
| `address`, `allocationText`, `allocation`, `description`, `status`, `mandatory`, `editable` | roles | One sidestake; `editable` is false for a mandatory one. |
| `add(address, allocation, description)` | invokable | Adds a local sidestake; true when it is stored at once, false, with `lastError`, when the table refuses it. |
| `added()` | signal | An add was stored, at once or after the passphrase. |
| `edit(row, allocation, description)` | invokable | Edits a local sidestake, as `EditSideStakeDialog` does; a mandatory row is refused before any edit reaches the table. |
| `remove(row)` | invokable | Removes a local sidestake; a mandatory row is refused with `lastError` set; a delete the table refuses returns false, with `lastError` set only when it needed the wallet passphrase and was not given it. |
| `refresh()` | invokable | Reads the table again. |
| `lastError` | property, string | The last refusal of an add or edit (`EditSideStakeDialog`'s text for the table's answer) or the mandatory-row refusal; after a refused delete, the text when it needed the wallet passphrase, and otherwise empty. |

### `Splash` (singleton)

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `loaded`, `total` | properties | The progress in the core's start-up message, or 0 and 0 when the message has none. |
| `message` | property | The whole text of the latest start-up message. |
| `active` | property | The splash was created and not yet destroyed. |
| `finished` | property | The core is ready and the splash was told to close. |
| `progressChanged`, `messageChanged`, `activeChanged`, `finishedChanged` | signals | The matching property changed. |

The splash reads progress from the core's two formats, `<loaded>/<highest> Blocks Loaded
(<n>%)` and `<depth>/<check depth> Blocks Verified`, both from `CTxDB::LoadBlockIndex`.

### `Fonts` (singleton)

| Name | Kind | Meaning |
|---|---|---|
| `uiFamily` | property, constant | The UI font family: the platform's general system font family on macOS and iOS, "Inter" elsewhere. |
| `fixedFamily` | property, constant | The fixed-width family the Widgets address font has on this machine. |

### The core bridge

`QmlCoreBridge` is the target of the core's string-invoked messages. Its slots only emit
signals and return, so the core thread is never held by QML.

| Slot | Effect |
|---|---|
| `error(caption, message, modal)` | `Shell.coreMessage`. Every message is delivered queued; a modal one is also written to the GUI log and stderr when it is posted. |
| `update(caption, version, updateVersion, message)` | `Shell.updateAvailable`. |
| `handleURI(uri)` | Stores the URI as `pendingUri` and emits `pendingUriChanged`. |

`pendingUri` keeps the URI until the send screen's adapter claims it with `takePendingUri()`.

## 3. Mapping from the QML front end's context properties

The QML front end on the `qml` branch of `ZiggySchulz/Gridcoin-Research` (at `3ca8d949f`)
binds eight context properties: `_initModel`, `_clientModel`, `_walletModel`,
`_researcherModel`, `_votingModel`, `_sendCoinsController`, `_nativeDialog` and
`_mrcModel`. This table maps 47 of their members to `Gridcoin.Qml` (no carried file binds
`_walletModel.numTransactions`, so it has no row). "Planned" names the
adapter source file that will provide the member in a later change; the QML name is fixed
there.

| Context property | Member | Gridcoin.Qml name | Notes |
|---|---|---|---|
| `_initModel` | `loaded` | `Splash.loaded` | |
| `_initModel` | `total` | `Splash.total` | |
| `_initModel` | `message` | `Splash.message` | |
| `_initModel` | `startMinimized` | `Shell.startMinimized` | |
| `_initModel` | `showSplashScreen()` | `Splash.active` | |
| `_initModel` | `initializationDone`, `doneLoading()` | `Splash.finished` and `Shell.showMainRequested(minimized)` | |
| `_initModel` | `hideSplashScreen()` | `Splash.finished` | |
| `_clientModel` | `numBlocks` | `ClientStatus.numBlocks` | |
| `_clientModel` | `numBlocksPeers` | `ClientStatus.numBlocksPeers` | |
| `_clientModel` | `difficulty` | `ClientStatus.difficulty` | |
| `_clientModel` | `networkWeight` | `ClientStatus.networkWeight` | |
| `_clientModel` | `coinWeight` | `ClientStatus.coinWeight` | `ClientStatus.coinWeightText` is the masked text. |
| `_clientModel` | `inSync` | `ClientStatus.inSync` | Computed by the module's own sync rule. |
| `_clientModel` | `isTestNet` | `ClientStatus.isTestNet` | |
| `_clientModel` | `statusBarWarnings` | `ClientStatus.statusBarWarnings` | |
| `_clientModel` | `minerWarnings` | `ClientStatus.minerWarnings` | |
| `_clientModel` | `fullVersion` | `AboutInfo.fullVersion` | |
| `_walletModel` | `balance` | `WalletSummary.balance`, `balanceText` | Halfords plus a formatted string, not a double. |
| `_walletModel` | `stake` | `WalletSummary.stake`, `stakeText` | Halfords plus a formatted string, not a double. |
| `_walletModel` | `unconfirmedBalance` | `WalletSummary.unconfirmedBalance`, `unconfirmedBalanceText` | Halfords plus a formatted string, not a double. |
| `_walletModel` | `immatureBalance` | `WalletSummary.immatureBalance`, `immatureBalanceText` | Halfords plus a formatted string, not a double. |
| `_walletModel` | `encryptionStatus` | `WalletSummary.encryptionStatus` | An enum. |
| `_walletModel` | `transactionTableModel` | `RecentTransactions`, for the overview; `TransactionHistory`, for the history page | The overview list is `OverviewTxModel`'s cursor, not the history table; the history is `DetailedTxModel`'s. |
| `_walletModel` | `addressTableModel` | `AddressBook.receiving` and `AddressBook.sending` | The changes are `AddressBook`'s requests. |
| `_walletModel` | `receiveAddressTableModel` | `AddressBook.receiving` | |
| `_walletModel` | `unlockWallet(QString)` | `WalletOps.answerUnlock(id, passphrase)` | |
| `_walletModel` | `cancelUnlock()` | `WalletOps.cancelUnlock(id)` | |
| `_walletModel` | `requireUnlock()` | `WalletOps.unlockRequested(id, title, text)` | |
| `_walletModel` | `askFeeResult(bool)` | `SendCoins.confirmFee(id, yes)` | |
| `_walletModel` | `askFeeDialog(int64_t)` | `SendCoins.feeConfirmationRequested(id, fee, title, text)` | The fee in halfords. |
| `_researcherModel` | `magnitude` | `ResearcherSummary.magnitudeText` | |
| `_researcherModel` | `accrual` | `ResearcherSummary.accrualText` | |
| `_researcherModel` | `cpid` | `ResearcherSummary.cpid` | |
| `_researcherModel` | `status` | `ResearcherSummary.statusText` | |
| `_researcherModel` | `researcherMode` | `ResearcherSummary.mode` | An enum, not 0, 1 or 2. |
| `_votingModel` | `currentPollTitle` | `VotingSummary.currentPollTitle` | |
| `_sendCoinsController` | `recipients` | `SendCoins.recipients` | Typed recipients, amounts in halfords. |
| `_sendCoinsController` | `addRecipient()` | `SendCoins.addRecipient()` | |
| `_sendCoinsController` | `removeRecipient(int)` | `SendCoins.removeRecipient(row)` | |
| `_sendCoinsController` | `updateRecipient(int, map)` | `SendCoins.updateRecipient(row, map)` | |
| `_sendCoinsController` | `clearRecipients()` | `SendCoins.clearRecipients()` | |
| `_sendCoinsController` | `sendCoins()` | `SendCoins.send()` | The confirmation, the passphrase and the fee are asked through signals; the result arrives through `SendCoins.finished`. |
| `_sendCoinsController` | `coinsSentOrFailed(QString)` | `SendCoins.finished(id, outcome, title, message, txid)` | |
| `_nativeDialog` | `information()` | none | QML shows its own windows (a core message gets a CoreMessageWindow, section 7); a prompt answers through the request, signal and answer shape; once the front end exists the module never shows a blocking dialog (section 5). |
| `_nativeDialog` | `warning()` | none | As above. |
| `_nativeDialog` | `question()` | none | As above. |

`_mrcModel`: no member is used by the QML front end; the module's MRC adapter is planned.

## 4. Synchronous reads the module inherits

These are not made asynchronous by the module. Inherited from the models:

- `ClientModel::updateTimer` polls the node interface (`getTotalBytesRecv`,
  `getTotalBytesSent`) on the GUI thread on a timer, and `updateAlert` calls
  `getAlertStatusBarMessage`. Its chain, staking and miner state comes from the state the
  core pushes (`GuiStateCache`), not from the node.
- `WalletModel::drainEventQueue` drains wallet events on the GUI thread and calls into the
  wallet interface.
- `WalletModel::updateStatus` (`getLockState`), its constructor and
  `reloadTransactionView` (`txSource().prime(...)`).
- `AddressTableModel`'s constructor (`getAddresses`), and `WalletModel::updateAddressBook`,
  which reads the label again (`getAddressLabel`) at each address-book notification.
- `ResearcherModel` takes the researcher snapshot from the pushed state; its `reload` runs
  the researcher context's reload on a worker.
- `MRCModel` takes the MRC figures from the pushed state and asks for a quote through
  `GuiState::requestMRCQuote`, which is answered later.
- `VotingModel::applyPushedState` calls `VotingManager::latestActivePollTime()` once, when
  polls first become available.
- `PeerTableModel` and `BanTableModel` call `getPeers` and `getBanned` in their constructors.
  `Network` makes the first read the peers again every 4 s while a debug window is visible;
  the second reads the bans again when the ban list changes, and `Network` makes it do so
  after a ban, or an unban that worked, unless the core has stopped.

Added by `RecentTransactions` (through `OverviewTxModel`):

- `registerView` and `getRows` at attach.
- `getRows` on a drained `VIEW_OVERVIEW` Reset newer than the seed, which is new to the QML
  build.
- `unregisterView` at `detachWallet`.

Added by `TransactionHistory` (through `DetailedTxModel`):

- `registerView`, `getRows` and two `getSettingBool("showorphans")` reads at attach.
- `getRows` of the first 200 rows on a drained `VIEW_DETAILED` Reset newer than the rows
  held, which a filter change, a sort or a rebuild of the store causes.
- `getRows` of at most 4,096 rows, 100 ms after the last change of the visible rows or a
  Reset, when those rows, or as many on either side, are not loaded.
- `getRows` of at most 4,096 rows for the row of a sort's or a `focusTransaction` call's
  transaction, when it is not loaded.
- `unregisterView` at `detachWallet`.

`setViewLimit`, `setViewFilter`, `setViewSort` and `rowForKey` run on the serial lane. Under
`-multiprocess` each call above is an IPC round trip on the GUI thread.

Added by `Settings`:

- `OptionsModel::setData` on Apply, with the `getSetting*` and `changeSettings` calls it
  makes for the node's settings.
- The seed's `OptionsModel::data` read of the UPnP row (`getSettingBool("upnp")`).
- `changeSettings` on Apply, for a proxy an earlier version kept.
- Up to two `getSettingBool` reads (`OptionsModel::needsSettingsElevation`) before an Apply
  that changes UPnP or side staking.
- The wallet's lock state (`getLockState()`), once the node has refused a sidestake edit that
  needs the wallet passphrase.
- The `SideStakeTableModel` calls behind `Settings.sideStakes` that reach the node
  (`addRow`, `setData`, `removeRows` and `refresh`); its reads come from the table's
  cached snapshot.

Each is an IPC round trip on the GUI thread under `-multiprocess`.

## 5. Request, signal, answer

Every prompt the module raises follows one shape: QML calls a `Q_INVOKABLE` request that returns
at once with a request id, the module emits a signal saying what it needs, QML answers through a
second `Q_INVOKABLE`, and the module emits `finished` or a failure signal that keeps the request
open. There is no nested event loop and no blocking connection anywhere in the
module but one: `gridcoinresearch-qml`'s start-up error box in `qml_main.cpp`, shown from
the factory before `GuiMain` opens its log, connects to a daemon or starts the core, as
`GuiMain`'s own start-up error boxes are. Besides the synchronous calls section 4 lists, the
module has two waits on the GUI thread by design: one inside the event loop,
`Security.confirmEncrypt(id, true)`'s wallet encryption (section 6; an IPC round trip under
`-multiprocess`), and one at teardown in `GuiFrontEnd::detachModels`:
`QmlCallRunner::drain()`, where teardown waits for an in-flight serial call.
`WalletOpGate::detach()`, which `QmlFrontEnd::detachWallet` calls after that drain, does not
wait for a passphrase check still running on the modal `GuiIpcWorker`: it cancels it, and ends
a capability already granted. `SecurityAdapter::detach()` cancels a change or an unlock still
running there, logs its name, and does not wait for it either; nor does `WalletBackup::detach()`
wait for a backup's copy, which it cancels: a copy of the wallet that the core has begun is
finished first, and nothing is written after it. `AddressBook`'s detach, called there too, makes a confirmed
change that the drained lane never started: at most three wallet calls on the GUI thread, with no prompt. A new receiving
address is not made there. `ResearcherSetup`'s detach saves a mode that the drained lane never started, with one
call. In the split build a call still blocked there ends when
the connection is dropped. In the monolithic build `StartGridcoinQt` waits for that worker before
`Shutdown()`. The end of the capability is one wallet call on the GUI thread (an IPC round
trip under `-multiprocess`). The module's pooled calls are not waited for in the module: the
composition root reaps the global `QThreadPool` on the GUI thread after `detachModels`
(`FrontEndDetachGuard`), on every exit path. `test/lint/lint-qml-module.sh` is a tripwire for
the common blocking constructs in the rest, not a proof.

The wallet-operation gate is the worked example. `SendCoins.confirmSend(id, true)` asks `WalletOps` for the wallet.
The gate first reads the lock state on the serial lane; a locked wallet, or one unlocked for staking only, emits
`WalletOps.unlockRequested(id, title, text)`, and the unlock dialog answers with `WalletOps.answerUnlock(id, passphrase)`
or `WalletOps.cancelUnlock(id)`. A wrong passphrase emits `unlockFailed`, and the request waits for another answer. With
the send authorised, each attempt runs on the serial lane; a fee above the accepted one emits
`SendCoins.feeConfirmationRequested`, which `SendCoins.confirmFee` answers; the result is `SendCoins.finished`. What a
passphrase authorises lasts five minutes, and it ends sooner if the wallet locks or its passphrase is changed; a fully
unlocked wallet asks for none, and can lock during the send too. If the send is no longer authorised when an attempt
runs, the wallet sends nothing and says so, and the gate asks for the passphrase again (`unlockRequested` with the same
id) unless the wallet needs none by then; the send then goes on with the fee accepted so far. The gate takes the prompt
latch, which `Security`'s passphrase prompts take too, so one operation of the gate or one passphrase prompt runs at a
time across the module (`AddressBook`'s calls that need no passphrase do not take the latch): a send asked for while the latch is held, or whose read the runner refuses after its close at quit, finishes
at once with `Busy`.

`Settings` uses the gate too. `Settings.apply()` asks before it writes when UPnP, the proxy or side staking
changes, and a sidestake edit asks after the node has refused it. Its writes are the options and sidestake tables'
synchronous calls, so they run on the GUI thread when the request is granted, and the authorisation ends after them.
When one throws, the end is queued on the serial lane first, and the exception is thrown again there behind it, so the
runner classifies it as it does a serial call's. A write that needs no passphrase, the comparison before a Save, the
seed's delivery and `sideStakes.refresh()` go through the same guard: the call returns false or nothing, never an
exception into QML. After any of these `saving` is true, so that the page starts no change, until `discard()`, a
`leave()` with no request open, or the detach.

`PollActions` uses it as well. Each poll window it serves is a window of its own, which can cover the main one, so it has
its own `UnlockDialog`. A dialog's `accepts` function says which requests it answers: the poll window's takes only its own
request, and the main window's takes every one but `PollActions.unlockId`. When the user closes the poll window before the
send, the request is cancelled; one whose lock state is still being read cannot be, so it is remembered, and cancelled when
the gate asks for its passphrase or ended when the gate grants it. A poll asks for its fee before it asks the gate: closed
while the fee is read or at the question, the request ends at once, and what the read then brings is dropped.

One answer blocks: `Security.confirmEncrypt(id, true)` returns only after the wallet's encryption call has returned
(section 6). QML must call it directly from the handler of the input that confirms, never through `Qt.callLater`, a
`Timer` or another queued hop: a quit already queued would run first, end the event loop, and the confirmed encryption
would never start.

`Security`'s prompts take the same shape. The encryption: `Security.requestEncrypt()`, then `passphraseRequested(id,
Encrypt)`, answered by `answerEncrypt(id, passphrase, repeat)`; then `encryptConfirmationRequested(id)`, answered by
`confirmEncrypt(id, yes)`, which runs the encryption; after a success the list of old backups is read on the serial
lane, and its delivery emits `finished`. The change and the unlock: `requestChangePassphrase()` or
`requestStakingUnlock()`, then `passphraseRequested(id, op)`, answered by `answerChangePassphrase` or `answerUnlock`;
the answer's call runs on the modal `GuiIpcWorker`, and its delivery emits `passphraseFailed`, keeping the request open,
or `finished`, or, after an unlock's error, neither (section 6). Each result with a message is shown in a notice, whose
closing calls `acknowledge(id)`.

`PsgtWorkbench.sign()` uses the gate too. It decodes the PSGT on the serial lane before it asks, so that a PSGT the node
refuses opens no prompt. When the gate cannot begin, or the prompt is cancelled, the action ends with that in its status
line. `MainWindow.qml` shows `actionFinished` in the result prompt only while the Multisign page is not on show.
`PsgtPool.sign()` uses the gate for the entry that was selected when it was called. It decodes nothing first, a cancelled
prompt ends it without a word, and a gate that cannot begin is told through `actionFinished`.

`AddressBook`'s requests take the shape too. Each returns its id at once, and `finished` never comes inside the request,
also when the GUI thread alone decides the outcome: QML then has the id to match it with. One change runs at a time.
`AddressBook` uses the gate for a new receiving address only, and only after a draw without the passphrase has failed. A
dialog that closes while its change runs calls `abandon(id)`; the change goes on, but for a new address
whose first draw finds that it needs the passphrase, which is cancelled. A failure then comes as `failedUnattended`, which the main window shows, since the page that asked can be gone. A delete has no dialog that waits
for it, so a refusal always comes that way; a call that throws goes to the runner's policy.

## 6. Lanes

`QmlCallRunner`'s serial lane (one thread, in order) runs every call not named here. The
pooled lane (the global `QThreadPool`) runs calls whose results may arrive in any order.
`AddressBook.requestUnbooked()` runs `getUnbookedReceiveAddresses` there too: it may wait for
a core lock, so it is on neither the serial lane, where the status reads of that lane would wait behind
it, nor the modal worker.
`AboutInfo.checkForUpdate()` runs `checkForLatestUpdate`, `Diagnostics.run()` runs
`runDiagnostics`, `ClientStatus` reads the scraper snapshot, `ResearcherSetup`
reads the project rows, which can be slow, and `Polls` runs `buildPollTable`, which
can take minutes, on the pooled lane.
The RPC console's commands will run in the order they were
typed, on an ordered lane, as the Widgets console runs them: a `walletpassphrase` must
finish before the command typed after it starts. The pooled lane keeps no order, so the
console never uses it.

Both lanes deliver on the GUI thread, queued, under a generation. `drain()` cancels queued
calls on both lanes and waits only for the in-flight serial call. After `close()` or
`drain()` every post is refused. A call whose `fn` throws a lost daemon connection goes to
the front end's `on_disconnect`, on the worker, also when the runner closed while the call
was running. Any other exception a `fn` throws is logged on the worker and, while the runner
is open, handed, queued, to the front end's `on_failure` on the GUI thread, which routes it
as `GridcoinApplication::notify` routes an exception from an event handler; the runner never
rethrows it through Qt's event delivery. A call still running when the runner closes, and
that then throws anything but a lost connection, is logged and not handed over. A call's
`deliver` runs on the GUI thread like any event handler, and the runner does not catch an
exception from it. A pooled closure may capture `interfaces::` references but never an adapter or
model pointer.

A pooled call starts at once unless the global pool is saturated; one still queued when the
runner closes or moves to a new generation does not run. A call posted once
`FrontEndDetachGuard` is armed (from `attachModels()` onward) is reaped before `node` is
destroyed, on every exit path. A call posted earlier (at `construct()` or during the
`isCoreReady()` wait) is not reaped before `node` is destroyed on a throw between
`makeNode()` and the guard. It was posted before `node` existed, so it cannot hold it.

Serial closures. A serial closure captures `interfaces::` references taken at post time (`Node&` from `ClientModel::node()`, `Wallet&` from `WalletModel::wallet()`, `WalletTxSource&` from `WalletModel::txSource()`, the `VotingManager&` that `VotingSummary` and `PollActions` received at `attach()` from `ModelBundle::voting_manager`, the `ResearcherContext&` that `PollActions` and `ResearcherSetup` received there from `ModelBundle::researcher_context`, and the `PSGTPoolContext&` that `PsgtWorkbench` and `PsgtPool` received from `ModelBundle::psgt`), never an adapter or model pointer; it also captures the result holder its `deliver` reads. It calls no model method: the models' getters read the state the core pushes, which is GUI thread only, so an adapter reads that state in its `deliver`. A pooled closure captures `interfaces::` references and the result holder its `deliver` reads (a `std::shared_ptr` to a plain value struct), never an adapter or model pointer. The `deliver` function runs on the GUI thread and may use the adapter, which the provider owns past the runner.

The calls on the serial lane that stand in for a model method, or are one:

- `VotingManager::currentPollTitle()`, called by `VotingSummary` in place of `VotingModel::getCurrentPollTitle`, which also reads the model's availability; the closure cuts the title to 80 characters and maps '_' to ' ', as that method does, and stores nothing. The availability is read on the GUI thread before the read is posted and again at its delivery.
- `VotingManager::submitVote`, called by `PollActions` in place of `VotingModel::sendVote`, once the gate has granted the wallet.
- `WalletModel::sendCoins`: the one model method called on the serial lane, by `SendCoins`' send attempt, and so the one exception to the rule above: that closure captures the model by reference. It checks the recipients it is given (each address with the model's own `validateAddress`, which is `DecodeDestination` and `IsValidDestination`; that each amount is above 0; that no address comes twice), calls `Wallet::sendCoins()`, and maps the result to a `SendCoinsReturn`; stores nothing. The serial lane is drained before `detachWallet`, so the model outlives the call.
- `Wallet::getNewReceiveAddress`, `isMine`, `getAddressLabel`, `setAddressBook` and `delAddressBook`, called by `AddressBook` in place of the `AddressTableModel` methods that add, edit and remove an entry, which make the same calls on the GUI thread. The address is validated on the GUI thread before the call is posted.
- The `ResearcherContext` calls of `ResearcherSetup` that `ResearcherModel` has a method for; "The researcher wizard" below names them.
- `VotingManager::submitPoll`, `estimatePollFee`, `getPollTypes` and `pollV3Enabled`, and `ResearcherContext::whitelistProjects`, `maxProjectNameLength` and `maxProjectUrlLength`, called by `PollActions` in place of the `VotingModel` methods that make these calls on the GUI thread.
- `WalletTxSource::setViewSort`, `setViewFilter` and `rowForKey`, called by `TransactionHistory` in place of `DetailedTxModel::sort`, `setFilter` and `rowForKey`, and `setViewLimit`, called by `RecentTransactions` in place of `OverviewTxModel::setLimit`. Those methods make the same calls on the GUI thread.

Coalescing. Each adapter has at most one read of a kind in flight; a trigger that arrives meanwhile is remembered, and the read's delivery posts it again once. This holds for the scraper snapshot, the project rows and each of the two poll lists on the pooled lane, for the status, poll-title and limit reads on the serial lane, for `AboutInfo.refreshUpdateCheck()`'s node read, and for the `Settings` seed, which runs on the serial lane (a `reload()` or settings notification while one is in flight posts one more). `AddressBook.requestUnbooked()`, `PollActions.readPollForm()` and the fee read of `PollActions.createPoll()` are the exceptions: each call posts its own read. `TransactionHistory` has at most one view change and one lookup in flight: filter and sort changes made meanwhile go out together in one call when the first is delivered, and a lookup that a view change overtook is asked again after it. A lookup's answer is used only if the row still holds the wanted transaction once the queued events are applied; after three answers that do not, or one that finds no row, a sort ends with no current row and a `focusTransaction` leaves the current row as it is. A read's in-flight state is cleared only by its delivery, or by a new attach, whose earlier reads never deliver, or, for the traffic sampler, by `clearTraffic()` or a change of the range; the `Settings` seed's and `TransactionHistory`'s are also cleared by a detach.

Some reads do not coalesce. `AboutInfo.checkForUpdate()` returns 0 while a check is running. `Network`'s traffic sampler drops a tick that arrives while its read is in flight, and `clearTraffic()` and a change of the range also clear its in-flight state, because the earlier reads never become a sample. `Diagnostics.run()` returns 0 while a run is in flight. `PsgtWorkbench.inspect()` returns false while an action runs. `ResearcherSetup.refresh()` does nothing while `busy`, and a wizard opened again after `close()` can post its `snapshot()` read while the closed one's is in flight.

The researcher wizard. `ResearcherSetup` calls `ResearcherContext` itself, because `ResearcherModel`'s methods for the same calls, except `reload()`, block the GUI thread. `switchMode()`, `reload()` (for solo and Refresh; the core reloads by itself when the mode changes) and the `snapshot()` read after them are one job of the serial lane, and `busy` holds until that read is delivered: a push that arrives meanwhile can be older than the call. The next page follows from the user's choice and that read, never from a push. A `reload()` that throws is logged and the job goes on (`ResearcherModel` goes on too, but logs nothing), but for a lost connection, which is thrown on to the runner. The calls take `cs_main`, so the module's other serial calls wait behind them. After `close()` a delivery changes nothing the wizard shows; that of a save or a reload still asks the core for a push, and a save that failed is reported by `resultAfterClose`. The model shows a saved mode only with a later push. Until then a wizard opened again starts on the mode page, with the mode and the email of that save.

The update check. `AboutInfo.checkForUpdate()` runs `checkForLatestUpdate` on the pooled lane. When it returns no version, the same closure re-reads the node's `disableupdatecheck` setting, so a setting changed at run time is reported as the configuration reason, not as a network failure. Each About open calls `AboutInfo.refreshUpdateCheck()`, which re-reads this process's `-disableupdatecheck` at once and the node's setting on the serial lane. A new attach clears a check left pending by an earlier attach, whose result is never delivered: `updateCheckRunning` turns false with `updateCheckRunningChanged`, and no `updateCheckFinished` carries the earlier id.

Constraints on later steps. No caller may call `QmlCallRunner::bumpGeneration` between `attachModels` and `detachModels`: a bump drops the deliveries of reads in flight, and an adapter whose delivery was dropped keeps its read in flight for the rest of the session. No step may block the serial thread waiting for a user answer: a prompt happens between serial calls.

The wallet-operation gate. `WalletOps` checks a passphrase on the modal `GuiIpcWorker`, as `AskPassphraseDialog` does, and not on the serial lane: a refused passphrase is held back for up to thirty seconds, and every status read of the module would wait behind it. An accepted one begins a capability on the wallet (`interfaces::Wallet::beginElevation`) for the kind of operation the request named. After a refusal the check reads the lock state there too. The gate's other wallet calls run on the serial lane: its lock-state read before a prompt, the calls of a granted operation (a send, a poll or a vote, the draw of a new address, a PSGT's signing) and, but for the exceptions below, the end of the capability. No serial call waits for the user: each prompt is emitted from the delivery of a call that has returned. Across a send's fee question the capability is held and no serial call of the send is in flight; a poll's fee question comes before the gate is asked.

A capability is held by a lease, which makes at most one call to end it, whichever comes first: on the serial lane after the operation's last call; there too before an exception thrown by an operation's serial call is classified, and before the passphrase is asked for again; on the modal worker when the check finds, before it reports, that the request was cancelled or the gate detached; on the serial lane when the cancel came later than that; or, for a lease still held at quit, synchronously on the GUI thread in `detachWallet`, after the event loop has ended. A call that fails is logged, and the capability then ends with the connection, or at its deadline at the latest. A release that a moved generation dropped is posted again by the next request, before its own read; one that the runner's close or drain at quit dropped or refused is made in `detachWallet`, since a closed runner refuses every later post. An exception the check throws is thrown again on the serial lane, so that the runner's policy classifies it like any other.

The gate's serial closures capture what they need of the `Wallet&`, the request's lease (a `std::shared_ptr` holding the `Wallet&` and two flags), a result holder, the operation's own closure and a check's exception, never the gate. The check's closure shares ownership of the wallet instead, since it can outlive the detach, and reaches the gate only through a pointer that `detach()` clears. After `detach()` only a call still running on the modal worker, this check, one of `Security`'s or a backup's copy, keeps the wallet for the module, and with it the connection's event loop. The rule above on `QmlCallRunner::bumpGeneration` covers the gate, since `WalletOps.busy` implies attached: for the gate, a dropped delivery leaves the shared prompt latch held until detach (so `Security`'s passphrase prompts are refused too), and a dropped release is posted again by the next request.

The wallet security prompts. `Security` runs the passphrase change and the unlock on the modal `GuiIpcWorker`, for the gate's reason: a refused passphrase is held back for up to thirty seconds, and every status read of the module would wait behind it. The job shares ownership of the wallet, holds the passphrases in its own closure, and reaches the adapter only through a pointer that `detach()` clears, so it can outlive both. An exception an unlock throws is thrown again on the serial lane, for the runner's policy; the request then stays as it is until detach. An exception a change throws is never handed on: the user is told instead that either passphrase may open the wallet, and which to try first. The lock-state read, the lock and the list of old backups run on the serial lane, and their closures capture the `Wallet&`.

One wallet call runs on the GUI thread inside the event loop: `Security.confirmEncrypt(id, true)` calls `encryptWallet` directly and returns only after it, as Widgets' `AskPassphraseDialog` encrypts. For as long as the call takes, the whole QML GUI does not repaint or take input. That is the encryption's own work (key derivation, `NewKeyPool`, `CDB::Rewrite`) plus any wait for the wallet lock while other wallet work already running holds it (a block being connected, the stake miner, a wallet-wide scan), as under Widgets. The call runs under the application's wait override cursor, as Widgets' `AskPassphraseDialog` runs it under its `BusyCursor`. A quit requested meanwhile is handled after it, so no quit the GUI handles can discard an encryption the user confirmed. No thread waits for a QML dialog or answer during the call: every core message is delivered queued (section 7), and the module's only blocking construct, `qml_main.cpp`'s start-up error box, runs before the event loop. Two bounded waits remain, both as under Widgets. In the monolith the call holds `cs_wallet` on the GUI thread, so a core thread that takes that lock (the staking miner's `TrySignClaim`, while it holds `cs_main`) waits until the encryption ends. A URI handed to the GUI (`ThreadSafeHandleURI`, outside the module, a blocking queued call from the URI-listener thread) waits until the call returns. While the encryption runs, the operating system may report the GUI as not responding (Windows after about five seconds, then offering to close the program; some Linux desktops offer Force Quit). Ending the process then, like a session-end kill, cuts the encryption off part-way, as it would under Widgets. A kill after the database commit and before the rewrite leaves an encrypted wallet whose file was not rewritten. It is the module's only own wallet call that blocks the GUI thread while the event loop runs (section 4 lists the synchronous reads the module inherits, such as `WalletModel::updateStatus`'s lock-state read); the module's other own synchronous wallet calls, `WalletOps`' detach release and `AddressBook`'s calls for a queued change, run only after the event loop has returned. `lint-qml-module.sh` holds the in-loop exception to one marked line (`QML-GUI-THREAD-CALL`), and the standing unlock to another (`QML-STANDING-UNLOCK`).

The prompts' phases. A `Security` prompt is `Reading` while its lock-state read runs (and after a connection lost during it), `Prompted` while it waits for a passphrase, `Confirming` while the encryption's confirmation is asked, `InFlight` while a change or an unlock runs (after an unlock's error, until detach), and `Encrypting` from the encryption's call until the call failed or the list of old backups was delivered. Each answer is accepted only in its own phase. The passphrase window refuses the user's close in the last two, and in `InFlight` takes it as a cancel unless a user's quit waits, which has cancelled the change already; a close sent once a quit was made is accepted. A call's delivery acts only if its request is still open and in the phase that made the call; otherwise it drops its result and logs. The finish step takes the id and is a no-op unless that id is open, so a stale delivery can never release the latch or clear a newer request. At detach a change or an unlock still running is logged by its name, its result is not delivered, and nothing is emitted.

Quits that wait. Some endings must be read before the application goes: which passphrase opens the wallet, and which old backups still hold unencrypted keys. `SecurityAdapter` knows whether one of them holds a quit, and `QmlFrontEnd` remembers the quit. When the notice of a passphrase change is closed and nothing else holds the quit, `QmlFrontEnd` makes it, once. Closing the notice of an encryption that succeeded, or of a change that lost the connection, quits whether or not a quit was remembered; after an encryption that threw, the remembered quit is dropped, and the runner's policy, which gets the error then, ends the application.

- The core's stop (`requestQuitForCoreStop`) waits only under `-multiprocess`: while a change runs, from an encryption that succeeded or threw until its notice is closed, and while a change's notice is open. A change that was refused, and whose window waits for another answer, finishes as `NotChanged` then. While the quit waits, `ClientModel::stopPolling()` has stopped the poll of the core, and `NetworkAdapter::stopPolling()` the peer table's refresh and the traffic sampler. In one process the core's stop is the application's, and is never held.
- The user's quit (`Shell.requestQuit()`, `Shell.requestClose()`, `Qt.quit()`) waits in both builds: while a change runs, which it also cancels, and between an encryption and its notice. While it waits for a change, the passphrase window says so, and "Close now" (`quitNow()`) quits. A user's quit while a notice is open is made at once, since the user has the message in front of them.
- `QmlFrontEnd::requestQuit()`, unlike `Shell.requestQuit()`, is never held: a termination signal, a session end and, on macOS, the quits that Qt cannot tell from a logout (Cmd+Q, the application menu's and the Dock's Quit) go there or straight to the application.
- A notice that cannot be shown is acknowledged at once, so nothing is held for a window that never opened.

Passphrases. A passphrase crosses from QML only as an answer's argument: the passphrase window passes its fields' text straight to the answer and clears the fields when it submits, on every result for its own request, and when it closes. In C++ every passphrase for the wallet becomes a `SecureString` (a repeat is only compared), and every `SecureString` is reserved to `MAX_PASSPHRASE_SIZE` before it is filled; the encryption's passphrase stays in one while its confirmation is asked. `test/lint/lint-qml-module.sh` refuses a `QString`, `QByteArray`, `std::string` or `QVariant` member whose name starts with `m_`, or a `Q_PROPERTY`, named for a passphrase in the module's C++, a QML property of type string, var or variant named for one, and `XMLHttpRequest` in the carried QML.

## 7. Core messages

A core message raised in the GUI process while the main window exists reaches
`Shell.coreMessage` queued, from whatever thread raised it, and that thread never waits for
the QML front end. `Settings.openConfigFile()` and `DebugInfo.openDebugLog()` emit the signal
themselves, non-modal, on the GUI thread. Under `-multiprocess`, messages raised in the daemon stay in the
daemon's log and stderr. A message raised while no main window exists (before it is
constructed, or once teardown has cleared it after the event loop) is not shown, and is
written to the GUI log and stderr, modal or not, as under Widgets. One raised after the
event loop has returned but before that teardown is not shown either, and only a modal one
is logged.

Each modal message is also written to the GUI log and to stderr when it is posted, so a
message whose dialog closes before it is read (for example one followed at once by a
shutdown) is still recorded. The root shows core messages as described below. For an init
error that ends start-up, the log and stderr remain the only reliable record until a later
change adds its dialog, because start-up returns before the event loop runs. The Widgets
front end still holds the raising thread until its dialog closes.

The root, `WindowManager.qml`, shows each core message in a window of its own, a
`CoreMessageWindow`, created when the message is shown and destroyed once it is dismissed:

- Messages wait in one queue, in arrival order, modal or not. One is shown at a time: the
  root's `currentMessage` holds the message on screen, and a message that arrives while it
  is open is shown after the user closes it. Nothing waits on the queue: it decides only
  what the user sees, and when.
- The next message is shown from a `Qt.callLater` call, never inside the closing window's
  close handler, so its window is created only after the previous window's close has
  finished. `Qt.callLater` runs a close and the arrivals of one turn of the event loop as
  one call, which shows at most one message.
- A modal message's window is application-modal and a non-modal message's window is not;
  each window takes its modality before it is shown.
- Once a quit is requested, the queued messages are cleared and not shown; each is already
  in the GUI log.
- Who logs what: the front end writes each modal message to the GUI log and stderr when it
  is posted, and the root writes each non-modal message to the GUI log when it is delivered,
  so every message the root receives reaches the GUI log once, whether or not a window shows
  it. A non-modal message posted after the event loop has returned, before teardown clears
  the main window, is never delivered and is not logged, as before.
- Under `QApplication`, `QCoreApplication::quit()` and a quit the platform posts close only
  top-level widgets: no quit closes a QML window, so the root's close handler sees only the
  closes of its own windows.

Notices. The root's `showNotice(kind, title, text)` shows a notice outside the wallet's windows, through the tray icon;
`kind` is `"information"`, `"warning"` or `"error"`, and both texts are plain and already translated. The root calls it for
`PsgtPool.signatureRequested`. A desktop without a tray shows no notice.

## 8. The carried tree

- Source: `src/qt/qml`, carried from the `qml-reset` branch of `ZiggySchulz/Gridcoin-Research`
  at `e66826761` (his six-commit rework of the `qml` branch at `3ca8d949f`, with the same
  tree), with his commits replayed under his authorship.
- Modules: `Gridcoin.App` (target `gridcoinqmlapp`), `MMPTheme` (target `gridcoinqmltheme`)
  and `CurrentTime` (target `gridcoinqmltime`). The `qml_assets` resource holds the icons at
  `qrc:/icons/...` and the fonts under `:/fonts/`. The tab menu's icons are under
  `qrc:/icons/tabmenu/`, because the Widgets resources already serve a file at `:/icons/menu`.
- The root is `qrc:/qt/qml/Gridcoin/App/WindowManager.qml`, which `gridcoinresearch-qml`
  loads.
- Fonts: `Fonts.uiFamily` is the system font family on macOS and iOS and Inter elsewhere, and
  `LoadQmlFonts` registers the bundled fonts. `MMPTheme` takes its font family from it.
- The root and its shell (`WindowManager.qml`, `SplashScreen.qml`, `MainWindow.qml` and
  `TabMenu.qml`), the overview (`OverviewView.qml` and `RecentTransactionItem.qml`), the
  history page (`HistoryView.qml`) and the table header it uses (`TableHeader.qml`), the
  status footer (`StatusFooter.qml`), the About window (`AboutWindow.qml`), the settings
  screen (`SettingsView.qml`), the send page (`SendView.qml`), the receive and favourites pages
  (`ReceiveView.qml` and `FavoritesView.qml`) with their address dialog (`EditAddressDialog.qml`),
  the unlock dialog (`UnlockDialog.qml`), the voting page and its details, vote and create windows
  (`PollView.qml`, `PollDetailsWindow.qml`, `PollVoteWindow.qml` and
  `PollCreationWindow.qml`), the researcher wizard (`OnboardingWindow.qml`) and the new `MultisignView.qml`, `PsgtPoolView.qml`,
  `WizardModeDetailPage.qml`, `WizardProjectsPage.qml`, `WizardProjectTable.qml`, `AddressMenu.qml`, `AddressPicker.qml`,
  `BuildMismatchBanner.qml`, `VersionInfoWindow.qml`, `WalletPromptDialog.qml`,
  `WalletPrompts.qml` and the wallet security screens (`PassphraseWindow.qml`,
  `SecurityNoticeWindow.qml`, `SecurityActionsMenu.qml` and `SecurityHost.qml`), the backup's
  (`BackupHost.qml`, `BackupWindow.qml` and `SaveFolderDialog.qml`), the debug window
  (`DebugConsoleWindow.qml`) and the new `DiagnosticsWindow.qml` and
  `CommandLineOptionsWindow.qml` bind
  `Gridcoin.Qml` or no context property at all. No carried file binds the context properties
  of the branch it came from any more, and `test/lint/lint-qml-module.sh` fails when one does:
  its list of exceptions is empty.
- Pages without a tab: a view emits `pageRequested(path)`, and `MainWindow.openPage(path)` shows
  that page in its place. The tab last shown stays marked. The page emits `backRequested()` to return
  to the view it was opened from, without the out-of-sync question; a click on any tab, the marked
  one included, leaves it, unless Send is answered No while out of sync or the polls are refused.
  Views are destroyed on leaving, so a page's texts live in its adapter.
- Window state: Qt 6.7 and later defer a QML assignment to `visible` or `visibility` on a
  window whose QObject parent is the root `Item`, which is in no window itself; a declared
  `visible: true` and such an initial property are deferred alike. So the root drives its
  windows only through the `QWindow` methods: `show()`, `showNormal()`, `showMinimized()`,
  `showMaximized()`, `setVisible()` and `hide()`. `test/lint/lint-qml-module.sh` fails when
  `WindowManager.qml`, `SecurityHost.qml` or `BackupHost.qml` assigns to a `.visible` or `.visibility` property,
  as in `mainWindow.visible = true`; it does not see a declared `visible: true` or an initial
  `visible` or `visibility` given to `createObject`, so those are left to review. A later
  change that writes a window's state from another file follows the same rule.
- Stacking: only the root's `showMainWindow()` raises the main window, for a tray click and an
  accepted URI too, for the wizard's out-of-sync notice, for a wizard save that failed after
  the close, and at the wizard's end. It then raises
  an open core message, the wallet's notices and, last, the application's modal window, and
  requests activation only for the window it raised last: X11 carries out the activation of a
  window that is being shown once it has appeared, after the raises. A core message, a wallet
  notice, the About window, its version window, the researcher wizard and a window opened
  through `openWindow()` end the same way when they open: one that is not modal stays below an
  open modal window. When the last core message is closed, the modal window it covered is
  raised again. A minimized core message or modal window is restored. The window manager has
  the last word on the order, under Wayland above all. A new application-modal window needs no
  line of its own in any of these places.
- The debug window, and the diagnostics and command-line options windows that its buttons open,
  are created by the main window's `openWindow(file, properties)`, not in the view whose button
  opens them: a window's bindings and handlers end with the context that created it, and a
  view's goes when another view is shown. The function returns the window, or null, with a
  warning in the GUI log, when the file cannot be opened. Once the user has closed the window it
  is destroyed; one that is only hidden is kept. A new window that a view opens goes the same
  way, as the voting page's three do.
- A URI: `showMainWindow()` runs for it unless a quit was requested. The program listens for
  URIs only once the main window exists.
- Qt versions: the carried tree loads on Qt 6.4 or later with the Qt5Compat
  GraphicalEffects module (section 1). Without it `gridcoinresearch-qml` stops at start with
  a message naming the module (section 1). A root that compiles but cannot be created ends
  the GUI with a "could not start" message box and EXIT_FAILURE, and the GUI log (debug.log,
  or debug_gui.log under `-multiprocess`) holds the QML errors. Three files import the
  module: `ColorizableImage.qml`
  tints the tab menu's icons with its `ColorOverlay`, and `InfoPopup.qml` and
  `MMPControls/GroupBox.qml` draw their shadows with `DropShadow`. Under Qt Quick's software
  adaptation the tinted icons and the shadows draw nothing.
- The folder dialog: only `SaveFolderDialog.qml` imports `QtQuick.Dialogs`, and `BackupWindow.qml`
  loads it when the form opens, so the program starts and saves without it. Where the platform
  has no folder dialog of its own, Qt draws one: Qt 6.4 inside the form, 6.9 in a window of its
  own. That one is not modal, so the form is disabled while it is open. Its Open returns the folder
  selected in its list, never the one that is open, so after a Cancel in another folder the form
  offers the open one, if it is a folder on this computer.
- The translation scan skips the carried tree for now.
