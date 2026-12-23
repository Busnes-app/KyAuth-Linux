# Changelog

## 0.6.1 — pending

- Connecting shows the server and user ID in the pairing code and sends nothing until you confirm. The user ID shown is the one that is saved, and the name in the code is marked as not verified. Krotri Auth offers Krotri Account first, then a self-hosted Ky server; both brands pair with any https server, as before. Messages about a self-hosted server no longer call it Krotri Account.
- On its side, the phone shows its tabs at the left. Dialogs scroll when the screen is short, and the focused field scrolls into view above an on-screen keyboard. Controls show keyboard focus and are at least 44 px.
- Build-time brand: `-DKY_BRAND=krotri` (default) is Krotri Auth with the new Heather theme; `-DKY_BRAND=ky` is KyAuth with Busnes. IDs and stored data do not change with it. CMake 3.19 is now required.
- Themes follow ky-ui 0.22.0: Keystone and Damson join Matter, Forest and Nord; Ocean and Ky are retired. A saved retired theme becomes the build's default following the system. In Krotri Auth, Heather replaces Busnes; a saved Busnes keeps its light or dark choice.
- New Krotri icon in Krotri Auth. The setup, lock, connect and settings pages end with the EULA and Privacy Policy links and "Krotri, built on Ky Technologies."
- The app is declared for phones only: AppStream requires touch and a 360 px screen, and the desktop entry lists only the mobile form factor. Linux desktops are no longer named as a target.
- The app is now Krotri Auth: **Auth** under the Ubuntu Touch icon, **Krotri Auth** in the app, its notifications, the Nura desktop entry, AppStream, the Flatpak repository and the manual, and the server is called **Krotri Account**. The names come from ky-ui's `brand-build.json` (`packaging/brand/`). App IDs, the click name, D-Bus names, the data directory and stored data are unchanged.
- Prepare application version `0.6.1` (from `0.6.0`) for the compatible dependency refresh. Rebuild or install the updated application; this version bump requires no additional data, account, key or configuration migration.
- Qualify native TLS hybrid key exchange on Ubuntu 26.04 CI (Qt 5 and Qt 6, OpenSSL >=3.5): require X25519MLKEM768 with capable servers and verify classical fallback. Older Ubuntu Touch runtimes retain their existing support without a PQ claim; no account or vault migration is required.
