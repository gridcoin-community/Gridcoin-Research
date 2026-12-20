# Wallet salvage and recovery

This page says what the node does with a wallet file that is damaged, and what each of its
messages means. A damaged wallet file is expected input: the node recovers what it can, says
what it could not, and stops for damage only when it can recover no key at all.

The first thing to do with a wallet file that gives trouble is to keep a copy of it as it is.
Nothing below needs that copy, but nothing below can be undone without it either.

## When the node recovers a wallet file

At every start the node checks `wallet.dat` before it loads it.

- **A file moved from another data directory.** A wallet file copied from a node that was running,
  or that was not shut down cleanly, carries the log sequence numbers of that node's database
  environment, and the log files that go with it stay behind. The node copies it aside as
  `wallet.<time>.lsn.bak`, resets the numbers and checks it again. A sound file then loads with
  every record it has. What the running node had written only to its log when the file was
  copied is not in the file: the changes since its last flush, which comes two seconds after
  the wallet's last change while no database is in use. The rescan finds the transactions again.
  A copy that stopped part way, and so ends inside a page, is filled out with zeros to a whole
  page before the reset, since the reset takes only whole pages. The part of the page that is
  there can hold whole records, and this keeps them for the salvage. The copy aside is the file
  as it was.
- **A file that does not pass the check.** The node salvages it at the start and warns that the
  file was corrupt and its data salvaged.
- **`-salvagewallet`.** Salvages the file at the start on request, also when it passes the check.

## What a salvage does

A salvage reads the wallet file where it is and changes nothing in it. It writes what it can read
to a new file of its own, record by record. A record that cannot be written to the new file, as on
a full disk, stops the salvage. Only when every record is written and the new file holds a key is
the file as it was renamed `wallet.<time>.bak` and the new file given the name `wallet.dat`. A
salvage that keeps no key, or that a write stopped, renames nothing: the new file is removed, the
file keeps its name, and the start stops. On a full disk, or after a stop in the middle of a
salvage, the new file `wallet.dat.salvage` can stay behind with part of the records in it. The
wallet never loads it, and the next salvage removes it.

The salvage reads the records the database holds first. For a file that does not pass the check,
an aggressive salvage then reads every page as it lies, which finds what was on a damaged page,
and also returns records the database had deleted. A record the database holds wins over a copy
of it from the aggressive salvage, and the transactions and accounts are taken only as the
database holds them.

Every record type has one of three classes:

| Class | Records | What the salvage does |
|---|---|---|
| Kept | keys, the master key record, the HD chain, the seed phrase record, key data of every key but a lost one that the key pool had not handed out, redeem scripts, address labels, the wallet version, the wallet id | Written back if it reads and passes its checks |
| Kept as the database holds them | transactions, accounts and account entries, the order counter, the acknowledgements of lost keys | Written back only from the records the database holds, never from the aggressive salvage; the order counter follows every kept transaction |
| Made again | the default key, the key pool, the best block records, the client version, the backup time, attributes | Left out; the node makes them again |

The best block records are left out on purpose: without them the start scans the chain from the
wallet's first key, finds every confirmed transaction again and brings the kept ones up to date.

Whether the wallet is plain or encrypted, the key records the database holds decide, and only
those that pass the checks. A master key record that is whole makes it encrypted, and a plain key
or seed phrase record beside it is from before the encryption. Without one, plain keys make it
plain, and an encrypted key, master key or seed phrase record beside them is left out. Encrypted
keys alone make it encrypted, without its master key record, and a copy of that record that the
aggressive salvage found can stand in for it. Where the database gave no key record at all, the
records of the aggressive salvage decide in the same order. The load decides the same way. The
records left out stay in `wallet.<time>.bak`.

Every kept record is under a record key that ends where the wallet stops reading it: the records
of a key under its public key, a master key record under its id, the HD chain under its name
alone. A record under such a key and more bytes is left out, since the load would read it as the
record it names. An encrypted key must hold 48 bytes, what a key's 32 encrypt to. A master key
record must be of a method the wallet knows, of one round or more, with the salt size every wallet
writes and a master key of 48 bytes. A seed phrase record must hold a phrase of 33 bytes, or 48
encrypted. The key data of a key is kept even where the key's own record is lost: the key data of
a key made from an HD seed names the seed and the key's place under it, from which the key is
made again, and the key data of any key lets the wallet name a key it lost (see below). The key
data of a lost key that the key pool had not handed out goes: nothing was paid to it.

