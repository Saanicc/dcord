# Settings reference

Open Settings with <kbd>Options</kbd> on Home. Pick a section on the left, then a row. Choices open
as a dropdown; sliders move with the D-pad. The help pane on the right explains the
highlighted row.

![Settings](../screenshots/12-settings.jpg)

Most settings are saved per PS5 user and apply at once. Some are also in the
[overlay's Settings](#overlay-settings-in-a-game), so you can change them in a game.

## Account

| Setting | What it does |
|---|---|
| **Account** | The Discord account signed in for this PS5 user. Each PS5 user signs in separately. |
| **Sign out** | Signs this PS5 user out of Discord and ends the session. You scan a QR code to sign in again. If it fails, the row says whether Discord or the core could not be reached. |
| **Quit Dcord** | Ends calls, streams and notifications, and closes Dcord. Closing with the PS button instead keeps calls and notifications running. See [Running and quitting](../guides/running-and-quitting.md). |

## Voice

| Setting | Choices | Default | What it does |
|---|---|---|---|
| **Microphone volume** | 0–200% | 100% | How loud others hear you. Join a call to see your level move as you speak. |
| **Microphone sensitivity** | 0–10 | 5 | How easily Dcord decides you are speaking. Higher picks up quieter speech, and more background noise. Start in the middle; raise it if others miss your first words. |
| **Call volume** | 0–200% | 100% | How loud other people sound in calls, on every output. |
| **Headset volume** | 0–10 | 10 (full) | Volume of USB and Bluetooth headsets. For TV / Controller, use the PS5's own volume. |
| **Game sound during calls** | Off, Lowered while talking, Full | Lowered while talking | Game sound in a USB or Bluetooth headset during a call. **Lowered while talking** turns the game down whenever someone speaks. **Off** plays only the call. |
| **Mute TV when using a headset** | On, Off | On | Keeps the TV silent while a USB or Bluetooth headset plays the game. Turn it off to hear the game on both. |

Input and Output are picked in the call itself. See [Audio devices](../guides/audio.md).

## Headsets

| Setting | Choices | Default | What it does |
|---|---|---|---|
| **USB headset** | Automatic, Always, Manual, Off | Automatic | **Automatic** uses USB headsets the PS5 can't use itself. **Always** also takes headsets the PS5 supports, during calls (experimental). **Manual** uses only the device you pick (experimental). **Off** leaves USB audio to the PS5. |
| **USB headset device** | Connected USB audio devices | None | Shown in Manual mode: the USB headset Dcord uses. Plug it in, then pick it here. |
| **Bluetooth** | On, Off | | Dcord's own Bluetooth, through a USB Bluetooth adapter plugged into the PS5. The PS5's built-in Bluetooth can't carry headset audio for apps. |
| **Bluetooth headset** | Paired headsets | None | Pair and connect a Bluetooth headset. A paired headset reconnects when Bluetooth turns on. |
| **Bluetooth call mode** | High quality, Low latency | High quality | **High quality** sounds best. **Low latency** uses the headset's hands-free mode: less delay, phone-quality sound. |

How to pair: [Headsets](../guides/headsets.md).

## Go Live

| Setting | Choices | Default | What it does |
|---|---|---|---|
| **Stream quality** | 720p · 30 fps, 720p · 60 fps, 1080p · 30 fps, 1080p · 60 fps | 720p · 30 fps | Resolution and frame rate of your stream. Above 720p · 30 fps may need Nitro or a boosted server. Applies from your next stream. |
| **Bitrate** | Recommended, 2–10 Mbit/s (720p), 2–20 Mbit/s (1080p) | Recommended | How much data your stream uses. Recommended matches the quality (4 Mbit/s at 720p · 30, 6 at 720p · 60 and 1080p · 30, 8 at 1080p · 60). Lower it if viewers stutter. |

See [Go Live](../guides/go-live.md).

## Overlay

| Setting | Choices | Default | What it does |
|---|---|---|---|
| **Overlay** | On, Off | On | Shows your call on top of games: who is talking, the overlay menu, and TV / Controller audio while you play. Turning it on reloads the home screen once. The row shows whether it is loaded. |
| **Overlay button** | Hold Options, Custom buttons | Hold Options | How you open the overlay menu in a game: hold Options, or a combo of 2 or more buttons. Record a combo in the overlay: **Settings → Overlay → Record combo**. |
| **Button hold time** | 0.3–1.5 s | 0.6 s | How long to hold the overlay button before the menu opens. Longer avoids opening it by accident. |
| **Speaker card** | Off, While someone talks, Always | While someone talks | A small card showing who is talking while the overlay menu is closed. |
| **Speaker card position** | Top left, Top right, Bottom left, Bottom right | Top right | Where the speaker card sits on screen. |
| **Live badge position** | Top left, Top right, Bottom left, Bottom right | Top right | Where the live badge sits while you stream. |
| **Load when Dcord starts** | On, Off | Off | If the overlay isn't loaded when Dcord starts, the home screen reloads once to load it. |
| **Reload overlay** | Button | | Reloads the home screen to load the overlay again. Use it if the overlay stops responding. A running game keeps running. |

See [The overlay](../guides/overlay.md).

## Notifications

| Setting | Choices | Default | What it does |
|---|---|---|---|
| **DMs and mentions** | On, Off | On | Banners and PS5 notifications for direct messages and @mentions. Chats you muted in Discord stay quiet. |
| **Server messages** | Off, Follow Discord, All messages | Follow Discord | Messages in servers that don't mention you. **Follow Discord** uses each server's setting from your account. **All messages** notifies for every one. |
| **Notifications while gaming** | On, Off | On | PS5 notifications when a game or another app is in front of Dcord. Inside Dcord, banners show instead. |
| **Notifications while streaming** | On, Off | Off | PS5 notifications during your stream. Viewers see your whole screen, so Off keeps messages off your stream. |
| **Quiet hours** | Off, 22:00–07:00, 23:00–08:00, 00:00–08:00, 21:00–06:00 | Off | No sounds and no PS5 notifications during these hours. Banners inside Dcord still show. |

See [Notifications](../guides/notifications.md).

## Sounds and controls

| Setting | Choices | Default | What it does |
|---|---|---|---|
| **Navigation sounds** | 0–10 | 7 | Sounds for moving around, selecting and going back. |
| **Notification sounds** | 0–10 | 8 | Sounds for calls, banners and other alerts. |
| **Reduce motion** | On, Off | Off | Fewer and shorter animations. |
| **Swap Cross and Circle** | On, Off | Off | Circle selects and Cross goes back, as on some PS5 setups. |

## Privacy

| Setting | Choices | Default | What it does |
|---|---|---|---|
| **Share game activity** | On, Off | On | Shows the PS5 game you are playing on your Discord profile, with its cover. |
| **Data on this console** | Info | | Dcord keeps your sign-in (encrypted, per PS5 user), your settings and its logs in `/data/dcord`. Share only the logs folder when reporting a bug. |

## About

| Row | What it does |
|---|---|
| **Version** | The installed version. Include it in bug reports. |
| **Updates** | Checks Dcord's releases on GitHub. An update downloads in the background and installs when you restart Dcord. See [Updating](../start/updating.md). |
| **Previous version** | Puts back the version you had before the last update. Shown until the next update. |
| **License**, **Source**, **Emoji** | AGPL-3.0; the source on GitHub; emoji artwork by Twemoji under CC-BY 4.0. |

## Overlay settings in a game

The overlay has its own short Settings, opened with <kbd>Options</kbd> while the overlay menu is
open. Its tabs (switch with <kbd>L1</kbd> / <kbd>R1</kbd>):

| Tab | Rows |
|---|---|
| **Voice** | Mic volume, Call volume, Headset volume, Input, Output |
| **Go Live** | Stream quality |
| **Overlay** | Overlay button, Record combo, Button hold time, Speaker card, Card position, Badge position |
| **Alerts** | DMs and mentions, Server messages, Alerts while gaming, Quiet hours |
| **Headset** | Call quality (the Bluetooth call mode) |

These are the same settings as in the app, with shorter names. A change in one shows in the
other. <kbd>Triangle</kbd> shows the help for the highlighted row.
