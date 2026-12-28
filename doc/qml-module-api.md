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
  (section 8), whose types do not load without Qt Shader Tools.
- `install_dependencies.sh` with `ENABLE_QML=true` installs the Qt5Compat GraphicalEffects
  module only on Debian, Ubuntu and Linux Mint. On every other system a QML build installs
  it, with Qt Shader Tools, by hand.
- `gridcoinresearch-qml` compiles its QML root at start, before it opens its log or connects
  to a daemon, and exits with a message naming what failed when the root does not compile;
  when the Qt5Compat effects module is the cause, the message says so.

## 2. Names available now

Units rule: an amount is exposed as a `qint64` count of halfords plus a formatted string,
never as a floating-point GRC value. An enumeration is a `Q_ENUM` of the module, never an
integer literal.

The status singletons below are owned by the provider, as `Shell` and `Splash` are, and are
attached to the models by `QmlFrontEnd::attachModels` and detached by the matching detach
hooks. Unattached, every invokable is safe and does nothing, or returns 0 or false. The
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
| `summaryChanged` | signal | Any property changed. |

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
| `maskedChanged` | signal | `masked` changed. |

These eight roles are the only ones: the model makes no address-book call; `addressText`
reads the label each record carries. Its other calls on the transaction source run on the GUI
thread (section 4).

`VotingSummary` (singleton): the overview's current poll title.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `available` | property, bool | `VotingModel::available()`: polls are available once the wallet is in sync. False while no model is attached. It changes at once, also while a title read is in flight. |
| `currentPollTitle` | property, string | `VotingManager::currentPollTitle()` with `VotingModel::getCurrentPollTitle`'s rule (cut to 80 characters, '_' shown as ' '), read while polls are available (`VotingModel::available`, read on the GUI thread): at attach, when they become available, on each new poll and every 60 s. While they are unavailable no read is posted. When they stop being available the title is emptied without a read; if a read is in flight then, it is emptied when that read is delivered, if they are still unavailable. Shown as plain text. Lane: serial. |
| `availableChanged`, `currentPollTitleChanged` | signals | The matching property changed. |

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

`Clipboard` (singleton): the system clipboard for QML. Lane: none; it has no attach.

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | As for `Shell`. |
| `setText(text)` | invokable | Writes `text` without its thin spaces (U+2009), the digit-group separators of a formatted amount. |
| `text()` | invokable | The clipboard's text. |

### `Shell` (singleton)

| Name | Kind | Meaning |
|---|---|---|
| `marker` | property, constant | Identifies the provider that owns the instance; used by the identity tests. |
| `shown` | property | True once the composition root asked the root to show its main window (`showMain`). |
| `startMinimized` | property | True when the main window was asked to show minimized (`-min`). |
| `quitRequested` | property | True once a quit was requested; from then on `requestClose()` returns true, so the main window's close handler accepts every close. |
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
| `requestQuit()` | invokable | Begins an application quit through the front end. |
| `requestClose()` | invokable | For the main window's close handler. Returns true when the window may close and the application quits; false when it was hidden to the tray instead (`hideToTrayRequested`). A hidden window with no tray could not be restored, so there is no hide without a tray. A later change may answer false and ask QML to confirm first, for confirm-on-close, quitting once QML answers. |
| `shownChanged`, `startMinimizedChanged`, `quitRequestedChanged`, `ipcInfoChanged` | signals | The matching property changed; `ipcInfoChanged` is emitted each time the IPC details are set, whether or not they differ. |
| `coreMessage(caption, message, modal)` | signal | A core message, delivered queued: the thread that raised it never waits for QML. |
| `updateAvailable(caption, version, updateVersion, message)` | signal | The core found a newer version. |
| `buildMismatchWarning(guiCommit, nodeCommit)` | signal | The mixed-build banner. |
| `showMainRequested(minimized)` | signal | The root should show its main window. |
| `hideMainRequested()` | signal | The first step of the detach: the root hides every window it shows, not only the main window. Qt's quit closes none of them, and the GUI thread pumps no events for the rest of the teardown. `QmlFrontEnd::hideMain()` then hides any top-level window still visible. |
| `hideToTrayRequested()` | signal | Emitted by `requestClose()` when it hides to the tray. |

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
| `_walletModel` | `transactionTableModel` | `RecentTransactions`, for the overview | The overview list is `OverviewTxModel`'s cursor, not the history table; the history model is planned. |
| `_walletModel` | `addressTableModel` | planned address-book models | |
| `_walletModel` | `receiveAddressTableModel` | planned address-book models | |
| `_walletModel` | `unlockWallet(QString)` | planned wallet-operation gate: `answerUnlock(passphrase)` | |
| `_walletModel` | `cancelUnlock()` | planned wallet-operation gate: `cancelUnlock()` | |
| `_walletModel` | `requireUnlock()` | planned wallet-operation gate: `unlockRequested(mode)` | |
| `_walletModel` | `askFeeResult(bool)` | planned send adapter: `confirmFee(bool)` | |
| `_walletModel` | `askFeeDialog(int64_t)` | planned send adapter: `feeConfirmationRequested(fee)` | |
| `_researcherModel` | `magnitude` | `ResearcherSummary.magnitudeText` | |
| `_researcherModel` | `accrual` | `ResearcherSummary.accrualText` | |
| `_researcherModel` | `cpid` | `ResearcherSummary.cpid` | |
| `_researcherModel` | `status` | `ResearcherSummary.statusText` | |
| `_researcherModel` | `researcherMode` | `ResearcherSummary.mode` | An enum, not 0, 1 or 2. |
| `_votingModel` | `currentPollTitle` | `VotingSummary.currentPollTitle` | |
| `_sendCoinsController` | `recipients` | planned send adapter | Typed recipients, amounts in halfords. |
| `_sendCoinsController` | `addRecipient()` | planned send adapter | |
| `_sendCoinsController` | `removeRecipient(int)` | planned send adapter | |
| `_sendCoinsController` | `updateRecipient(int, map)` | planned send adapter | |
| `_sendCoinsController` | `clearRecipients()` | planned send adapter | |
| `_sendCoinsController` | `sendCoins()` | planned send adapter | The result arrives through `finished(id, result)`. |
| `_sendCoinsController` | `coinsSentOrFailed(QString)` | planned send adapter | The result arrives through `finished(id, result)`. |
| `_nativeDialog` | `information()` | none | QML shows its own windows (a core message gets a CoreMessageWindow, section 7); a prompt a later change adds answers through the request, signal and answer shape; once the front end exists the module never shows a blocking dialog (section 5). |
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
- `ResearcherModel` takes the researcher snapshot from the pushed state; its `reload` runs
  the researcher context's reload on a worker.
