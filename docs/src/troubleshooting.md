# Troubleshooting

- **No push on Nura:** check that a UnifiedPush distributor is installed and running. With several distributors, `UNIFIEDPUSH_DISTRIBUTOR` selects one; otherwise the alphabetically first is used.
- **No camera scanner:** Qt 6 builds do not have the Qt 5 QZXing camera filter. Paste the pairing text instead.
- **Pairing expired:** create a new code in KyIdentity and retry within 90 seconds.
- **Server address refused:** the server in a pairing code must use https.
- **The server did not confirm the account in the pairing code:** nothing was saved. Create a new code yourself, signed in to your own account.
- **Codes rejected:** check the phone's clock and the account's TOTP settings before deleting anything.
- **"KyAuth is already open":** another copy is running, perhaps the version from before an update. Close it or restart the phone.
- **"The phone's storage reports an error":** nothing was erased, and a passcode that was not checked was not counted. Restart the phone. If the message stays, copy the folder it names to another device: the storage may be failing.
- **"Codes only: nothing can be changed":** a newer KyAuth wrote the vault. Install the newest version.
- **"Unpairing not confirmed":** the phone stays paired until the server says that it removed it. Try again, or remove the phone in your KyIdentity account. "Remove from this phone only" gives up signing in with this phone, so make sure you have another way in.
- **Forgotten passphrase:** stop guessing. Five consecutive wrong passcodes erase local data. Recover access through the enrolled services and KyIdentity.

When reporting a problem, include the product version, platform, failed task and a redacted error. Exclude pairing links, device secrets, recovery codes, custodian shares and private content.
