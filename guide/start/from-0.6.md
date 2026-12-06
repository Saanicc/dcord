# Moving from 0.6

Version 0.6 was called **ps5-discord**. From 0.8.2-alpha.1 the app is called **Dcord**, and
the repository moved to [github.com/abhi245y/dcord](https://github.com/abhi245y/dcord).

## Install by hand once

The updater in 0.6 shows **v0.8.2-alpha.1 must be installed by hand** instead of an
Update button. That is expected. Install it by FTP:

1. Download `dcord-app-v0.8.2-alpha.1.zip` from the
   [release page](https://github.com/abhi245y/dcord/releases/tag/v0.8.2-alpha.1).
2. Copy its `PPSA99072` folder over `/data/homebrew/PPSA99072`.
3. Open the app.

Later pre-releases arrive inside the app. See [Updating](updating.md).

## What happens on first start

- **Delete the old tile.** Dcord shows **One more step to finish the update**:
    1. Press **OK**. The app closes.
    2. On the home screen, highlight the app, press <kbd>Options</kbd>, then **Delete**.
    3. ShadowMount adds it back with the new name. Your sign-in and settings are kept.

    If it doesn't come back, run ShadowMount again.
- **Your data moves.** Everything moves from `/data/ps5-discord` to `/data/dcord`.
  A copy stays in `/data/ps5-discord` so an older version still works if you roll back.
  The copy is one-time: later changes are not synced back.
- **Logs move** to `/data/dcord/logs/`.

## What changed

- New: the [in-game overlay](../guides/overlay.md), [voice while you play](../guides/audio.md),
  [USB and Bluetooth headsets](../guides/headsets.md), and
  [Go Live through the console's encoder](../guides/go-live.md).
- Calls start muted, and mute matches the controller and the PS menu.
- Settings are regrouped. See the [settings reference](../settings/index.md).
- Removed: Remote Play Go Live and USB controller audio. The console encoder and
  **TV / Controller** replace them.

Full list: [CHANGELOG](https://github.com/abhi245y/dcord/blob/develop/CHANGELOG.md).
