# GPL loader sources

These files preserve the upstream copyright notices and are covered by GPL-3.0-or-later.
Dcord's own overlay sources under `overlay/src/` are AGPL-3.0-or-later (combined under
GPLv3 section 13).

- https://github.com/erickdavestech/ps5-dualsense-overlay (Common FPS/SimpleFPS derivatives)
- https://github.com/ps5-payload-dev/shsrv (John Tornblom)

Pinned commits: {'pad-overlay-ref': 'e1de419707860a8da01d3604b0b5632771159756', 'shsrv-ref': '6f320637d56d344a0e7797753099e33238bbf146'}

The bridge's `prologue.hpp` is the reference's restrictive instruction decoder.
It rejects relative branches and RIP-relative instructions instead of relocating them.
No artwork, controller overlay, toast, monitor or autoload code is included.

Local change to `pt.c`: attempt restoration of both saved credentials on failure,
and check their readback after a ptrace call. The upstream blocking ptrace waits
remain; this is not a guaranteed bounded launch or recovery path.

Local changes for release review R8-1 (2026-11-30): `remote_call.cpp` drives the remote
call on the stopped thread's LWP id, clears TF/DF/NT/RF/AC in RFLAGS for the stager, always
attempts both the FP and the general-register restore, and reports through
`registers_restored` whether SceShellUI may be resumed; `pt.c`/`pt.h` track whether
registers are still dirty; `stable_shellui_injector.cpp` and `stable_elfldr_bridge.c` keep
the target stopped when restoration is not confirmed.

Local changes for release review R8-4 / R8-5 (2026-12-01): `pt.c`/`pt.h` and
`remote_call.cpp` enforce a single 20 s wall-clock budget per remote call/syscall, poll
the watchdog abort flag, and reserve a bounded cleanup window (`pt_close_cleanup`,
`pt_munmap_cleanup`) after abort; `payload_args.inc`, `payload_resources.h`,
`stable_elfldr_bridge.c` and `stable_shellui_injector.cpp` unwind descriptors and mappings
in reverse order on failure.
