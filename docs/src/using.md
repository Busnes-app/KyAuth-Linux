# Everyday tasks

## Codes

Add a TOTP account using its `otpauth://totp/` link; Ubuntu Touch can also scan its QR code. Duplicate accounts are refused. Select a code to copy it; the clipboard is cleared after 30 seconds. Keep each service's recovery codes separately from this device. To remove an account, hold its code, or select it with Tab and press Delete.

## Sign-in approvals

Unlock Krotri Auth when a request arrives. Check that you started the sign-in, then enter the two digits shown on the browser's sign-in screen. Deny an unexpected request. The app locks whenever it leaves the foreground.

## On a desktop

A window at least 720 pixels wide shows a rail beside the page and puts cards in columns. Make it narrower and it becomes the phone layout. Everything works without a mouse:

| Keys | Action |
|---|---|
| Ctrl+N | Add an account |
| Ctrl+1, Ctrl+2 | Vault, Settings |
| Tab, arrow keys | Move between controls, and between codes |
| Enter or Space | Copy the selected code, or press the selected button |
| Delete | Remove the selected account, after a confirmation |
| Esc | Go back, or close a dialog |
| Ctrl+L | Lock |
| Ctrl+Q | Quit |

Krotri Auth locks as soon as another window takes the focus. A copied code stays on the clipboard for 30 seconds, so copy it first, then switch to the window that asks for it. Closing the window quits the app.

## Changing phones

Enrol the replacement using Krotri Account and re-enrol TOTP accounts using each service's recovery process. Verify the replacement before revoking the old device. Do not treat a copy of `vault.json` as a qualified cross-device migration.

## TOTP setup keys

Setup keys need at least 10 decoded bytes (80 bits). An issuer-provided key between 80 and 127 bits is accepted with a short-key warning. A retained account below 80 bits is unavailable for code generation; use the issuing service to replace its secret. Preserve its record until recovery is verified.
