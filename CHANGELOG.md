# Changelog

## 0.6.1 — pending

- Desktop layout: a wide window, or a phone on its side, gets a side rail, codes in up to three columns and two-column settings. The upright phone layout is unchanged. Everything can be reached from the keyboard, with Ctrl+N, Ctrl+1, Ctrl+2, Ctrl+L, Ctrl+Q, Esc, arrow keys and Delete; a focused control scrolls into view, also above an on-screen keyboard. The app still locks whenever it leaves the foreground.
- Build-time brand: `-DKY_BRAND=krotri` (default) is Krotri Auth with the new Heather theme; `-DKY_BRAND=ky` is KyAuth with Busnes. IDs and stored data do not change with it. CMake 3.19 is now required.
- Themes follow ky-ui 0.22.0: Keystone and Damson join Matter, Forest and Nord; Ocean and Ky are retired. A saved retired theme becomes the build's default following the system. In Krotri Auth, Heather replaces Busnes; a saved Busnes keeps its light or dark choice.
- New Krotri icon in Krotri Auth. The setup, lock, connect and settings pages end with the EULA and Privacy Policy links and "Krotri, built on Ky Technologies."
- AppStream metadata declares pointing, keyboard and touch support from 360 px wide.
- The app is now Krotri Auth: **Auth** under the Ubuntu Touch icon, **Krotri Auth** in the app, its notifications, the Nura desktop entry, AppStream, the Flatpak repository and the manual, and the server is called **Krotri Account**. The names come from ky-ui's `brand-build.json` (`packaging/brand/`). App IDs, the click name, D-Bus names, the data directory and stored data are unchanged.
- Prepare application version `0.6.1` (from `0.6.0`) for the compatible dependency refresh. Rebuild or install the updated application; this version bump requires no additional data, account, key or configuration migration.
- Qualify native TLS hybrid key exchange on Ubuntu 26.04 CI (Qt 5 and Qt 6, OpenSSL >=3.5): require X25519MLKEM768 with capable servers and verify classical fallback. Older Ubuntu Touch runtimes retain their existing support without a PQ claim; no account or vault migration is required.
