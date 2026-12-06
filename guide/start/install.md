# Install Dcord

## What you need

- A jailbroken PS5 running **kstuff**, **ShadowMount** and **elfldr** (port 9021).
  Run them after every console boot.
- An FTP server on the console, and an FTP client on your computer.
- Firmware **13.00** is tested. Other 13.xx firmwares are expected to work; please
  [report how it goes](../help/logs-and-bugs.md).
- Optional: a USB headset or DAC, or a USB Bluetooth adapter for a Bluetooth headset.
  See [Headsets](../guides/headsets.md).

## Install

1. Download `dcord-app-v0.8.2-alpha.1.zip` from the
   [releases page](https://github.com/abhi245y/dcord/releases) and unzip it.
2. Copy its `PPSA99072` folder to `/data/homebrew/` on the console over FTP.
   The result must be `/data/homebrew/PPSA99072/eboot.bin`, not one folder deeper.
3. With kstuff and ShadowMount running, **Dcord** appears on the home screen. Open it.
4. [Sign in](sign-in.md).

!!! tip "Keep the file modes"
    The console only starts an app when every file in its folder is open to all users
    (`777`). If you see **CE-107750-0**, copy the folder again with an FTP client that keeps
    the zip's modes, or set `777` on the whole folder (recursive).

## What runs where

Dcord has three parts. You only install the app; it brings the others along.

| Part | What it does |
|---|---|
| The app | The screens you see. Opening it starts the core if it isn't running. |
| The core | Runs in the background: your Discord session, calls, headsets, alerts and updates. It keeps running after you close the app. |
| The overlay | Runs inside the PS5's system screens: the in-game panel and call audio while you play. |

Closing the app with the PS button leaves the core running, so alerts and calls keep working.
See [Running and quitting](../guides/running-and-quitting.md).

## Coming from an older version

Coming from 0.6.0 or earlier? See [Moving from 0.6](from-0.6.md).
