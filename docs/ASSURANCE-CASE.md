# Assurance case

[Product overview](../README.md) · [Push contract](push-contract.md) · [Verifying releases](VERIFYING-RELEASES.md)

This is the argument that KyAuth for Linux phones meets its security requirements: what it
protects, from whom, where the trust boundaries are, and why the design and the code hold at
each one. The contracts live in [AGENTS.md](../AGENTS.md) and the
[README's security model](../README.md#security-model). Paths are relative to the repository
root.

## What KyAuth must protect

KyAuth holds TOTP secrets and a device signing key that KyIdentity trusts to approve
sign-ins. Its security requirements:

1. **Only the passcode holder can read the secrets or approve a sign-in.** Everything secret
   sits in one encrypted file, opened only by the passcode.
2. **A sign-in is approved only on purpose.** The user types the two digits the sign-in
   screen shows, for the request on screen, before it expires.
3. **Answers go only to the paired server, over HTTPS.**
4. **The push path learns nothing and cannot inject requests.** Pushes are end-to-end
   encrypted to keys only this phone holds; no plaintext push path exists.
5. **Guessing the passcode on the phone is bounded.** Delays, then erasure after five
   failures.

## Threat model

| Attacker | Can | Wants |
|---|---|---|
| Network attacker | Read and alter traffic; possibly hold a certificate this machine trusts for the KyIdentity host | Steal tokens, forge answers, pair with a fake server |
| Push service, distributor, Ubuntu Push | See and replay push traffic | Learn who signs in where, inject a request |
| Malicious QR code or pairing link | Put any server and registration URL in front of the user | Send the pairing or answers elsewhere |
| Another process on the D-Bus session bus | Call KyAuth's UnifiedPush connector | Inject or unregister pushes |
| Someone holding the phone | Open the app, guess passcodes | Read codes, approve a sign-in |
| Someone with a copy of `vault.json` | Guess passcodes offline | Recover the secrets |

Out of scope: an attacker who runs code as the user on the phone, and a compromised OS.
Linux phones have no hardware keystore, so offline guessing against a copied file is bounded
only by scrypt and the passcode's strength. The README says so and asks for a passphrase.

## Trust boundaries

1. **Phone → KyIdentity.** Every request is refused unless the URL is HTTPS. Redirects are
   not followed, requests time out after 10 s of silence or 30 s in total, and a reply over
   64 KiB is aborted while it arrives and reported as no response
   (`Controller::request`, `src/app/controller.cpp`). Before dispatch, that shared path
   requires QtNetwork's actual OpenSSL >=3 backend and sets TLS >=1.2, `VerifyPeer`
   and `CipherString=DEFAULT@SECLEVEL=2`. OpenSSL enforces signature/exchange strength;
   `tlsCertificateKeyAllowed` (`src/core/crypto.cpp`) enforces literal certificate
   floors, including RSA-2047 that newer OpenSSL strength estimates round up.
   Startup materializes the platform trust source (`src/app/main.cpp`); requests
   filter weak anchors and disable on-demand roots, with no empty-list fallback.
   HTTP/1.1 and full handshakes let the documented pre-data `encrypted` signal reject
   weak peer-chain keys before HTTP bytes. The dedicated manager only pools checked
   connections. Qt retains CA/name/time checks.
   This fixed profile replaces inherited cipher/security-level settings, including
   stricter levels. An unavailable backend refuses requests with a readable error
   while local codes remain usable. A pairing's registration URL must have
   the same origin as its server (`parsePairing`, `src/core/protocol.cpp`).

   **No certificate pin, by decision.** The attacker it would stop holds a certificate this
   machine trusts for the KyIdentity host (mis-issued, or obtained by hijacking DNS or domain
   validation) and sits on its path. What that attacker gets, request by request:

   | Request | Device-signed | Attacker gains |
   |---|---|---|
   | QR pairing (`register`) | No, but HMAC-bound to the QR token both ways: the token never crosses the wire, the request proof covers origin and exact body, the reply proof covers origin, request hash and exact reply (`pairingProof`, `pairingReplyVerified`, `src/core/protocol.cpp`) | Block pairing. Nothing saved from an unproven reply |
   | PIN pairing (`register`) | No: it enrols the key | Its own key enrolled, or the PIN spent; forged `deviceId`. A reply for another `userId` is refused. Trust on first use |
   | MFA answer (`/api/mfa/push/respond`) | Yes: origin, user, device, challenge, purpose, expiry, decision, digits | Block or delay an answer, show a false result. Never an approval |
   | Unpairing (`revoke`) | Yes: origin, device, time | Block it, or claim the phone was removed or is still needed. Without a yes the pairing stays until the user removes it. Never another device's removal |
   | Push-token update (`push-token`) | Yes: origin, device, time, transport, token hash, keys | Stop pushes. The push endpoint and RFC 8291 keys it carries |

   With the push endpoint and keys, a forged sealed request can be delivered: it can show attacker
   text but cannot change what is signed, so an approval still needs a real challenge, its purpose
   and expiry.
2. **Push transport → phone.** The body is RFC 8291 `aes128gcm`, decrypted with this
   pairing's keys (`webPushDecrypt`, `src/core/crypto.cpp`). A body that does not decrypt is
   dropped (`Controller::handlePushBody`).
3. **D-Bus → UnifiedPush connector.** Calls must carry KyAuth's token and come from the
   current owner of the chosen distributor's bus name (`src/app/unifiedpush.cpp`).
4. **App → its files.** `vault.json` is scrypt plus AES-256-GCM, written atomically with mode
   0600 (`src/core/vault.cpp`, `writeFile` in `src/core/disk.cpp`). One process owns the data directory
   (`ky::Owner`, taken in `src/app/main.cpp` before anything is read), also beside a released version. It stops for good
   when the lock files or the folder are replaced. A data folder that is a link is refused.
5. **Flatpak sandbox.** The app gets Wayland or X11, the network, and two D-Bus names: the
   UnifiedPush distributors and notifications. No filesystem access is granted
   (`packaging/flatpak/app.busnes.kyauth.yaml`). Krotri Auth is a separate app with its own ID, folders
   and push registration; neither reads the other's data (`tests/test_two_apps.cpp`).

## Secure design principles applied

- **Least privilege.** The Flatpak asks for no filesystem access. `src/core` depends only on
  QtCore and OpenSSL and holds every protocol and crypto rule. `src/app` is glue.
- **Fail-safe defaults.** A failure count that cannot be saved means the passcode is not
  checked, and one that cannot be reset means the vault stays locked. A key derivation that fails checked nothing, so it is not counted. A vault file with out-of-range scrypt parameters is refused rather than run. A
  push that does not decrypt, names another device or account, or expires more than ten
  minutes ahead is dropped.
- **Complete mediation.** Approve and deny carry the challenge ID the screen showed, and the
  controller refuses any other. A key derivation that finishes after the app locked never
  opens the vault (the lock epoch).
- **Economy of mechanism.** Two libraries: Qt and OpenSSL 3. QZXing is added for scanning on
  Ubuntu Touch.
- **Open design.** scrypt (RFC 7914), AES-256-GCM, P-256 ECDSA and ECDH, HMAC-SHA-256 and
  HKDF, RFC 6238 TOTP, RFC 8291 Web Push. All published.
- **Psychological acceptability.** The README states the offline-guessing cost in hours
  for a 6-digit PIN, and that there is no backup.

## Common weaknesses and how they are countered

| Weakness | Counter | Where |
|---|---|---|
| Secrets at rest | AES-256-GCM under a scrypt key (N=2^17, r=8, p=1), random 16-byte salt, fixed associated data, file mode 0600, atomic write | `src/core/vault.cpp`, `src/core/crypto.cpp` (`scrypt`, `aesGcmSeal`) |
| Tampered vault demanding huge work | scrypt parameters bounded on open (N ≤ 2^18 and a power of two, N < 2^(16r), r ≤ 8, p = 1, 16-byte salt) | `readHeader` (`src/core/vault.cpp`), used by `Vault::readable` and `Vault::derive` |
| Passcode guessing on the phone | Delays of 5, 30 and 300 s before the 3rd to 5th tries; the 5th failure erases data; the attempt is saved before it is checked. An attempt the disk did not confirm, a failed key derivation, or a vault file that cannot be read or has an unknown format, is uncounted and never erases | `retryDelaySeconds`, `kWipeAfterFailures` (`src/core/vault.h`), `Vault::readable`, `Vault::derive`, `Vault::unseal`, `Controller::unlock`; `tests/test_vault.cpp`, `tests/test_controller.cpp` |
| A vault lost to another copy, a newer format or a crash | One owner per folder; no write to a vault with a part this version does not know, or to one that no longer holds what was read (see the residual risk); a file that another copy saved in the same moment is put back or kept beside, and is never the one an erase deletes; a copy whose lock file was replaced stops; a new vault never replaces a file; every write checked at each step | `Owner`, `writeFile`, `keepJson`, `Vault::known`, `src/core/form.cpp`; `tests/test_disk.cpp`, `tests/test_chains.cpp`, `tests/test_two_apps.cpp` |
| Somebody else's file at a name this app uses (a link, a hard link, a folder) | A data folder that is a link is not opened; lock files are never written or deleted; a link is never written through; an erase removes only the entry in the app's folder and names what is left; half-written files have a name of their own | `Owner`, `makeFolder`, `writeFile`, `removeVault`, `removePlain`, `Theme::save`; `tests/test_disk.cpp`, `tests/test_controller.cpp` |
| A huge file in place of the vault | More than 16 MB is not read | `readFile`, `kVaultLimit`; `sizes` in `tests/test_controller.cpp` |
| Weak passcodes | At least 6 characters; common and sequential PINs refused | `passcodeProblem` |
| Undersized TOTP keys | Import and generation require 10 decoded bytes (80 bits) for SHA1/SHA256/SHA512; keys under 16 bytes show a "Short key" warning. Storage validation retains older records under 80 bits, while the account screen shows provider re-enrolment guidance and copying is refused without changing the clipboard | `src/core/totp.cpp` (`parseOtpauth`, `totpCode`, `TotpEntry::fromJson`), `Controller::accounts` / `copyCode`, `qml/Main.qml`; `tests/test_totp.cpp`, `tests/test_controller.cpp` |
| Plaintext or forged push | RFC 8291 decryption only; one record; the padding delimiter is checked | `webPushDecrypt` |
| Push for another device, stale or replayed | No field that the contract does not name; device ID, account, type and purpose must match; the expiry must be in the future and at most 10 minutes ahead | `parseChallenge`, `src/core/protocol.cpp` |
| Answer redirection | HTTPS required on every request; registration URL same-origin; redirects not followed | `Controller::request`, `parsePairing` |
| Weak TLS keys, certificates or exchange parameters | OpenSSL >=3 runtime, TLS >=1.2 and level 2 before dispatch; literal certificate floors (RSA/DH >=2048, EC >=224), filtered explicit anchors, pre-data peer-chain check, CA/name/time checks | `tlsCertificateKeyAllowed`, `Controller::request`, `src/app/main.cpp`; real TLS connections in `tests/test_tls.cpp` |
| Oversized replies | A reply over 64 KiB is aborted while it arrives; every request ends within 30 s | `Controller::request`; `tests/test_tls.cpp` |
| Invalid curve points | Every peer public key is checked to be on P-256 before use | `loadP256` (`EVP_PKEY_public_check`) |
| Pairing with another account than the one shown | The question shows the user ID that is stored; a reply naming another one is refused before anything is saved | `Controller::readPairing`, `parseRegistration`; `tests/test_controller.cpp`, `tests/test_protocol.cpp` |
| Injection into the UI | Server-supplied text is shown as `Text.PlainText` | `qml/Main.qml` |
| Spoofed D-Bus callbacks | Token match, `calledFromDBus()`, sender must own the distributor's name | `UnifiedPush`, `src/app/unifiedpush.cpp` |
| Clipboard leak | A copied code is cleared after 30 s if it is still there | `src/app/controller.cpp` |
| Weak randomness | Keys, salts and nonces from OpenSSL `RAND_bytes` and `EVP_EC_gen`; a failure aborts | `randomBytes`, `generateP256` |
| Secrets in logs | Only fixed diagnostics are logged: a bundled font that failed to load (`qWarning`), an OpenSSL failure that aborts (`qFatal`), and "KyAuth is already running" on stderr. `--smoke-test` echoes Qt messages to stderr. Nothing secret is logged | `src/` (`loadBundledFonts`, `src/core/crypto.cpp`, `src/app/main.cpp`) |
| Memory-safety slips | `-Wall -Wextra -Werror=format-security -fstack-protector-strong`, default `_FORTIFY_SOURCE=2` with toolchain levels of at least 2 retained; OpenSSL objects in `unique_ptr` | `CMakeLists.txt`, `src/core/crypto.cpp` |

TOTP accepts HMAC-SHA-1 because RFC 6238 and most issuers require it. HMAC-SHA-1 is not
affected by SHA-1's collision weakness.

## Residual risk

- **No hardware keystore.** A copied `vault.json` can be attacked offline at scrypt speed.
  A 6-digit PIN falls in about 6 hours on a 20-core desktop (README). Use a passphrase.
- **An older copy put back is not noticed.** Someone who can write the data folder can restore an earlier
  `vault.json`, with accounts or a pairing removed since, or reset the count in `state.json`. Neither shows
  them anything without the passcode.
- **After "Remove from this phone only",** the server can still make the phone ring until the device is removed
  there. The app shows and answers nothing of it.
- **A copy of a released version that was open already** and lost its lock file works beside this one. This one
  compares the vault before and after it replaces it, and keeps what the other one saved. The released one does not
  look: what it saves later replaces what this one saved. If it saves twice while this one is changing the vault, the
  newest of its two files is the one that stays.
- **An erase leaves copies.** Backups, other names of the vault file and what a link led to stay, with the codes in
  them. The app names what it finds in its own folder and where a link led; it does not search the phone.
- **A failing disk.** When the storage does not confirm a write, the app says so. It cannot make it hold.
- **The device is graded `none`.** There is no hardware attestation, so it cannot be used for
  MFA-grade device sign-on.
- **PIN pairing is trust on first use.** An attacker with a certificate this machine trusts for
  the KyIdentity host, present during PIN pairing, can enrol its own key; nothing checks the key
  out of band. A 6-digit PIN is too small to key a MAC (brute-forced offline), so only QR pairing
  carries the pairing proof. QR pairing holds only against a KyIdentity release with pairing
  proof; an older server refuses it.
- **The name in a pairing code is not verified.** No server reply confirms it. The app shows the user
  ID it stores beside the name, says so, and asks the user to continue only with a code they made.
- **The click package is unsigned** (it carries only build provenance), and no release is published yet
  ([VERIFYING-RELEASES.md](VERIFYING-RELEASES.md)).
- Dynamic memory-error checking covers only the scanned/pasted-code parsers: CI fuzzes
  `parsePairing` and `parseOtpauth` under ASan and UBSan for a minute on every pull request
  (`fuzz/`). The rest of the C++ core runs without sanitizers.
  CodeQL static analysis runs on pushes to `master` and on every pull request, whatever its base (`.github/workflows/codeql.yml`). No independent security audit has taken place.

## Evidence

- **Tests:** `ctest` runs `test_crypto` (RFC 8291 and RFC 7914 vectors), `test_totp`
  (RFC 6238), `test_protocol` (pairing, pairing-proof golden vector, challenge parsing, KyAuth-Android golden strings),
  `test_vault`, `test_controller` (lock, save failure, push requeue, request binding, pairing proof: tampered
  or missing reply proof saves nothing, PIN unchanged) and a QML
  smoke test that fails on any QML warning.
- **TLS regressions:** `test_tls` drives the real production request through local
  TLS servers. Weak leaf/intermediate/root and directly trusted keys, SHA1-signed
  certificates, DH-1024 and TLS 1.0/1.1 must fail without HTTP application bytes;
  RSA-2048/P-256 TLS 1.2/1.3 and DH-2048 controls must succeed. Low-security fixture
  controls establish that weak test servers are usable. Ordinary trust, expiry,
  hostname, redirect, queued/reentrant refusal and repeated/reused-connection checks
  remain separate assertions. DER boundary checks include RSA-PSS, Ed25519/Ed448,
  malformed input and trailing bytes; they do not claim every such certificate type
  was negotiated end-to-end by every Qt package.
  This does not certify phone packaging, OS push transports or live KyIdentity.
- **D-Bus regressions:** `test_unifiedpush` runs the actual connector on a private
  bus, with an owned distributor process and no installed-service activation.
  It checks token/current-owner admission, owner loss/replacement, binary delivery,
  endpoint/message bounds, registration refusal and unregistration. This does not
  qualify a real phone distributor or Ubuntu Push delivery.
  The Flatpak builds pinned test-only D-Bus tools because its SDK lacks a daemon;
  its assertions remain enabled and cleanup removes that module before producing
  the delivered app. The SDK's stronger fortification level is retained.
- **CI:** every pull request builds and tests on Qt 5 and Qt 6 and builds the arm64 click
  (`.github/workflows/ci.yml`). The release workflow builds and smoke-tests both Flatpak
  architectures on every pull request (`.github/workflows/release.yml`).
- **Review:** changes land through pull requests.

This case is updated when a trust boundary or a security requirement changes. A pull request
that moves one must update this page in the same change.