- `MRCModel` takes the MRC figures from the pushed state and asks for a quote through
  `GuiState::requestMRCQuote`, which is answered later.
- `VotingModel::applyPushedState` calls `VotingManager::latestActivePollTime()` once, when
  polls first become available.

Added by `RecentTransactions` (through `OverviewTxModel`):

- `registerView` and `getRows` at attach.
- `getRows` on a drained `VIEW_OVERVIEW` Reset newer than the seed, which is new to the QML
  build.
- `unregisterView` at `detachWallet`.

`setViewLimit` runs on the serial lane. Under `-multiprocess` each call above is an IPC
round trip on the GUI thread.

## 5. Request, signal, answer

Every prompt a later change adds follows one shape: QML calls a `Q_INVOKABLE` request that
returns at once with a request id, the module emits a signal saying what it needs, QML
answers through a second `Q_INVOKABLE`, and the module emits a completion signal (planned:
`finished(id, result)`) or a failure signal that keeps the request open. The module has no
prompt yet. There is no nested event loop and no blocking connection anywhere in the
module but one: `gridcoinresearch-qml`'s start-up error box in `qml_main.cpp`, shown from
the factory before `GuiMain` opens its log, connects to a daemon or starts the core, as
`GuiMain`'s own start-up error boxes are. The one wait on the GUI thread is
`QmlCallRunner::drain()`, by design: teardown waits there for an in-flight serial call.
`test/lint/lint-qml-module.sh` is a tripwire for the common blocking constructs in the
rest, not a proof.

## 6. Lanes

`QmlCallRunner`'s serial lane (one thread, in order) runs every call not named here. The
pooled lane (the global `QThreadPool`) runs calls whose results may arrive in any order.
Planned, not in the module yet: `runDiagnostics`. `AboutInfo.checkForUpdate()` runs
`checkForLatestUpdate`, and `ClientStatus` reads the scraper snapshot, on the pooled lane.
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
exception from it. A pooled closure may capture `interfaces::Node` but never an adapter or
model pointer.

A pooled call starts at once unless the global pool is saturated; one still queued when the
runner closes or moves to a new generation does not run. A call posted once
`FrontEndDetachGuard` is armed (from `attachModels()` onward) is reaped before `node` is
destroyed, on every exit path. A call posted earlier (at `construct()` or during the
`isCoreReady()` wait) is not reaped before `node` is destroyed on a throw between
`makeNode()` and the guard. It was posted before `node` existed, so it cannot hold it.

