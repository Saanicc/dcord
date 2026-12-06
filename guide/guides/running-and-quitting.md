# Running and quitting

Dcord has a background part, the **core**, that keeps your session, calls and notifications
going. How you leave the app decides whether it keeps running.

## Close with the PS button: keeps running

Press the PS button, go to the home screen or start a game. The core keeps running:

- calls continue (with TV / Controller audio, through the [overlay](overlay.md)),
- Go Live continues,
- notifications keep arriving.

Choosing **Close app** on Dcord in the PS5's menu does the same: the app closes, the core stays.

When the app is closed and nothing is happening, the PS5 may remind you:
*Dcord is still running for alerts. To stop it, open Dcord and choose Quit in Settings.*

## Quit Dcord: stops everything

**Settings → Account → Quit Dcord**, or <kbd>Circle</kbd> on Home, then **Quit**.

Quit ends calls, Go Live and notifications, and closes Dcord. A toast says
**Quitting Dcord**; it takes a few seconds. Open the app again to start it.

Use Quit when you want Dcord fully off, or when [Troubleshooting](../help/troubleshooting.md)
asks for it.

## Starting up

Opening the app starts the core if it isn't running, through elfldr on port 9021. You may see
**Starting the Dcord core...**. After an update the app swaps in its new core first
(**Updating…**, *Starting the new Dcord core.*).

A reboot also stops the core.
