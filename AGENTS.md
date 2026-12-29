# KyAuth-Linux

## Purpose

Linux phone port of `kyauth-android`: TOTP codes, KyIdentity Push MFA (approve/deny with
number matching) and a passcode lock. One Qt/QML + C++ codebase for two targets:

- **Nura** (postmarketOS, renamed 2026-09-27): native install; push through a UnifiedPush
  distributor over D-Bus (`org.unifiedpush.Connector2`, spec DBUS_0.3.0). Bus name
  `app.busnes.kyauth` (KyAuth).
- **Ubuntu Touch** 24.04 (`-DKYAUTH_UBUNTU_TOUCH=ON`, `clickable.yaml`): click package
  `kyauth.busnes`; push through Ubuntu Push (Lomiri `PushClient`, app id
  `kyauth.busnes_kyauth`), because UT has no UnifiedPush distributor. Decided by the user on
  2026-10-11.

KyIdentity sign-on (Android AccountManager) and the passkey provider (Android
CredentialProvider) are not ported.

## Work Guidance

- Build and test: `cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build && ctest --test-dir build`.
- Ubuntu Touch click: `clickable build --arch arm64 --accept-review-errors` (Clickable >= 8.9).
- `-DKY_BRAND=ky|krotri` picks the app (default `ky`, KyAuth). Krotri Auth is a separate app with its own
  ID and data; IDs live only in `packaging/app-id.json`. Test both when touching themes, names or packaging.
  Refresh `packaging/brand/<brand>/brand-build.json` with ky-ui's `scripts/brand.mjs`.
- moc cannot parse raw string literals containing `//` or `)`; use ordinary literals in
  `Q_OBJECT` files.

## Verification

- Merge gate `Test (qt5)` requires the Qt5 and Qt6 suites, the Ubuntu Touch build, fuzzing, and both Flatpak smoke legs on pull requests and merge-queue candidates.

- Scorecard (`.github/workflows/scorecard.yml`) publishes public supply-chain security results on default-branch pushes, weekly and after branch-protection changes. Keep publishing restricted to the default branch, action pins immutable, checkout credentials disabled and OIDC/code-scanning writes scoped to the analysis job. README’s live Scorecard badge needs a successful published run.

- `ctest`: core vectors (RFC 8291, RFC 7914, RFC 6238, KyAuth-Android golden strings);
  `controller`, which drives `Controller` through a `request()` override (no network) for the
  lock, save-failure, push-requeue, refresh and pairing-proof rules, plus the real QML for request binding and
  the appearance page, every page on a phone both ways up (`everyPageFits`: nothing off the side,
  44 px controls; `KYAUTH_TEST_CAPTURE_DIR=<dir>` saves screenshots), keyboard focus and
  the server shown before pairing (`connectShowsTheServerFirst`); `theme`, the ky-ui status colour gate (180 checks) and saved-choice
  migration; and `qml_smoke`, which drives the real QML through setup, add account, every
  page, every theme half and lock and fails on any
  QML warning.
- TOTP policy regressions cover the decoded 9/10-byte boundary, the short-key warning, typed setup keys, all supported HMACs,
  mixed legacy/strong encrypted-vault reload, refused import/copy, QML error text and
  countdown visibility, and explicit legacy deletion. `KYAUTH_TEST_CAPTURE=<path>`
  optionally captures that test's synthetic account screen for local inspection.
- CI (`.github/workflows/ci.yml`): Ubuntu 26.04 Qt 5 and Qt 6 builds with tests;
  `KYAUTH_REQUIRE_PQ_TLS=1` requires QtNetwork's actual OpenSSL runtime >=3.5 and
  successful hybrid negotiation. Keep each matrix leg bound to its Qt major.
  The arm64 click build retains its Ubuntu Touch SDK. `fuzz` runs libFuzzer
  (clang, ASan+UBSan, `-DKYAUTH_FUZZ=ON`) over `parsePairing` and
  `parseOtpauth`, the text a QR scan or paste supplies. It replays `fuzz/corpus/scan/` and
  fuzzes for 60 s; commands are in `fuzz/CMakeLists.txt`. A crash input joins the corpus with
  a matching `test_protocol`/`test_totp` case. Its checks are the accepted-input invariants
  in `fuzz/scan_fuzzer.cpp`; change them with the parser.
