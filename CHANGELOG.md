# Changelog

## 0.6.1 — pending

- New icon and the Krotri Heather theme. Heather replaces Busnes as the default, Keystone replaces Ocean and Damson replaces Ky. A saved Busnes keeps its light or dark choice; Ocean and Ky become Heather following the system.
- The app is now Krotri Auth: **Auth** under the Ubuntu Touch icon, **Krotri Auth** in the app, its notifications, the Nura desktop entry, AppStream, the Flatpak repository and the manual, and the server is called **Krotri Account**. The names come from ky-ui's `brand-build.json` (`packaging/brand-build.json`) through `scripts/brand.py`. App IDs, the click name, D-Bus names, the data directory and stored data are unchanged.
- Prepare application version `0.6.1` (from `0.6.0`) for the compatible dependency refresh. Rebuild or install the updated application; this version bump requires no additional data, account, key or configuration migration.
- Qualify native TLS hybrid key exchange on Ubuntu 26.04 CI (Qt 5 and Qt 6, OpenSSL >=3.5): require X25519MLKEM768 with capable servers and verify classical fallback. Older Ubuntu Touch runtimes retain their existing support without a PQ claim; no account or vault migration is required.