The debug log has a count by record type, and names every key whose record holds another key's
data, every record left out, every key the salvage could not keep, and a seed of the HD chain that
the salvage could not keep.

## Keys the wallet cannot use

A key whose record does not open with the passphrase, or whose record cannot be read, costs that
key and not the wallet.

- **Set aside.** The wallet does not use the key and does not count what was paid to it. Its
  record stays in the file. `getwalletinfo` lists its address under `keys_set_aside`, a dump
  names it, and a standing warning says that keys are set aside. A default key that names it is
  replaced, and the key pool passes over it.
- **Made again from the HD seed.** Every HD key derives from its seed. When the keys are open and
  may be made (at the start for an unencrypted wallet, at a full unlock for an encrypted one), the
  wallet makes again from each seed it holds the keys that are set aside, and the children of the
  seed that the file lost, and replaces their records. A key made again may have been paid while
  the wallet did not hold it, so the wallet erases its record of the last block it saw before it
  writes the first such key. At the start of an unencrypted wallet, that start scans the chain.
  At an unlock, the wallet keeps the record erased while it runs, and asks with a standing warning
  to be restarted; the next start scans the chain. A staking-only unlock makes no keys; the next
  full unlock does it, or the next operation that carries the passphrase and makes a new key.
- **The seed itself.** A seed whose own record is lost or does not open is made again from the
  seed phrase record, when the phrase was made without a password of its own. Otherwise the
  wallet gets a new seed and says so: new addresses come from the new seed, and are not covered
  by the seed phrase. `restoreseedphrase` makes the phrase's seed the wallet's seed again.
- **The HD chain.** The record that names the wallet's seed and counts its children. A wallet that
  has lost it, or cannot read it, loads its keys but is no longer HD: the keys it makes from then
  on are random, not made from the seed, and no backup of the seed or of its seed phrase holds
  them. A standing warning says so. It goes when `upgradewallet` gives the wallet a new seed.
- **Keys no seed covers.** An imported key, or a key from before the wallet was HD, cannot be made
  again. Importing its secret with `importprivkey` replaces its record, and the key is back.
- **A key the wallet holds.** A key can be set aside although the wallet holds it: its record
  loaded, and another record of it could not be read, such as an encrypted record in an
  unencrypted wallet. When the keys are open and may be made, the wallet writes the key's record
  again from the key it holds, which erases the other record, and the key is set aside no more.
  The wallet held the key all along, so no scan of the chain is needed.
- **Lost.** A key the wallet knows of and holds no record of that it can use: its record was on a
  page that could not be read, or the salvage could not keep it. The wallet knows of a key by a key
  data record of its file. A salvage keeps the key data of every key it could not keep, and writes
  key data for one that only the default key or an account names, as the database holds them, so
  that the wallet goes on naming it. A start that finds a default key it does not hold writes key
  data for it before another key takes its place. A key that the key pool had not handed out is not
  named: nothing was paid to it. What the wallet cannot make again from a seed it holds,
  `getwalletinfo` lists under `keys_lost` and the debug log names. A standing warning says that
  keys are lost while there are any, from the start of an unencrypted wallet and from a full unlock
  of an encrypted one; the start that salvaged the file says it on the console and the screen as
  well. A key that comes back, by `importprivkey` or from its seed, leaves the list; the warning
  stays until the next start. An HD seed is not listed: a lost seed has a warning of its own, and
  nothing is paid to it.
- **Acknowledged.** `acknowledgelostkeys` records that the user knows of lost keys: every one, or
  those whose addresses it is given. `getwalletinfo` then lists them under `keys_lost_acknowledged`,
  and the standing warning leaves them out; it goes once no lost key is left unacknowledged. The
  user judges what the loss cost by the balance, which is complete only once the keys that the HD
  seeds cover are made again and the chain is scanned. So the acknowledgement is refused on an
  encrypted wallet until the keys are made again in the session, at a full unlock or where a key
  is made with the passphrase sent with a request (the passphrase sent with the acknowledgement
  alone makes no key again), while the node is not in sync, while the wallet file has no record of
  a finished scan, and after keys were made again until the next start has scanned for them. The
  record of an acknowledgement survives a salvage as the database holds it, and goes when its key
  comes back; a load drops one whose key the wallet holds.
