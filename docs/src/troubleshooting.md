# Troubleshooting

- **No push on Nura:** check that a UnifiedPush distributor is installed and running. With several distributors, `UNIFIEDPUSH_DISTRIBUTOR` selects one; otherwise the alphabetically first is used.
- **No camera scanner:** Qt 6 builds do not have the Qt 5 QZXing camera filter. Paste the pairing text instead.
- **Pairing expired:** create a new code in KyIdentity and retry within 90 seconds.
- **Server address refused:** the server in a pairing code must use https.
- **The server did not confirm the account in the pairing code:** nothing was saved. Create a new code yourself, signed in to your own account.
- **Codes rejected:** check the phone's clock and the account's TOTP settings before deleting anything.
- **"KyAuth is already open":** another copy is running, perhaps the version from before an update. Close it or restart the phone.
- **"Its lock file or its data folder was deleted or replaced":** KyAuth stopped, because another copy may be using the vault. An older version does this as it closes. Close every copy, then start KyAuth again.
- **"KyAuth's data folder is a link":** KyAuth opens only a real folder, so nothing was read or changed. If you moved the folder and left a link, close KyAuth and put the folder itself in the place of the link.
- **"Another copy of KyAuth saved the vault in the same moment":** both vaults are there, and the message names the second file. Close the other copy, which is an older version. Keep the named file until you know that no account is missing.
- **"That vault was not erased":** another copy of KyAuth, an older version, saved the vault just as this one was erasing it. Close that copy, then unlock KyAuth. The wrong passcodes before still count, so one more may erase the vault.
- **"Stopped in the middle of a change and found two vaults":** KyAuth uses the vault in its place, and the message names the other file. Keep that file until you know that no account is missing.
- **"The passcode is right, but KyAuth stays locked":** the storage did not confirm that the count of wrong passcodes was reset. Free some space and try again.
- **"The phone's storage reports an error":** nothing was erased, and a passcode that was not checked was not counted. Restart the phone. If the message stays, copy the folder it names to another device: the storage may be failing.
- **"Codes only: nothing can be changed":** the text below it says why. Either a newer KyAuth wrote the vault: install the newest version. Or the vault is a link to a file somewhere else: put the file itself in the place of the link, with KyAuth closed.
- **"This is something else, so it was left alone" or "not a file that KyAuth made":** a file, folder or link that KyAuth does not recognise is where it needs one of its own. KyAuth does not delete or change it. Close KyAuth, look at what it is, and move it to another folder if you want to keep it.
- **"But not everything is gone":** KyAuth erases only its own file. The message says what may still hold your codes: the file a link led to, another name of the same file, or copies in KyAuth's folder. Delete what you do not need yourself. KyAuth does not search for copies and backups elsewhere.
- **"The vault file is larger than 16 MB":** KyAuth never writes one that large, so the file is damaged or is something else. Nothing was changed. Put a backup of `vault.json` in its place, if you have one.
- **"Unpairing not confirmed":** the phone stays paired until the server says that it removed it. Try again, or remove the phone in your KyIdentity account. "Remove from this phone only" gives up signing in with this phone, so make sure you have another way in.
- **Forgotten passphrase:** stop guessing. Five consecutive wrong passcodes erase local data. Recover access through the enrolled services and KyIdentity.

When reporting a problem, include the product version, platform, failed task and a redacted error. Exclude pairing links, device secrets, recovery codes, custodian shares and private content.
