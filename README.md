<div align="center">

# Dcord

**A native Discord client for the PlayStation 5.**

Text chat, voice calls, Go Live and an in-game overlay, on a jailbroken PS5.

[![Release](https://img.shields.io/github/v/release/abhi245y/dcord?include_prereleases&label=release)](https://github.com/abhi245y/dcord/releases)
[![Tests](https://github.com/abhi245y/dcord/actions/workflows/test.yml/badge.svg)](https://github.com/abhi245y/dcord/actions/workflows/test.yml)
[![License: AGPL-3.0](https://img.shields.io/badge/license-AGPL--3.0-blue)](LICENSE)
![Firmware 13.00](https://img.shields.io/badge/PS5_firmware-13.00-black)

[Install](#install) · [Guides](#guides) · [Troubleshooting](TROUBLESHOOTING.md) · [Develop](#development) · [Roadmap](ROADMAP.md) · [Changelog](CHANGELOG.md)

![Home](screenshots/02-home.jpg)

</div>

## Features

- **Chat**: servers, channels and DMs. Send, reply, react, edit and delete. Colour emoji,
  server emoji, stickers and image previews.
- **Sign in with a QR code** from the Discord mobile app, with a browser sign-in as a fallback.
  Each PS5 user has their own Discord account.
- **Voice calls** in servers and DMs, with Discord's end-to-end encryption (DAVE).
- **Voice while you play**: the **TV / Controller** audio option keeps your call going in games,
  with the controller on USB or Bluetooth.
- **Headsets**: USB headsets and DACs, and Bluetooth headsets through a USB Bluetooth adapter.
  The game sound and the call follow the device you pick.
- **Mute that matches the console**: calls start muted, and the app's Mute, the controller's
  mute button and the PS menu's mic toggle are always in sync.
- **Go Live**: stream your game into the call through the console's own encoder.
- **In-game overlay**: call controls, who is talking, chat and settings, on top of any game.
- **Notifications** for DMs and mentions, and **"Playing"** status from the game you're in.
- **Self-updating**: signed updates from this repo's releases, with roll back.

## Screenshots

| | |
|---|---|
| ![Sign in with the QR code](screenshots/01-sign-in.jpg) Sign in by scanning a QR code | ![Friends](screenshots/03-friends.jpg) Friends |
| ![Servers](screenshots/04-servers.jpg) Servers | ![A server](screenshots/05-server.jpg) A server: voice rooms and text channels |
| ![Chat](screenshots/06-chat.jpg) Chat with emoji and reactions | ![Chat while in a call](screenshots/13-chat-in-call.jpg) Chat while you are in a call |
| ![Emoji picker](screenshots/07-emoji-picker.jpg) The emoji picker | ![Stickers](screenshots/08-stickers.jpg) Stickers |
| ![A sticker sent](screenshots/09-sticker-sent.jpg) A sticker in the chat | ![Voice room](screenshots/10-voice-room.jpg) A voice call, with Go Live |
| ![Notification](screenshots/11-notification.jpg) A message banner | ![Settings](screenshots/12-settings.jpg) Settings |

## Install

### Requirements

- A jailbroken PS5, with **kstuff**, **ShadowMount** and **elfldr**
  (port 9021) running. 
- An FTP server on the console to copy the app over.

### Steps

1. Download the latest release zip from [Releases](https://github.com/abhi245y/dcord/releases).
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

- [Voice calls and Go Live](VOICE_AND_GO_LIVE.md): audio devices, TV / Controller, headsets, mute and streaming.
- [Troubleshooting](TROUBLESHOOTING.md): sign-in, voice, overlay, Go Live and updates.
- [Roadmap](ROADMAP.md) and [Changelog](CHANGELOG.md).

## Development

### How it fits together

| Part | Folder | What it does |
|---|---|---|
| App | [`app/`](app/) | The native PS5 app (title `PPSA99072`) that draws the UI. |
| Core | [`src/`](src/) | A background payload the app starts. Holds the Discord session, voice, audio devices and updates. |
| Overlay | [`overlay/`](overlay/) | Runs inside the PS5 system UI: the in-game overlay and the TV / Controller call audio. |
| Capture | [`capture/`](capture/) | The Go Live helper that reads the console's hardware video encoder. |
| Tools | [`tools/`](tools/) | Dependency builds (DAVE, FFmpeg), release signing, and helpers used by tests. |
| Vendored code | [`third_party/`](third_party/) | Bluetooth stack, Remote Play client and codecs, with their licences. |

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

## Credits

- [**Booskazed**](https://github.com/Booskazed): the in-game voice idea (#11), Go Live fixes
  and the sentence-start fix (#9, #10).
- [**ps5-homebrew-ui**](app/THIRD_PARTY_NOTICES.md) by BlackBearReloaded: the app toolkit.
- [**chiaki-ng**](third_party/README.md), **bluev**, **libdave** and the other libraries listed
  in [third_party/README.md](third_party/README.md) and [app/THIRD_PARTY_NOTICES.md](app/THIRD_PARTY_NOTICES.md).

## License

[AGPL-3.0-or-later](LICENSE). The app toolkit files keep their GPL-3.0-or-later headers, and
the core includes AGPL-3.0-only code from chiaki-ng, so the core as built is AGPL-3.0-only.
See [third_party/README.md](third_party/README.md) for details.
