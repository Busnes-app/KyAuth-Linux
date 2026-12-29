# Changelog

## 0.6.1 — pending

- Connecting shows the server and user ID in the pairing code and sends nothing until you confirm. The user ID shown is the one that is saved, and the name in the code is marked as not verified. Krotri Auth offers Krotri Account first, then a self-hosted Ky server; both brands pair with any https server, as before. Messages about a self-hosted server no longer call it Krotri Account.
- On its side, the phone shows its tabs at the left. Dialogs scroll when the screen is short, and the focused field scrolls into view above an on-screen keyboard. Controls show keyboard focus and are at least 44 px.
- The source builds two apps. **KyAuth** stays the app people already have: same name, look, ID, data and updates, now the default build (`-DKY_BRAND=ky`). **Krotri Auth** (`-DKY_BRAND=krotri`, Heather theme) is a separate app with its own ID (`com.krotri.auth`, Ubuntu Touch click `auth.krotri`), data folder and push registration; it never touches KyAuth's data and is not released yet. CMake 3.19 is now required.
- After an update the app always shows the new version's screens. Qt kept compiled screens in the user's cache and could take old ones for current, because every file in a Flatpak has the same date; that cache is now off.
- "Unpair" now also removes the phone on the server. If the server needs this phone for signing in, it stays paired and says so. If the server does not confirm it, the phone stays paired, and you can try again or remove the pairing from this phone only.
- When an answer to a sign-in request gets no reply, KyAuth says that it may have arrived. It used to say "Not sent".
- Accounts in the vault that this version cannot read are counted and shown. They stay in the vault unchanged.
- KyAuth never writes a new vault over one that is already there, and never over one that another copy changed. It keeps out while an older version is still open, and says so. It starts at once after a crash. If an older version saves in the same moment, its vault goes back in place, or is kept beside the new one and named.
- If the lock file or the data folder is deleted or replaced while KyAuth is open, it locks, stops and asks to be started again. It used to lock the new file and go on.
- A data folder that is a link is not opened, and KyAuth says so. Before, it used the folder that the link leads to. If you moved the folder and left a link, put the folder itself in its place.
- When the phone's storage does not confirm a change, KyAuth says so instead of calling it saved. A passcode is checked only once the attempt is recorded for certain, and the vault opens only once the count of wrong passcodes is reset for certain.
- A sign-in push with a field that the push contract does not name is dropped.
- A vault with any part this version does not know shows its codes, and this version writes nothing to it. The same holds for a vault that is a link: older versions changed the file it leads to.
- KyAuth deletes and replaces only files it made itself. Erasing removes the vault's own entry in KyAuth's folder. What a link leads to, another name of the same file, and files that look like copies stay, and KyAuth says that they may still hold your codes. If something else is where KyAuth needs a file, it stays and is named.
- A vault file larger than 16 MB is not read, and KyAuth says so. 1,000 accounts need about 0.25 MB.
- The release check reads who the program is from the one file that a Flatpak or click starts, and compares every permission. The launcher, bus service, shop entry and icons must be exactly the ones this source makes, with nothing added. The app list that shops read from the Flatpak repository may hold KyAuth's own entry and icons only.
- A pairing code stays in its field until pairing succeeds, so a typing error can be corrected. The passcode fields are locked while the vault is being created. After too many wrong passcodes, KyAuth says its data is erased only if the file is really gone.
- Themes follow ky-ui 0.22.0: Keystone and Damson join Matter, Forest and Nord; Ocean and Ky are retired. A saved retired theme becomes the build's default following the system.
- New Krotri icon in Krotri Auth. The setup, lock, connect and settings pages end with the EULA and Privacy Policy links and "Krotri, built on Ky Technologies."
- The app is declared for phones only: AppStream requires touch and a 360 px screen, and the desktop entry lists only the mobile form factor. Linux desktops are no longer named as a target.
- The names in each app, its notifications, desktop entry and AppStream data come from ky-ui's `brand-build.json` (`packaging/brand/`). A release stops if anything but KyAuth would enter KyAuth's Flatpak repository or click.
- Prepare application version `0.6.1` (from `0.6.0`) for the compatible dependency refresh. Rebuild or install the updated application; this version bump requires no additional data, account, key or configuration migration.
- Qualify native TLS hybrid key exchange on Ubuntu 26.04 CI (Qt 5 and Qt 6, OpenSSL >=3.5): require X25519MLKEM768 with capable servers and verify classical fallback. Older Ubuntu Touch runtimes retain their existing support without a PQ claim; no account or vault migration is required.
