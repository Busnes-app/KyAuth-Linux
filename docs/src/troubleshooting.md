# Troubleshooting

- **No push on Nura:** check that a UnifiedPush distributor is installed and running. With several distributors, `UNIFIEDPUSH_DISTRIBUTOR` selects one; otherwise the alphabetically first is used.
- **No camera scanner:** Qt 6 builds do not have the Qt 5 QZXing camera filter. Paste the pairing text instead.
- **Pairing expired:** create a new code in Krotri Account or on your own server and retry within 90 seconds.
- **Server address refused:** the server in a pairing code must use https.
- **The server did not confirm the account in the pairing code:** nothing was saved. Create a new code yourself, signed in to your own account.
- **Codes rejected:** check the phone's clock and the account's TOTP settings before deleting anything.
- **Forgotten passphrase:** stop guessing. Five consecutive wrong passcodes erase local data. Recover access through the enrolled services and Krotri Account.

When reporting a problem, include the product version, platform, failed task and a redacted error. Exclude pairing links, device secrets, recovery codes, custodian shares and private content.
