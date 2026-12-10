# Dcord USB installer

1. Copy one Dcord app zip (containing `PPSA99072/`) to the USB drive's root and connect it to PS5. Only one matching zip across USB drives is allowed.
2. Close Dcord. Start elfldr, then send `usb-installer.elf` with your payload loader to the console's port **9021**. Keep elfldr available: the installer uses it to start the installed core.
3. Watch PS5 notifications. On success, open Dcord from the home screen. If registration is unavailable, refresh your launcher/ShadowMount to discover `/data/homebrew/PPSA99072`.

The installer waits up to two minutes for Dcord to close, asks the running core to quit, stages and checks the zip, swaps `/data/homebrew/PPSA99072`, sends the packaged core to local elfldr and waits up to 30 seconds for the matching version. Only then does it refresh registered artwork (preserving `param.json`) or try title registration for a new install.

User data and logins in `/data/dcord` are never removed or replaced. Installer log and `.lock` stay in `/data/homebrew/.dcord-installer`; the installer never creates `/data/dcord` before migration. A launched core may write its usual runtime files. The USB zip is read only. No processes are killed.

Staging uses `/data/homebrew/.PPSA99072.install`; backup uses `/data/homebrew/.PPSA99072.old`. Both are cleaned only after the new core reports the installed version and no app sandbox is mounted; otherwise backup remains for recovery. Later failures attempt rollback, retaining staging for inspection. If an app/core cannot stop or rollback fails, folders remain for recovery; inspect notifications and logs before retrying. An existing `.old` backup blocks another install so it cannot be overwritten.

Logs: `/data/homebrew/.dcord-installer/installer.log`. Exit status: zero on success, nonzero on failure.

Build with `make` here; SDK defaults to `../../.deps/ps5-payload-sdk`, overridable with `PS5_PAYLOAD_SDK=/absolute/path`. Dependencies use the root project's `../../.deps/src` sources. `make test` builds and runs package checks with host `cc` (`HOST_CC` overrides it). Neither target deploys anything.