- `tls` exercises the real `Controller::request` against weak/strong TLS servers,
  including chain keys, protocol versions, trust/name/expiry, redirects, repeats and the
  pairing-proof header round trip. `tls13Groups` uses the production request path
  against loopback OpenSSL peers and asserts ServerHello's TLS 1.3 key_share for
  hybrid preference, hybrid-only and classical-only peers. Run with
  `KYAUTH_REQUIRE_PQ_TLS=1` when qualifying PQ; see `docs/native-tls-evidence.md`.
  Refusals must send no HTTP bytes; weak fixtures need successful low-security
  controls. It uses the OpenSSL CLI for throwaway certificates, not live secrets.
- `disk` puts a link, a hard link, a folder, another user's file, a file of a newer version and other things at each name
  the app uses, and compares what is there afterwards. A new file name gets a row. It also lets another program save, or replace the
  lock file or the folder, in the middle of a write.
- `disk` and `chains` spoil each disk call in turn (`tests/disk_steps.h`): it fails, it works and says no, or
  nothing is written from there on. `chains` then starts the app again and compares.
- `two_apps` starts the built app in a home that holds v0.5.0's data (`tests/data/kyauth-0.5.0`): KyAuth
  uses it, Krotri Auth leaves it alone. It also covers a second copy of the same app, one from a release beside it, a data folder that is a link
  (`-DKYAUTH_RELEASED_APPS=<folder with v0.4.2/kyauth and v0.5.0/kyauth, built from those tags>`; CI builds both), a start after a crash,
  what a notification says while locked, and that no compiled QML reaches the user's cache.
- `tests/must-run.txt` lists every test program and test function. CI runs CTest as an ordinary user, then
  `tests/no-skips.sh <brand> <build>`, which fails if one skipped, did not report, is missing from the list or is on it
  and did not run. So a new, renamed or removed test changes the list, and a new `QSKIP` needs a reason to be in that
  script. The Flatpak's own test run ends with it too, and so does `tests/test_channel.py` in the Flatpak job. Rows of
  a test's table are not listed. As root three `controller` tests skip.
- A test on a session bus starts through `tests/private-session.sh`, which gives it its own `XDG_RUNTIME_DIR` too.
- `tests/test_channel.py` (needs `cmake`, `flatpak`, `ostree` and `dpkg-deb`; run by the Flatpak job) checks
  `scripts/check-channel.py`, which keeps Krotri Auth out of KyAuth's channel, and unpublished until it
  has an address and a signing key. It covers the packages and the app list that shops read
  (`appstream*`). Every refusal is tested for its reason, and a file that cannot be read
  ends with its own exit code. `tests/wrong_bundle.py` does it with both real Flatpaks and the real app list; the x86_64 Flatpak job builds
  Krotri Auth for that. GitHub's flatpak is 1.14, which writes some things differently: a change to the check must
  pass there, not only on your own machine.
- `unifiedpush` drives the real connector over an owned `dbus-run-session`, with
  no service activation directories. Run it through CTest; the test refuses direct
  execution. Its child distributor checks current-owner/token admission, binary
  payload and endpoint bounds, owner replacement and registration/revocation.
  Tests require `dbus-run-session` (`dbus-daemon`); production-only builds with
  `KYAUTH_TESTS=OFF` do not need that test dependency.
- The Flatpak SDK lacks the D-Bus daemon. Its pinned `dbus-test-tools` module
  supplies the private test bus during `run-tests` and is removed during cleanup;
  keep these tools/libraries out of the delivered application. Retain
  `CTEST_OUTPUT_ON_FAILURE=1` so hosted package failures include test diagnostics.
  Build it `-Ddefault_library=static`: `dbus-daemon` uses libdbus-1 private symbols
  versioned per release, and a shared build resolves the runtime's libdbus instead of
  the pin, so the test bus dies wherever the runtime's dbus differs.
- Non-Debug builds default to `_FORTIFY_SOURCE=2`; preserve a toolchain-supplied
  level of at least 2 rather than redefining it (the Flatpak SDK supplies 3). Probe
  for it with the configuration's own optimisation flags: glibc fortifies only when
  optimising, and GCC on Debian/Ubuntu sets the level from those flags alone, so an
  unoptimised probe misses it and the fallback define lowers it.
- Code scanning (`.github/workflows/codeql.yml`): CodeQL on the C++ from a Qt 6 build, and on the workflows; push to `master`, pull requests to any base, and weekly.

# Engineering principles

**Boundary discipline.** Validate, narrow types, and handle errors at system boundaries — CLI
args, config files, network and wire formats, external APIs. Inside the boundary, trust the
types: no redundant nil checks deep in call chains. Business logic lives in pure functions the
transport layer just calls. Do not re-export transport, storage, or framework types through a
public surface. Test: "is this data crossing a boundary right now?" If no, the validation is
redundant.

