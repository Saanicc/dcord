# GPL loader sources

These files preserve the upstream copyright notices and are covered by GPL-3.0-or-later.
The new bridge sources in the parent directory use the same license.

- https://github.com/erickdavestech/ps5-dualsense-overlay (Common FPS/SimpleFPS derivatives)
- https://github.com/ps5-payload-dev/shsrv (John Tornblom)

Pinned commits: {'pad-overlay-ref': 'e1de419707860a8da01d3604b0b5632771159756', 'shsrv-ref': '6f320637d56d344a0e7797753099e33238bbf146'}

The bridge's `prologue.hpp` is the reference's restrictive instruction decoder.
It rejects relative branches and RIP-relative instructions instead of relocating them.
No artwork, controller overlay, toast, monitor or autoload code is included.

Local change to `pt.c`: attempt restoration of both saved credentials on failure,
and check their readback after a ptrace call.

Local changes for release review R8-1 (2026-11-30): `remote_call.cpp` drives the remote
call on the stopped thread's LWP id, clears TF/DF/NT/RF/AC in RFLAGS for the stager, always
attempts both the FP and the general-register restore, and reports through
`registers_restored` whether SceShellUI may be resumed; `pt.c`/`pt.h` track whether
registers are still dirty; `stable_shellui_injector.cpp` and `stable_elfldr_bridge.c` keep
the target stopped when restoration is not confirmed.

Local changes for release review wave 3: `elf_bounds.h` validates ELF tables,
loaded ranges and relocations before target operations, supports grouped/unaligned
PT_DYNAMIC data with a required DT_NULL terminator, rejects reserved section
counts, and accepts defined relocation symbols at PT_LOAD ends. `loader_control.h`
shares lock-free atomic cancellation across C, C++ and signal handlers, and uses
`_Exit` for the final watchdog cutoff. `pt.c`/`pt.h` use fixed six-argument
`uint64_t` signatures for `pt_call`/`pt_syscall`, cancellable polling and shared
deadlines, bounded cleanup and stop confirmation before register restoration.
`prologue.hpp` lets REX.W override 0x66 for immediate widths on 0x68, 0x81 and
0xc7. `pt_call` clears DF in the call registers while preserving saved RFLAGS
for restoration, matching the DF handling in `remote_call.cpp` and `inject.c`.
