# Logs and bug reports

## Report a bug

Open an issue on [GitHub](https://github.com/abhi245y/dcord/issues). Include:

- the app version (**Settings → About**) and the console's firmware,
- what you did, what you expected and what happened, with any message on screen,
- the logs (below), if you can get them.

For Go Live on a firmware other than 13.00, also send the game, display mode and Go Live
quality.

## Get the logs

Connect to the console by FTP and copy the whole folder **`/data/dcord/logs/`**.

| File | What it covers |
|---|---|
| `core.log`, `core.prev.log` | The background core: sign-in, chat, calls, headsets, updates. |
| `overlay-loader.log`, `overlay-worker.log` (and `.prev.log`) | The in-game overlay. |
| `capture.log`, `capture.prev.log` | Go Live. |

Each log rolls over to its `.prev.log` at 1 MiB, so send both.

The app's own log lives in its sandbox while it runs:
`/mnt/sandbox/PPSA99072_000/download0/spt/app.log`.

!!! danger "Never share anything else from `/data/dcord/`"
    `/data/dcord/` holds your sign-in tokens (`token-*`), settings and Bluetooth pairings.
    Share only the `logs/` folder. Logs leave out sign-in tokens, QR codes and message
    text, but can include names and IDs: look them over before you post them.

## Where Dcord keeps its files

| Path | What it is |
|---|---|
| `/data/homebrew/PPSA99072` | The app. |
| `/data/dcord` | Sign-ins, settings and pairings for every PS5 user, plus `logs/`. |
| `/data/ps5-discord` | A one-time copy of sign-ins and settings, so an older version still works after a roll back. |
| `/data/homebrew/.PPSA99072.update` | An update in progress, and the previous version for Roll back. |

To start over or remove Dcord, see
[Troubleshooting → Starting over](troubleshooting.md#starting-over-or-removing-the-app).