Serial closures. A serial closure captures `interfaces::` references taken at post time (`Node&` from `ClientModel::node()`, `Wallet&` from `WalletModel::wallet()`, `WalletTxSource&` from `WalletModel::txSource()`, and the `VotingManager&` that `VotingSummary` received at `attach()` from `ModelBundle::voting_manager`), never an adapter or model pointer; it also captures the result holder its `deliver` reads. It calls no model method: the models' getters read the state the core pushes, which is GUI thread only, so an adapter reads that state in its `deliver`. A pooled closure captures `interfaces::` references and the result holder its `deliver` reads (a `std::shared_ptr` to a plain value struct), never an adapter or model pointer. The `deliver` function runs on the GUI thread and may use the adapter, which the provider owns past the runner.

The one call on the serial lane that stands in for a model method:

- `VotingManager::currentPollTitle()`, called by `VotingSummary` in place of `VotingModel::getCurrentPollTitle`, which also reads the model's availability; the closure cuts the title to 80 characters and maps '_' to ' ', as that method does, and stores nothing. The availability is read on the GUI thread before the read is posted and again at its delivery.

Coalescing. Each adapter has at most one read of a kind in flight; a trigger that arrives meanwhile is remembered, and the read's delivery posts it again once. This holds for the scraper snapshot on the pooled lane, for the status, poll-title and limit reads on the serial lane, and for `AboutInfo.refreshUpdateCheck()`'s node read. A read's in-flight state is cleared only by its delivery, or by a new attach, whose earlier reads never deliver.

The update check. `AboutInfo.checkForUpdate()` runs `checkForLatestUpdate` on the pooled lane. When it returns no version, the same closure re-reads the node's `disableupdatecheck` setting, so a setting changed at run time is reported as the configuration reason, not as a network failure. Each About open calls `AboutInfo.refreshUpdateCheck()`, which re-reads this process's `-disableupdatecheck` at once and the node's setting on the serial lane. A new attach clears a check left pending by an earlier attach, whose result is never delivered: `updateCheckRunning` turns false with `updateCheckRunningChanged`, and no `updateCheckFinished` carries the earlier id.

Constraints on later steps. No caller may call `QmlCallRunner::bumpGeneration` between `attachModels` and `detachModels`: a bump drops the deliveries of reads in flight, and an adapter whose delivery was dropped keeps its read in flight for the rest of the session. No step may block the serial thread waiting for a user answer: a prompt happens between serial calls.

## 7. Core messages

A core message raised in the GUI process while the main window exists reaches
`Shell.coreMessage` queued, from whatever thread raised it, and that thread never waits for
the QML front end. Under `-multiprocess`, messages raised in the daemon stay in the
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
  status footer (`StatusFooter.qml`), the About window (`AboutWindow.qml`) and the new
  `BuildMismatchBanner.qml` and `VersionInfoWindow.qml` bind `Gridcoin.Qml` or no context
  property at all. Some of the other carried files still bind the context properties of the
  branch they came from, and the rest bind none. `test/lint/lint-qml-module.sh` holds the
  list of files that may (`EditAddressDialog.qml`, `ReceiveView.qml`, `SendView.qml` and
  `UnlockDialog.qml`); a file is removed from it when it binds to `Gridcoin.Qml` names, a
  listed file that binds none fails the lint, and the list is to be empty before the QML
  front end becomes the default.
- Window state: Qt 6.7 and later defer a QML assignment to `visible` or `visibility` on a
  window whose QObject parent is the root `Item`, which is in no window itself; a declared
  `visible: true` and such an initial property are deferred alike. So the root drives its
  windows only through the `QWindow` methods: `show()`, `showNormal()`, `showMinimized()`,
  `showMaximized()`, `setVisible()` and `hide()`. `test/lint/lint-qml-module.sh` fails when
  `WindowManager.qml` assigns to a `.visible` or `.visibility` property, as in
  `mainWindow.visible = true`; it does not see a declared `visible: true` or an initial
  `visible` or `visibility` given to `createObject`, so those are left to review. A later
  change that writes a window's state from another file follows the same rule.
- Qt versions: the carried tree loads on Qt 6.4 or later with the Qt5Compat
  GraphicalEffects module (section 1). Without it `gridcoinresearch-qml` stops at start with
  a message naming the module (section 1). A root that compiles but cannot be created ends
  the GUI with a "could not start" message box and EXIT_FAILURE, and the GUI log (debug.log,
  or debug_gui.log under `-multiprocess`) holds the QML errors. Three files import the
  module: `ColorizableImage.qml`
  tints the tab menu's icons with its `ColorOverlay`, and `InfoPopup.qml` and
  `MMPControls/GroupBox.qml` draw their shadows with `DropShadow`. Under Qt Quick's software
  adaptation the tinted icons and the shadows draw nothing.
- The translation scan skips the carried tree for now.
