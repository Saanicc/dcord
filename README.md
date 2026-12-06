<div align="center">

<img src="https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/app/sce_sys/icon0.png" alt="Dcord icon" width="128">

# Dcord

**A native Discord client for the PlayStation 5.**

Text chat, voice calls, Go Live and an in-game overlay, on a jailbroken PS5.

[![Release](https://img.shields.io/github/v/release/abhi245y/dcord?include_prereleases&label=release)](https://github.com/abhi245y/dcord/releases)
[![Tests](https://github.com/abhi245y/dcord/actions/workflows/test.yml/badge.svg)](https://github.com/abhi245y/dcord/actions/workflows/test.yml)
[![License: AGPL-3.0](https://img.shields.io/badge/license-AGPL--3.0-blue)](https://github.com/abhi245y/dcord/blob/v0.8.2-alpha.1/LICENSE)
![Firmware 13.00](https://img.shields.io/badge/PS5_firmware-13.00-black)

[**User guide**](https://abhi245y.github.io/dcord/) · [Install](#install) · [Troubleshooting](https://github.com/abhi245y/dcord/blob/v0.8.2-alpha.1/TROUBLESHOOTING.md) · [Develop](#development) · [Roadmap](https://github.com/abhi245y/dcord/blob/v0.8.2-alpha.1/ROADMAP.md) · [Changelog](https://github.com/abhi245y/dcord/blob/v0.8.2-alpha.1/CHANGELOG.md)

> **New: [v0.8.2-alpha.1 pre-release](https://github.com/abhi245y/dcord/releases/tag/v0.8.2-alpha.1)** with the in-game overlay,
> headsets and Go Live through the PS5's encoder. This page describes that pre-release.
> The newest code is on the [`develop`](https://github.com/abhi245y/dcord/tree/develop) branch.

![Home](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/02-home.jpg)

</div>

## Features

- [x] **Chat**: servers, channels and DMs. Send, reply, react, edit and delete. Colour emoji,
      server emoji, stickers and image previews.
- [x] **Sign in with a QR code** from the Discord mobile app, with a browser sign-in as a fallback.
      Each PS5 user has their own Discord account.
- [x] **Voice calls** in servers and DMs, with Discord's end-to-end encryption (DAVE).
- [x] **Voice while you play**: the **TV / Controller** audio option keeps your call going in games,
      with the controller on USB or Bluetooth.
- [x] **Headsets**: USB headsets and DACs, and Bluetooth headsets through a USB Bluetooth adapter.
      The game sound and the call follow the device you pick.
- [x] **Mute that matches the console**: calls start muted, and the app's Mute, the controller's
      mute button and the PS menu's mic toggle are always in sync.
- [x] **Go Live**: stream your game into the call through the console's own encoder.
- [x] **In-game overlay**: call controls, who is talking, chat and settings, on top of any game.
- [x] **Notifications** for DMs and mentions, and **"Playing"** status with the game's icon.
- [x] **Self-updating**: signed updates from this repo's releases, with roll back.

Planned (see the [roadmap](https://github.com/abhi245y/dcord/blob/v0.8.2-alpha.1/ROADMAP.md)):

- [ ] Chat in other languages.
- [ ] The overlay running alongside other overlays, such as the one from Onion HEN.
- [ ] Per-user call volume and mute.
- [ ] Camera support, and seeing other people's cameras in a call, in the overlay.
- [ ] YouTube in a picture-in-picture window while you play.
- [ ] Integration with Spot5.
- [ ] Videos sent in chat play as a stream, without downloading them.
- [ ] Sending files from the PS5's storage, and saving received files to it.

## Screenshots

| | |
|---|---|
| ![Sign in with the QR code](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/01-sign-in.jpg) Sign in by scanning a QR code | ![Friends](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/03-friends.jpg) Friends |
| ![Servers](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/04-servers.jpg) Servers | ![A server](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/05-server.jpg) A server: voice rooms and text channels |
| ![Chat](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/06-chat.jpg) Chat with emoji and reactions | ![Chat while in a call](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/13-chat-in-call.jpg) Chat while you are in a call |
| ![Emoji picker](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/07-emoji-picker.jpg) The emoji picker | ![Stickers](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/08-stickers.jpg) Stickers |
| ![A sticker sent](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/09-sticker-sent.jpg) A sticker in the chat | ![Voice room](https://raw.githubusercontent.com/abhi245y/dcord/a8f945d44d1b46768e1a0e43559cee27bb782cf3/screenshots/10-voice-room.jpg) A voice call, with Go Live |
| ![Notification](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/11-notification.jpg) A message banner | ![Settings](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/12-settings.jpg) Settings |
| ![Overlay call panel](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/14-overlay-call.jpg) The overlay: call controls in a game | ![Overlay chat](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/15-overlay-chat.jpg) The overlay: chat with the keyboard |
| ![Speaker card](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/16-overlay-speaker.jpg) Who is talking, while you play | ![Overlay settings](https://raw.githubusercontent.com/abhi245y/dcord/v0.8.2-alpha.1/screenshots/17-overlay-settings.jpg) Overlay settings, in the game |

## Install

### Requirements

- A jailbroken PS5, with **kstuff**, **ShadowMount** and **elfldr**
  (port 9021) running. 
- An FTP server on the console to copy the app over.
- Firmware 13.00 is tested. Other 13.xx firmwares are expected to work; please report
  how it goes.

### Steps

1. Download `dcord-app-v0.8.2-alpha.1.zip` from the [v0.8.2-alpha.1 pre-release](https://github.com/abhi245y/dcord/releases/tag/v0.8.2-alpha.1).
2. Copy its `PPSA99072` folder to `/data/homebrew/` on the console.
3. With kstuff and ShadowMount running, the app appears on the home screen. Open it.
4. Scan the QR code with the Discord mobile app (**Settings → Scan QR Code**).
   If that fails, choose **Try browser login** and sign in on Discord's website.

Your sign-in is saved encrypted on the console, so you only do this once per PS5 user.

### Updating

Open **Settings → About → Updates → Check**. When a new version is found, press **Update**
to start downloading and unpacking in the background, then press **Restart now** when it is
ready (the app closes; open it again to use the new version). **Previous version → Roll back**
restores the version before the last update.

If an update won't open at all, copy a release's `PPSA99072` folder over the app by FTP.

## Guides

The [**Dcord user guide**](https://abhi245y.github.io/dcord/) covers install, every feature and every setting.

- [Voice calls and Go Live](https://github.com/abhi245y/dcord/blob/v0.8.2-alpha.1/VOICE_AND_GO_LIVE.md): audio devices, TV / Controller, headsets, mute and streaming.
- [Troubleshooting](https://github.com/abhi245y/dcord/blob/v0.8.2-alpha.1/TROUBLESHOOTING.md): sign-in, voice, overlay, Go Live and updates.
- [Roadmap](https://github.com/abhi245y/dcord/blob/v0.8.2-alpha.1/ROADMAP.md) and [Changelog](https://github.com/abhi245y/dcord/blob/v0.8.2-alpha.1/CHANGELOG.md).

## Development

### How it fits together

| Part | Folder | What it does |
|---|---|---|
| App | [`app/`](https://github.com/abhi245y/dcord/tree/v0.8.2-alpha.1/app/) | The native PS5 app (title `PPSA99072`) that draws the UI. |
| Core | [`src/`](https://github.com/abhi245y/dcord/tree/v0.8.2-alpha.1/src/) | A background payload the app starts. Holds the Discord session, voice, audio devices and updates. |
| Overlay | [`overlay/`](https://github.com/abhi245y/dcord/tree/v0.8.2-alpha.1/overlay/) | Runs inside the PS5 system UI: the in-game overlay and the TV / Controller call audio. |
| Capture | [`capture/`](https://github.com/abhi245y/dcord/tree/v0.8.2-alpha.1/capture/) | The Go Live helper that reads the console's hardware video encoder. |
| Tools | [`tools/`](https://github.com/abhi245y/dcord/tree/v0.8.2-alpha.1/tools/) | Dependency builds (DAVE, FFmpeg), release signing, and helpers used by tests. |
| Vendored code | [`third_party/`](https://github.com/abhi245y/dcord/tree/v0.8.2-alpha.1/third_party/) | Bluetooth stack, Remote Play client and codecs, with their licences. |

### Build

Builds on Linux with clang.

```sh
make deps                        # pinned PS5 payload SDK and libraries
make dave                        # Discord's E2EE library (once per machine, slow)
make ffmpeg                      # FFmpeg AAC decoder for AirPods mic (once per machine)
make                             # core and capture helper
make -C overlay                  # overlay (needs PS5_PAYLOAD_SDK set)
cd app && make                   # app folder in app/dist/PPSA99072, with the core bundled
```

The core payload is `build/dcord.elf`. Release assets are `dcord-app-vVERSION.zip`
and `dcord-core-vVERSION.elf`. The app bundles `assets/dcord.elf` plus an identical
`assets/ps5-discord.elf` compatibility copy: updaters through v0.6.0-alpha.2 require
the old entry. Release signing checks both copies match. The app accepts both core
names and both `dcord.prev.elf` and `ps5-discord.prev.elf` fallback names. New updaters
keep the installed core as `dcord.prev.elf`, also keeping the legacy fallback name
when the target package includes the legacy core. Rollback restores the whole old
assets directory. Update manifest magic and signature namespace stay unchanged.

> [!IMPORTANT]
> Voice needs `make dave`, and AirPods mic decoding needs `make ffmpeg`. Without `make dave`
> the build still passes, but links a stub and every voice call fails; without `make ffmpeg`
> AirPods play audio but their mic does not decode. Check the build doesn't warn about a
> missing libdave or FFmpeg (`make release` requires both).

### Test

```sh
make test                        # core host tests
make -C overlay test             # overlay host tests
```

### Run on a console

```sh
make deploy PS5_HOST=<ps5-ip>    # stop the running core and send a development build to elfldr
make stop PS5_HOST=<ps5-ip>
```

Copy `app/dist/PPSA99072` to the console for app changes. LAN access to `/api/state` and `make stop` requires
`CORE_LAN=1`, enabled by `make deploy`. Ordinary development builds default to
`CORE_LAN=0` and answer only the app, as release builds do.

### Contributing

Branch from `develop` (`feat/*` or `fix/*`) and open pull requests against `develop`.
`main` only gets tested releases. Please test on a console and say which firmware you used.

## Security

- The core's control API listens on the console only. The app proves itself with a key in
  `/data/homebrew/PPSA99072/control.key`, which other homebrew on the console can read.
- Updates install only from this repo's releases, signed with the project's offline keys.
- Share only `/data/dcord/logs/`; never share files outside it. Private sign-in tokens,
  preferences and Bluetooth bonds live in `/data/dcord/`. A one-time real-directory
  rollback snapshot in `/data/ps5-discord/` also holds private data; it is never synced
  with later Dcord changes. Logs exclude your sign-in token, login QR code and message
  text, but may include names and IDs.

## License

[AGPL-3.0-or-later](https://github.com/abhi245y/dcord/blob/v0.8.2-alpha.1/LICENSE). The app toolkit files keep their GPL-3.0-or-later headers, and
the core includes AGPL-3.0-only code from chiaki-ng, so the core as built is AGPL-3.0-only.
See [third_party/README.md](https://github.com/abhi245y/dcord/blob/v0.8.2-alpha.1/third_party/README.md) for details.
