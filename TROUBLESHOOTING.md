# Troubleshooting

Find what you see below. The app's version is in Settings (Options on Home), About; put it
in any bug report.

- [The app does not start](#the-app-does-not-start)
- [Signing in](#signing-in)
- [Connection](#connection)
- [Game status](#game-status)
- [Voice](#voice)
- [Go Live](#go-live)
- [Notifications](#notifications)
- [Updates](#updates)
- [Logs](#logs)
- [Starting over or removing the app](#starting-over-or-removing-the-app)
- [Reporting a bug](#reporting-a-bug)

## The app does not start

**The app is not on the home screen.** Run kstuff and ShadowMount after each console boot;
ShadowMount is what makes `/data/homebrew/PPSA99072` show up as a title. Check the folder is
there and holds `eboot.bin` and `sce_sys/` directly, not one folder deeper
(`/data/homebrew/PPSA99072/PPSA99072/`).

**CE-107750-0 when you open it.** The console starts an app only when every file in its
folder is open to all users (0777). Some FTP clients and `rsync`/`scp` set other modes. Copy
the folder again with an FTP client that keeps the zip's modes, or set the modes to 777
on the whole folder (most FTP clients: select it, Permissions, 777, recursive).

**It stays at "Starting the Dcord core...".** The app starts its background core by
sending it to elfldr on port 9021. Run elfldr (it comes with most payload loaders) and open
the app again. If another payload already uses port 9041, the core cannot start: stop it.

**"Updating the Dcord core..." for a long time.** After an update the old core is
still running; the app stops it and starts its own. During a call or Go Live this waits for
them to end and for capture cleanup to finish.

**"This app needs core API ...".** The running core is too old or too new for this app.
Settings, Account, **Quit Dcord** stops it; open the app again and it starts its own. Without the
app, a reboot also stops it.

**A data-folder error appears in the log.** Dcord starts even if `/data/dcord` could
not be prepared. It tries to recover saved sign-ins, settings and Bluetooth and Remote Play
pairings from `/data/ps5-discord` when the new folder is accessible. Current files are kept.
If it repeats, check free space and folder permissions, and share `/data/dcord/logs/`.

## Signing in

**The QR code does not work, or Discord asks for a captcha.** The app cannot show Discord's
captcha. Press Cross on **Try browser login**, sign in on Discord's website, complete any
check, then close the browser to come back. Closed it too soon? Cross opens it again;
Square goes back to the QR code.

**"Discord closed the session."** You were signed out elsewhere (a password change, Discord's
security check, or "Log out all devices"). Quit the app, open it again and sign in.

**Someone else's account shows up.** Each PS5 user has their own sign-in: the app follows
the user who is on screen. Switch to your PS5 user, or sign in with your own account there.

**Signing out.** Settings, Account, **Sign out** ends the session with Discord too and goes
back to the QR code. If it fails, the message says whether Discord or the Dcord core
could not be reached. Try again once the connection is back.

## Connection

**"Reconnecting..." and an attempt count.** Discord cannot be reached: check the console's
network (Settings, Network, Test Internet Connection on the PS5). **Retry now** tries at
once instead of waiting.

**A DNS blocker or custom DNS on the console.** The app needs `discord.com`,
`gateway.discord.gg`, `cdn.discordapp.com`, `media.discordapp.net` and, for voice,
Discord's voice servers. Updates need `api.github.com`, `github.com` and
`release-assets.githubusercontent.com`. Blocking PlayStation servers is fine.

## Game status

**The game shows without its icon.** Dcord tries Discord's own game list, then
prosperopatches (or orbispatches for PS4), then Sony's store. A name may not match the list,
a site may be unreachable, or Discord may refuse the image. Sony hosts are often blocked
on jailbroken consoles; keeping them blocked is fine. Report the game name and title ID
with `/data/dcord/logs/` if the icon stays missing.

**No game status.** Check Settings, Privacy, **Share game activity**. A linked PlayStation
account does not stop Dcord from sharing the game.

## Voice

**Opening the in-game panel.** Hold Options, or your custom buttons (Settings, Overlay).
Set buttons inside the overlay: Settings, Overlay, **Record button combo**.
An empty or one-button custom combo falls back to Options. Record two or more
buttons; Touchpad is supported.

How calls work, step by step: [VOICE_AND_GO_LIVE.md](VOICE_AND_GO_LIVE.md).

**Others can't hear you.** Calls start muted: press Square, or the controller's mute
button. Check Input and Mic gain in the call's **Audio**.

**You can't hear the call.** Check Deafen, Call volume and Output. If *Automatic*
picked the wrong device, pick yours by name.

**No call audio in a game with TV / Controller.** The overlay carries it while you
play. If the PS5 shows **Overlay not loaded**, use Settings, Overlay, **Reload overlay**
(the home screen restarts). Until then it works only with the app on screen.

**One person stays silent after you join.** Dcord tries to recover a missing encryption
key. If they stay silent, leave and rejoin, then report it with `/data/dcord/logs/`.

**A USB headset or DAC doesn't show up.** Check the cable and Settings, Headsets,
**USB headset**. A mic-only device can be Input but not Output.

**A Bluetooth headset won't connect, or has no mic.** Check the USB Bluetooth adapter and
Settings, **Headsets**. Mic support depends on the headset.

**The TV is silent with a headset.** That's **Mute TV when using a headset** (Settings,
Voice). The game plays on the headset you picked as Output.

**Joining a call fails at once** (custom builds only). The build is missing libdave: run
`make dave` and rebuild.

## Go Live

How it works: [the Go Live guide](VOICE_AND_GO_LIVE.md#go-live).

**Go Live doesn't start.** Join a call first, and start with 720p at 30 fps (higher needs
Nitro or a boosted server).

**Firmware other than 13.00.** Only 13.00 is tested here. Go Live chooses the encoder setup
at runtime, and the overlay does not assume 13.00. Other 13.xx firmwares are expected to
work; reports from testers are welcome. Send the exact firmware, app version, game, display
mode, Go Live quality, what worked or failed, and `/data/dcord/logs/`.

**The first Go Live on 13.60 is slow to start.** It can take a few seconds longer while
Dcord finds the encoder setup. The working setup is saved for later starts.

**It stops when a game starts.** The stream usually survives the screen change. If it
ends, note the game, display mode, quality and the message in the room, and report it.

**A second Go Live won't start.** Restart the console, then report it with the message from
the room.

**Slight stutter at 30 fps.** Try 60 fps if your account allows it.

## Notifications

**No PS5 alerts for DMs or mentions.** The core keeps running in the background after you
close the app, and it shows the PS5's alerts while the app is not in front. Check:
- Settings, Notifications: DMs and mentions, Server messages, Notifications while gaming,
  Notifications while streaming and Quiet hours.
- The channel or server is not muted in Discord (the app follows Discord's mutes).
- You did not use Settings, Account, **Quit Dcord**: that stops the core too, and with it the
  alerts, until you open the app again.

## Updates

Updates are in Settings, About, Updates. The app installs only releases from this project's
GitHub page that are signed with the project's keys.

| You see | What to do |
|---|---|
| Could not reach GitHub | Check the network and any DNS blocker (see [Connection](#connection)). Try again later: some networks cannot reach one of GitHub's download servers for a while; the app tries the others. |
| GitHub is busy; try later | GitHub allows 60 checks an hour from one address. Wait an hour. |
| Up to date | There is no newer release. An alpha or beta is offered prereleases; a stable version only stable releases. |
| Not enough free space | An update needs about three times its size free (around 100 MB) on the console's storage. |
| Download failed / Download does not match the release | Press Update again. |
| The app is still open | Restart now closes the app by itself; if you opened it again in the few seconds after, close it and press Restart now again. |
| vX must be installed by hand | This version cannot update to that one: install it by FTP. |
| Unpacking failed: ... | Press Update again. If it repeats, install by FTP and report the text. |
| Rollback failed: install a release by FTP | Install a release by FTP (below). |

**The new version does not open.** Nothing rolls back by itself. Copy the `PPSA99072` folder
from a release zip over `/data/homebrew/PPSA99072` by FTP (any version you like), then open
the app.

**Roll back.** Settings, About, **Previous version, Roll back** puts back the version you had
before the last update; the app closes and you open it again. It is there until the next
update. A rolled-back version is not offered when the app starts, but Check offers it again.

The update's files are in `/data/homebrew/.PPSA99072.update` (the download, and the previous
version until the next update). Deleting that folder while nothing is downloading or
installing is safe; it also drops the Roll back.

## Logs

Share only `/data/dcord/logs/`, including previous logs. Core logs are `core.log` and
`core.prev.log`. Overlay logs are `overlay-loader.log` and `overlay-worker.log`, with
`.prev.log` backups; Go Live logs are `capture.log` and `capture.prev.log`. The app's own
log is in its sandbox while it runs: `/mnt/sandbox/PPSA99072_000/download0/spt/app.log`.

Never share other files from `/data/dcord/`. The private directory `/data/dcord/`
contains sign-in tokens, preferences, Bluetooth bonds and runtime files. Logs exclude
sign-in tokens, login QR codes and message text, but can include names and IDs; review
those before sharing. Logs rotate at 1 MiB. Kernel log lines still start with `[discord]`.

Core file logging uses a bounded background queue. If it is busy or full, a file
copy may be dropped so logging does not hold up calls; kernel logging continues.

At first start, the core renames `/data/ps5-discord` to `/data/dcord` if only the
old directory exists. It then creates a **real** `/data/ps5-discord` rollback snapshot:
legacy/per-user tokens and preferences, the full Bluetooth bond tree, per-user
Remote Play `.bin`/`.txt` files and `remoteplay-use`, and `update-bad`. Token copies
are owner-only (`0600`); other file permissions are preserved. Logs, locks,
`capture.conn` and `voice_session` are never copied.

The snapshot is built in private staging and published only when every file is
complete. `.rollback-copy-v1` records completion; interrupted copies retry safely.
A dev-build symlink pointing to `/data/dcord` is replaced with the real directory.
If both real directories already exist, Dcord uses `/data/dcord` and leaves the old
one untouched. The snapshot is one-time: later sign-ins and settings changes do not
sync between directories. Rolled-back versions can save new sign-ins in their real
directory; updating again keeps Dcord's canonical data without merging either copy.
Copy failures are non-fatal and logged. If preparing the data folder fails, Dcord still
starts and tries to recover missing sign-ins, preferences, Bluetooth bonds and Remote Play
pairings from `/data/ps5-discord`. Recovery needs an accessible `/data/dcord`; it does not
replace files already there or keep the two folders in sync.

One-time cleanup moves old capture logs into `logs/` without overwriting existing
logs, removes obsolete probe output and merged old-name app assets, and records
completion in `/data/dcord/.cleanup-v1`. Active controller helper locks defer their
cleanup until a later start. Tokens, preferences, Bluetooth bonds, voice/Remote Play
state, `update-bad` and capture runtime files are kept. Cleanup never deletes the
real `/data/ps5-discord` snapshot or `assets/ps5-discord.elf` compatibility copy.

The old `/data/discord-overlay-poc` tree is removed only after its parent/worker
locks are free and a fresh running overlay matches the packaged Dcord build.
Otherwise it is left alone and retried on a later core start; reload the home
screen or reboot if a legacy overlay blocks the new loader. Its separate marker,
`/data/dcord/.cleanup-v1-overlay`, is written only after that tree is gone.
Cleanup failures and interrupted runs retry safely; actions appear as `INFO cleanup:`
in `core.log`. The cleanup markers are private state, outside the shared logs folder.

## Starting over or removing the app

With the app closed (and the core stopped: Settings, Account, Quit, or a reboot), delete by
FTP:

- `/data/dcord`: every PS5 user's sign-in, settings, pairings and logs.
- `/data/ps5-discord`: a copy of the sign-in and settings kept so older versions still work
  after a rollback.
- `/data/homebrew/.PPSA99072.update`: updates in progress and the previous version.
- `/data/homebrew/PPSA99072`: the app itself.

Sign out first if you want Discord to end the session too (Settings, Account, Sign out).

## Reporting a bug

Open an issue on [GitHub](https://github.com/abhi245y/dcord/issues) with:
- the version (Settings, About) and the console's firmware,
- what you did, what you expected and what happened,
- the log lines around it, if you can get them.

Never post the `token-*` files from `/data/dcord`: they hold your sign-in.