**Separate before serializing shared state.** When two concurrent actors might write the same
file, branch, key, or object, first eliminate the sharing — give each its own owned file or
key and merge at the read boundary. Two workers writing their own field into one `state.json`
is still shared mutation; `indexer-state.json` + `metrics-state.json` is not. Reach for a lock,
sequential phase, or single-writer actor only when one shared write target is a real invariant.
Treat "we need a lock" as a smell to check, not the default answer.

# DOX framework

- DOX is highly performant AGENTS.md hierarchy installed here
- Agent must follow DOX instructions across any edits

## Core Contract

- AGENTS.md files are binding work contracts for their subtrees
- Work products, source materials, instructions, records, assets, and durable docs must stay understandable from the nearest applicable AGENTS.md plus every parent AGENTS.md above it

## Read Before Editing

1. Read the root AGENTS.md
2. Identify every file or folder you expect to touch
3. Walk from the repository root to each target path
4. Read every AGENTS.md found along each route
5. If a parent AGENTS.md lists a child AGENTS.md whose scope contains the path, read that child and continue from there
6. Use the nearest AGENTS.md as the local contract and parent docs for repo-wide rules
7. If docs conflict, the closer doc controls local work details, but no child doc may weaken DOX

Do not rely on memory. Re-read the applicable DOX chain in the current session before editing.

## Update After Editing

- Keep this root file under 16 KB; put new detail in the child doc that owns it.

Every meaningful change requires a DOX pass before the task is done.

Update the closest owning AGENTS.md when a change affects:

- purpose, scope, ownership, or responsibilities
- durable structure, contracts, workflows, or operating rules
- required inputs, outputs, permissions, constraints, side effects, or artifacts
- user preferences about behavior, communication, process, organization, or quality
- AGENTS.md creation, deletion, move, rename, or index contents

Update parent docs when parent-level structure, ownership, workflow, or child index changes. Update child docs when parent changes alter local rules. Remove stale or contradictory text immediately. Small edits that do not change behavior or contracts may leave docs unchanged, but the DOX pass still must happen.

## Hierarchy

- Root AGENTS.md is the DOX rail: project-wide instructions, global preferences, durable workflow rules, and the top-level Child DOX Index
- Child AGENTS.md files own domain-specific instructions and their own Child DOX Index
- Each parent explains what its direct children cover and what stays owned by the parent
- The closer a doc is to the work, the more specific and practical it must be

## Child Doc Shape

- Create a child AGENTS.md when a folder becomes a durable boundary with its own purpose, rules, responsibilities, workflow, materials, or quality standards
- Work Guidance must reflect the current standards of the project or user instructions; if there are no specific standards or instructions yet, leave it empty
- Verification must reflect an existing check; if no verification framework exists yet, leave it empty and update it when one exists

Default section order:
- Purpose
- Ownership
- Local Contracts
- Work Guidance
- Verification
- Child DOX Index

## Style

- Keep docs concise, current, and operational
- Document stable contracts, not diary entries
- Put broad rules in parent docs and concrete details in child docs
- Prefer direct bullets with explicit names
- Do not duplicate rules across many files unless each scope needs a local version
- Delete stale notes instead of explaining history
- Trim obvious statements, repeated rules, misplaced detail, and warnings for risks that no longer exist

## Closeout

1. Re-check changed paths against the DOX chain
2. Update nearest owning docs and any affected parents or children
3. Refresh every affected Child DOX Index
4. Remove stale or contradictory text
5. Run existing verification when relevant
6. Report any docs intentionally left unchanged and why

## Child DOX Index

- `docs/agents/local-contracts.md` — KyAuth Linux product and platform contracts; read before changing application behavior.
- `docs/agents/kyrecovery-integration.md` — suite recovery contract; read before changing backup integration.
- `docs/agents/user-preferences.md` — owner suite decisions; read before changing product behavior.

- `docs/AGENTS.md` — mdBook manual, chapter ownership and documentation checks.

- `KyDrive-server/` — general drive backend, NAS/container packaging, Euro-Office integration and local acceptance evidence.

- `ky-kubernetes/` — Ky stack migration from admin02 to K80/K81, isolated networking, persistent storage and HTTPS routing.

- `kypost-site/` — KyPost marketing site, theme behavior, and generated reference pages.

- `Busnes.app-site/` — public Busnes.app company and portfolio website.

- `ky-ui/` — shared browser theme tokens, navigation state styles, and visual verification for suite web products.

- `KyQuickStart/` — suite installer: third-party app catalog and admission rules, edge and reverse-proxy choices, app-aware bulk backups.

## Release notes

- `CHANGELOG.md` owns pending application release notes and upgrade impact. A version bump alone does not publish a release.
