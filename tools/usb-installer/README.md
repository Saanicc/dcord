# Dcord USB installer

1. Copy one Dcord app zip (containing `PPSA99072/`) to the USB drive's root and connect it to PS5. Only one matching zip across USB drives is allowed.
2. Start elfldr, then send `dcord-installer.elf` with your payload loader to the console's port **9021**. Keep elfldr available: the installer uses it to start the installed core.
3. Follow the progress page, which opens automatically in the PS5 browser. Reopen it manually at `http://127.0.0.1:9060/` while the installer is running. On success, open Dcord from the home screen. If registration is unavailable, refresh your launcher/ShadowMount to discover `/data/homebrew/PPSA99072`.

The installer closes the Dcord app automatically and waits up to 15 seconds for its sandbox to close. If the close API is unavailable, fails, or times out, the page asks you to close Dcord and waits up to two minutes. It then asks the running core to quit through `/api/quit`, stages and checks the zip, swaps `/data/homebrew/PPSA99072`, sends the packaged core to local elfldr and waits up to 30 seconds for the matching version. Only then does it refresh registered artwork (preserving `param.json`) or try title registration for a new install.

User data and logins in `/data/dcord` are never removed or replaced. Installer log stays in `/data/homebrew/.dcord-installer`; the installer never creates `/data/dcord` before migration. A launched core may write its usual runtime files. The USB zip is read only. Only the Dcord app is terminated; the core is stopped through `/api/quit`.

Staging uses `/data/homebrew/.PPSA99072.install`; backup uses `/data/homebrew/.PPSA99072.old`. Both are cleaned only after the new core reports the installed version and no app sandbox is mounted; otherwise backup remains for recovery. Later failures attempt rollback, retaining staging for inspection. If an app/core cannot stop or rollback fails, folders remain for recovery; inspect notifications and logs before retrying. An existing `.old` backup blocks another install so it cannot be overwritten.

Logs: `/data/homebrew/.dcord-installer/installer.log`, mirrored to the kernel log from startup. Single instance protection uses the progress server port, not filesystem locks. An already occupied port reopens the existing page and exits quietly with status zero. Exit status: zero on success, nonzero on failure.

## Browser progress and fallback notifications

The browser page shows each install step, unpacking percent, exact failure details and the last 40 log lines. After completion it stays available until you press Close or two minutes pass. Browser mode sends only `Dcord installer: follow the progress in the browser` and the final outcome notification.

The installer retries browser launch for the physical foreground user once per second for up to 30 seconds, regardless of whether the payload was sent from a PC, web UI, or console app. If it never opens, a notification says `Dcord installer: open http://127.0.0.1:9060/ in the browser to see progress`, then installation continues with the plain notifications below. A progress server startup failure stops installation; only an occupied port is treated as an existing installer. Notifications use `Dcord installer: ` except the final success message. Full technical details remain in `/data/homebrew/.dcord-installer/installer.log`.

- `Found <zip file name> on USB`
- `Close the Dcord app to continue` — shown once while waiting up to two minutes.
- `Installing... 25%`, `Installing... 50%`, `Installing... 75%` — no 0% or 100% notification.
- `Starting Dcord <version>` — after swapping files, while the new core starts.
- `Dcord <version> installed. Open Dcord from the home screen.`
- If backup or staging files remain, success instead says `Dcord <version> installed. Old files will be cleaned up next time.`

Failures produce exactly one final notification, after any rollback finishes:

- `No Dcord zip found in the root of your USB drive.`
- `More than one Dcord zip on USB. Keep only one.`
- `That zip isn't a Dcord package. Nothing was changed.`
- `Dcord is still open. Close it and run the installer again.`
- `Couldn't stop the running Dcord. Use Quit in the app, then retry.`
- `Dcord didn't start. Your previous version was restored.`
- `Install failed and could not be undone automatically. See /data/homebrew/.dcord-installer/installer.log`
- Other failures before replacing app files: `Install failed: <short reason>. Nothing was changed.`
- Other failures after replacing app files and completing rollback: `Install failed: <short reason>. Your previous version was restored.`

On a fresh install, completed rollback says `Nothing was installed.` instead of `Your previous version was restored.` Package discovery still considers only matching Dcord zips; an unrelated or malformed zip that does not match is reported as no Dcord zip found.

Build with `make` here; SDK defaults to `../../.deps/ps5-payload-sdk`, overridable with `PS5_PAYLOAD_SDK=/absolute/path`. Dependencies use the root project's `../../.deps/src` sources. `make test` builds and runs package and progress-page checks with host `cc` (`HOST_CC` overrides it). Neither target deploys anything.
