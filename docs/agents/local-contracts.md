## Local Contracts

- Wire contract: `docs/push-contract.md`, plus the Android contract it extends. Both transports
  carry the same RFC 8291 `aes128gcm` payload; no plaintext push path exists. The server side is
  KyIdentity `feat/linux-authenticator`.
- Registration sends `platform: "linux"` and no attestation; the device is graded `none`.
- QR pairing uses KyAuth pairing proof v1 (`docs/push-contract.md`): the body carries `userId`
  and never `pairingToken`/`pinCode`; `KyIdentity-Pairing-Proof` is an HMAC keyed by
  HMAC-SHA256(token, "kyidentity-pair-key/1") (never SHA-256(token), the server's stored hash)
  over the exact body bytes, and a 2xx reply is saved only after its header verifies over the
  exact reply bytes (`pairingReplyVerified`). Requires a KyIdentity release with pairing proof;
  older servers refuse the pairing. PIN pairing is unchanged.
- Qt 5.15 is the floor (UT's only stable Qt). Code must build unchanged on Qt 6. OpenSSL >= 3.0.
- `Controller::request` owns application TLS policy before dispatch: actual QtNetwork
  OpenSSL >=3 backend, TLS >=1.2, peer verification and fixed
  `CipherString=DEFAULT@SECLEVEL=2`. `src/core/crypto.cpp` additionally enforces literal
  certificate sizes. Startup materializes OS CAs; requests filter anchors with no
  fallback or on-demand roots, force HTTP/1.1/full handshakes and check peer chains
  in the pre-data `encrypted` signal. Pool only checked connections in `m_net`.
  Keep CA/name/time validation and manual redirects. Leave key-exchange groups at
  OpenSSL defaults so >=3.5 can negotiate X25519MLKEM768 with classical fallback;
  older Ubuntu Touch runtimes remain supported without a PQ claim.
- KyAuth does not pin KyIdentity's certificate (owner, 2026-11-16, after a request-by-request
  audit; `docs/ASSURANCE-CASE.md`, Trust boundaries 1). MFA answers and push-token updates are
  device-signed and bound, so they hold without one. A new request that changes server state must
  carry a device-key signature over a domain-separated message binding origin and device; a reply
  field must never grant anything on its own. PIN pairing stays trust on first use (Residual risk).
  Refuse unavailable backends with an error while retaining offline TOTP. See
  `SECURITY.md` for profile precedence and external-push scope.
- `src/core` depends on QtCore and OpenSSL only and holds every protocol and crypto rule;
  `src/app` is glue. Server-supplied text is rendered as `Text.PlainText`.
- Secrets live in one scrypt (N=2^17, r=8, p=1) + AES-256-GCM file, `vault.json`, in the
  data dir (KyAuth: `~/.local/share/kyauth`, or `kyauth.busnes` on UT; Krotri Auth: its own). `state.json` holds only the
  non-secret failure counter and push tokens. There is no hardware keystore: the passcode is
  the only protection against someone with the files, so the minimum is 6 characters.
- TOTP imports and code generation require at least 10 decoded secret bytes (80 bits) for
  every HMAC algorithm; the issuer chooses the length (owner decision, Nov 2026). Rows
  under 16 bytes work and carry a "Short key" warning. Keep `TotpEntry::fromJson`
  structural: older records under 80 bits must remain readable, visible and unchanged.
  Show provider re-enrolment guidance for them instead of a code/copy countdown; refuse
  copying without altering the clipboard. Removal remains an explicit user choice. No
  vault-format migration or secret padding. The Add sheet takes an `otpauth://` link or a
  typed Base32 setup key with a name (`Controller::addKey`).
- Wrong passcodes: delays 0/5/30/300 s; the 5th consecutive failure erases local data.
  Unlock derives the key first (`Vault::derive`, worker thread), then counts and saves the
  attempt, then checks the GCM tag (`Vault::unseal`). An attempt the disk did not confirm, a
  failed key derivation (scrypt out of memory), or a vault file that `Vault::readable`
  refuses (open, format, version, KDF header: power-of-two N below 2^(16r)) checked nothing, so it is
  uncounted and never erases; an unreadable file makes the lock page offer a confirmed
  "Erase <brand name> and start over". The lock page shows the tries left once one has failed.
  A failure time in the future (the clock went back) is moved to now. Creating a
  passcode saves zero failures before the vault is written. The right passcode opens the vault only when the reset is
  on the disk for certain (`Yes`, not `Unsure`).
- The app locks whenever it leaves the foreground. `lock()` bumps an epoch; a key derivation
  that finishes in an older epoch never opens the vault. An unanswered push request is
  requeued, still encrypted, and re-checked on the next unlock. A challenge ID the server
  has answered is never shown again until it expires, and its queued copy is dropped; 429,
  5xx and no response leave it answerable. The locked queue holds 8
  pushes and drops the oldest.
- Approve/deny carry the challenge ID the screen showed; the controller refuses any other,
  and the QML clears a typed number when the shown request changes.
- One process owns the data directory (`ky::Owner`, `src/core/disk.h`, taken in `main()` before anything is read).
  It holds two files with the kernel's lock: `kyauth.lock`, for released versions, and `owner.lock`, which they do
  not know. Released versions use `QLockFile`. It respects the kernel's lock on its file even when the file looks
  stale, but as it quits it deletes the file by name, whoever holds it by then. When a lock file or the folder is no longer
  the one that was locked, `Owner::holds` is false for good (`Owner::Lost`): the vault closes, the state is `blocked`, and
  only a new start works again. Never lock the new file and go on: another copy may have worked in between.
  The folder itself is opened with `O_NOFOLLOW` and made with `makeFolder`, never `QDir::mkpath`: a link could lead to
  the other app's data. Folders above it that already exist may be links, as on some systems.
  A lock file is created with `O_EXCL` and never written, cut or deleted: it can be another name of any file. One
  that is there is used only if, on the open and locked descriptor, it is a regular file of this user with one name
  and holds what a lock file holds (nothing, or `QLockFile`'s form for `kyauth.lock`).
  Any lock that fails refuses, and the window says why (state `blocked`). Lock files, never the folder: Ubuntu
  Touch's AppArmor rules allow no lock on the folder itself.
- **This app deletes, cuts and replaces only what it made.** Anything else in its way stays and is named to the
  person (`Result::InTheWay`). Never decide by a file's name ending. A half-written file has one name,
  `unfinishedName`, that no person and no other program makes; use it for every new one.
- Every write goes through `writeFile` and is in the end `Yes`, `Unsure` (in place, but the disk did
  not confirm it), or refused with nothing changed. Never call `Unsure` saved without saying so, and never undo it in memory. Just before the
  file is put in place it checks the owner, and that the file there is a regular one of this user that still holds
  what was read. A new file is put in place with `RENAME_NOREPLACE` (or `link`). A link is not followed or replaced.
  A released version writes without asking for the lock while it is open, so a file that is replaced changes places with
  the new one (`RENAME_EXCHANGE`) and is compared again afterwards. Another content goes back (`Changed`), or gets a
  name of its own, `<file>.other-copy`, that the person is told (`Beside`). Where the
  file system cannot do this, the old file is taken away to `takenName`, compared there, and the new one put in place only
  if the name is still free. A process that ends in between leaves it there: `finishTaken` puts it back at the start, before
  anything looks for the file. Never use a plain rename onto a file. If the file has another hard link, that name keeps the old content.
- `readFile` has a limit, `kVaultLimit` and `kStateLimit`; nothing larger is read, touched or written.
- A vault change goes through `saveVault(before)`, which restores the in-memory data if nothing was written.
  `keepJson` keeps the bytes of everything a change leaves alone. `src/core/form.cpp` holds the whole form of the vault, the file around it and `state.json`.
  A vault with a member more, one less or one of another type, at any depth, is read-only, and so is every server
  request that would need a change here. A new member goes into that form in the same change. An unknown member of
  `state.json` makes the vault read-only too, but the count of wrong passcodes is still written, with that member
  kept. A `state.json` that cannot be read as one refuses every unlock. A vault that is a link is read-only.
- An erase removes only the entry `vault.json` in our folder, a link or this user's regular file, then our own
  half-written file and `state.json`. What a link leads to, another name of the file, and files in the folder that are
  named after the vault or have its format stay, and the person is told so. The vault goes first; if that fails, the count
  of wrong passcodes stays. `removeVault` takes the entry to `takenName` first and deletes it only if it is the vault that
  was judged (`SameVault`). Another one goes back, stays (`Changed`), and the person is told. An opened vault with nothing readable inside stays locked.
- `tests/test_chains.cpp` stops every chain at every disk step. A new chain, or a new disk call in
  `src/core/disk.cpp`, gets a row there or a `--wrap` in `CMakeLists.txt`.
- `accounts()` leaves out entries this version cannot read; `unreadableAccounts` counts them, the vault page
  says so, and they stay in the file as they are.
- No answer (or 5xx, or an unreadable 2xx) is not "not sent". A push answer may have counted, a pairing may
  exist, and the server may already know a new push address: say so, or send again. An approval that may
  have counted is not forgotten when a later denial is refused.
- `unpair()` asks the server first and keeps the pairing until it says yes (`docs/push-contract.md`, Ending a
  pairing). `forgetPairing()` is the person's own choice after that, with its warning.
- Notifications are fixed text, since they can show on the lock screen (`tests/test_two_apps.cpp`).
- The UnifiedPush connector accepts calls only with its token and only from the current owner
  of the chosen distributor's bus name.
- Brand (`KY_BRAND`, `cmake/brand.cmake`): `ky` (default) or `krotri`, chosen at configure time.
  Names, legal links, operator line and default pair come from
  `packaging/brand/<brand>/brand-build.json` (ky-ui's `scripts/brand.mjs` output, never edited);
  the Krotri icons beside it are rendered from its `icon.svg` (the click icon is full-bleed), the Ky ones are KyAuth's. Never hard-code a brand name in QML or C++.
  Signed-out pages, connect and settings end with `LegalFooter`; the Ky build has no legal links. No
  page asks for a server address: the pairing code carries it.
- Two apps (owner, 2026-12-22): people who have the app keep KyAuth, so everything published now is the
  Ky build under the IDs it always had. Krotri Auth is another app: own ID, click name, executable,
  D-Bus and push names, data and config folders. All of them derive from `packaging/app-id.json` in
  `cmake/brand.cmake`; never write an ID anywhere else. Krotri Auth never reads, moves or imports
  KyAuth's data. Its ID is `com.krotri.auth` (owner, 2026-12-23), click `auth.krotri`, permanent from its first release.
  `scripts/check-channel.py` keeps anything but KyAuth out of KyAuth's channel (CI and release). It reads the
  finished file: IDs, names, every permission, and `KY-APP-IDENTITY{…}` (`src/app/main.cpp`) from exactly the file that
  the launcher, the bus service and the metadata start. That must be an ELF program, and the mark in any other file
  is a fault.
  What a package exports must be exactly the launcher, bus service, shop entry and icons this source makes, byte for
  byte and without links. A new exported file needs a line in the check. The app list that `flatpak build-update-repo`
  makes (`appstream`, `appstream2`) may hold only KyAuth's entry, as our metainfo gives it, and the icons inside the app;
  a new kind of element in the metainfo may need a change in `shop_entry`.
  A new permission needs a change in the manifest only. It also refuses
  to pass Krotri Auth for publishing until it has an address and a signing key;
  `tests/test_two_apps.cpp` starts the built app beside an old KyAuth. `tests/data/kyauth-0.5.0` was
  written by v0.5.0 and stays as it is: every later KyAuth must open it.
- Servers (owner, 2026-12-22): both brands pair with any valid https server; the Krotri build must
  not refuse self-hosted Ky servers. Its connect page offers Krotri Account first, then a self-hosted
  Ky server, which only changes the instructions. `askToPair` shows the code's own origin
  (`Controller::readPairing`, ASCII host; `shownOrigin` shortens a long one from the start, never the
  end) and account, and `pair()` runs only once confirmed. A second code does not replace an open
  question. Call a server Krotri Account only when its host ends in `.krotri.app`; otherwise name its
  origin.
- The account is the user ID. It is what the question shows, what is stored, and what the server's
  reply must name (`parseRegistration`). The username is only the code's word: show it through
  `displayName` and call it not verified, because no server reply carries it.
- No compiled screens on disk: `main()` turns off Qt's QML disk cache before the first engine. Qt matches
  cached screens by file date, and all dates in a Flatpak are the same, so an update could show old ones.
- Look (`src/app/theme.cpp`, ky-ui 0.22.0): six light/dark pairs per brand (Heather for krotri or
  Busnes for ky, then Matter, Keystone, Forest, Damson, Nord), the brand's own by default, plus
  System (default), Light or Dark. The choice lives in `theme.ini` in the config dir, never in
  `vault.json` or `state.json`, and survives an erase. `Theme` reads and writes
  it itself: `QSettings` would follow a link and delete any old file at its lock's name. A stored half becomes its pair with that half
  forced; the other brand's own pair or half becomes this one's and keeps its mode; anything retired
  (Ocean, Ky) or unknown becomes the default following the system. System dark comes from Qt >= 6.5,
  else the XDG portal's `color-scheme` (async, colour only), or Lomiri's `theme.ini` on Ubuntu Touch. Danger,
  warning and success are never the accent and always show a dot and a word; `tests/test_theme.cpp`
  ports ky-ui's `check-status-colours.mjs` gate. Copy new values from ky-ui, do not invent them.
- Phones only (owner, 2026-12-22): no desktop layout, window size or shortcuts, and no desktop claim
  in docs or metadata. `win.sideways` moves the tabs to the left edge on a phone on its side; that is
  the only other layout. Pages use `Scrolling` and dialogs use `Sheet`: both scroll when short and
  reveal the focused item, which keeps a field above an on-screen keyboard. Every control is at least
  44 px, reachable by Tab, shows `FocusRing` and answers Enter. Do not declare properties where a
  `Card`, `Scrolling` or `Sheet` is used: Qt 5.15 then drops its layout.
- Type and shell: the suite face Space Grotesk (`fonts/Space_Grotesk`, OFL) is compiled into
  `qml.qrc` and registered by `ky::theme::loadBundledFonts()` before QML loads, as KyPost for
  Linux does; every package installs `SpaceGrotesk-OFL.txt`. QML follows the suite shell rules:
  icon-plus-label tabs on the page surface with an accent-soft pill on the current one, ink (never
  accent) text on accent-soft, codes in ink with the accent only on the countdown bar, sentence-case
  labels, nothing under the brand, destructive actions in danger. Sub-pages go back through an
  outline chevron-left icon button named "Back" in the title row; the licence reflows its 80-column
  file breaks within paragraphs.
- `docs/ASSURANCE-CASE.md` cites code paths for each security claim; a change that moves a trust
  boundary or a cited path updates it in the same PR. `docs/VERIFYING-RELEASES.md` describes the
  signed Flatpak repository and stays marked untested until a release is published and checked.
  The coding standard and its enforcing checks are in `CONTRIBUTING.md`.