- **Encrypting.** `encryptwallet` refuses while key records cannot be read: the encryption
  encrypts the keys the wallet holds, and would leave those records in the file unencrypted.
  Salvage the wallet or restore it from a backup first.

## When the node stops

The node stops at the start, before the wallet is used and before the rescan, only when it can
use no key at all:

- the file cannot be read and a salvage recovers no key from it,
- a salvage cannot write what it read to its new file, as on a full disk,
- the file has key records and none of them can be read, or
- the file has a master key record and no key that loads: no passphrase could unlock it.

The message names the file. Restore the wallet from a backup, or start with `-salvagewallet` to
recover what can be read from it. The file is not removed. A start after that says the same
instead of making a new, empty wallet. The start also stops, with its own message, for a wallet
file that a newer client wrote, and for a load error or an exception it cannot place.

## Messages

| Message | Meaning | What to do |
|---|---|---|
| `wallet.dat corrupt, data salvaged!` | The file did not pass the check and was salvaged at the start | Check the balance after the rescan. The file as it was is `wallet.<time>.bak` |
| `wallet.dat cannot be read, and no key could be recovered from it. It is not removed.` | Neither the file nor a salvage of it gave a key, or the salvage could not write what it read | Where the debug log says `because the records could not be written`, the file is as it was, and a warning before that line gives the error, such as a full disk: remedy it and start again. Otherwise restore from a backup, or move the file away to start a new wallet |
| `wallet.dat is damaged and cannot be loaded.` | The file has key records and none can be read, or a master key record and no key that loads | Start with `-salvagewallet`, or restore from a backup |
| `Some key records of wallet.dat cannot be read.` | The load set some keys aside; the others loaded | `getwalletinfo` lists them. An HD key is made again from its seed |
| `Some wallet keys do not open with the passphrase and are set aside.` | The unlock set some keys aside; the others opened | As above |
| `Keys were made again from the HD seed. Restart the wallet: ...` | An unlock made keys again that may have been paid while the wallet did not hold them | Restart the wallet. The next start scans the chain, and the balance is complete after it |
| `Some wallet keys are lost: the wallet file holds no record of them that it can use.` | The wallet knows of keys whose records are gone and that no seed it holds makes again | `getwalletinfo` lists them under `keys_lost`. Import each from a backup, or from the file as it was before a salvage, with `importprivkey`. Once a rescan has rebuilt the balance, `acknowledgelostkeys` stops the warning for those that stay lost |
| `The wallet does not hold its HD seed ... and has a new one.` | The seed was lost and could not be made again | Keep the seed phrase; run `restoreseedphrase` to use its seed again |
| `wallet.dat holds encrypted keys and no master key record, so no passphrase can open them.` | The record that the passphrase opens is lost | Restore from a backup. Every unlock says the same |
| `wallet.dat holds keys made from an HD seed, but its HD chain record is missing or cannot be read.` | The record that names the seed is lost; the keys loaded, and new keys are random | Back up the wallet file after new keys are made |

## For developers

- The class of every record type is the table `SALVAGE_RECORD_CLASSES` in
  `src/wallet/walletdb.cpp`. `test/lint/lint-wallet-record-types.py` fails when the wallet
  database code uses a record type that has no row, so a new record type gets its class on
  purpose.
- On regtest, the hidden `-diskwallet` keeps the wallet on disk in the real database environment,
  and the regtest-only RPC `walletrecord` lists, writes and erases raw records of the wallet file.
  See [regtest.md](regtest.md). The functional tests `wallet_salvage_hd.py`,
  `wallet_salvage_legacy.py`, `wallet_salvage_hybrid.py`, `wallet_salvage_records.py`,
  `wallet_salvage_file.py` and `wallet_rescan_no_bookmark.py` build damaged wallets with them.
