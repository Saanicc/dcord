# In-game overlay

The app's overlay. It runs inside the PS5 system UI (SceShellUI) and shows call controls,
who is talking, the Go Live status, chat and settings on top of any game. It also carries
the **TV / Controller** call audio while a game is running.

It loads on firmware 13.00 only for now.

## Layout

| Path | What it is |
| --- | --- |
| [`src/app/`](src/app/README.md) | The overlay UI |
| [`src/core/`](src/core/README.md) | Loader, hooks, lifecycle and the TV / Controller audio relay |
| [`vendor/shellui-loader/`](vendor/shellui-loader/SOURCES.md) | The pinned loader and our changes |
| `tests/` | Host tests |
| `tools/` | ELF embedding, checks and UI previews |

## Build

From the repository root:

```sh
make -C overlay PS5_PAYLOAD_SDK="$(pwd)/.deps/ps5-payload-sdk"
make -C overlay test CC=clang CXX=clang++
```

Build the overlay before the app: `cd app && make` packages `dcord-overlay.elf`,
`dcord-overlay-restart.elf` and `dcord-overlay.build` into the app's `assets/`, and skips them
silently if they're missing.

## How it runs

- The overlay is on by default; the core loads it and reloads the home screen if needed.
- Hold **Options**, or your custom buttons (Settings, Overlay), to open the panel.
  In the panel, Settings, Overlay, **Set custom buttons** records two or more buttons held together for 2 seconds.
- The core sends call state and chat through small files in `/data/dcord/overlay/`.
  If the core stops, the overlay goes idle.
- Logs: `/data/dcord/logs/overlay-loader.log` and `overlay-worker.log`, rolling over
  at 1 MiB to `.prev.log` backups. ShellUI sees `/user/data/dcord/logs/`.

Runtime files and regenerated avatar/pill caches live in `/data/dcord/overlay/`
(ShellUI: `/user/data/dcord/overlay/`). The loader refuses to start alongside a legacy
service or worker holding its old locks. Startup cleanup removes the old
`/data/discord-overlay-poc` tree only when those locks are free and fresh status
confirms the running overlay matches the packaged Dcord build; otherwise it retries
on a later start. Reload the home screen or reboot to retire a legacy worker.
Share only `/data/dcord/logs/`, never runtime files.

## Development tools

Optional, never packaged. Run from `overlay/`.

- `make preview CXX=clang++`: renders the UI to `build/preview-out/` (needs Python Pillow).
  Look at it before deploying layout changes.
- `make pill-lab`: an on-console editor for the live-status pill.
- `make audioprobe`: plays a test tone and samples the mic from SceShellUI. Needs the
  overlay unloaded.

## License

AGPL-3.0-or-later ([LICENSE](LICENSE)); the vendored loader in `vendor/shellui-loader/` keeps
its own GPL-3.0-or-later licence ([COPYING](vendor/shellui-loader/COPYING), combined under
GPLv3 section 13).
