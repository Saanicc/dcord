# dcord-capture.elf

Go Live's hardware H.264 capture helper calls libSceAvcap2 directly from its own
process. It sends video over a loopback socket to the core
(`../src/capture_bc.c`, protocol `../src/capture_proto.h`). It starts no Remote
Play client session, takes no controller and changes no display setting. The
core captures game sound separately (`../src/bt/game_audio.cpp`).

## License and credits

GPL-3.0-only ([LICENSE](LICENSE)). The sequence, record layouts and
ResourceArbitrator NIDs come from
[ProsperoSunshine](https://github.com/Darkatek7/ProsperoSunshine), GPL-3.0-only,
commit `c324e5d`, via the locally hardware-tested direct-open probe. The probe's
record builder matched upstream byte for byte across 176 cases.

Booskazed's fork contributed the retained no-picture recovery and watchdog
heartbeat timing fixes. Glint's mode guard remains: exactly output mode `0x40`
pauses capture. The old Glint injector and Booskazed ABI/stream-buffer code are
removed. The shared core protocol remains MIT licensed.

## Lifecycle

The worker loads libSceIpmi, libSceAvcap2 and libSceResourceArbitrator once. It
resolves arbitrator NIDs and checks their offsets against the verified 13.00
and 10.20 tables; conflicting resolutions fail. Firmware comes from
`kernel_get_fw_version()`, falling back to a size-checked `kern.sdk_version`.

Each session initializes Avcap2 and waits for a usable display mode without
holding resource 180. Then it waits up to 800 ms for the resource to leave the
active list, registers its callback, requests RUNNING and waits up to six seconds
for a grant. It opens the requested
720p/1080p H.264 record, starts, reads real SPS/PPS, requests an IDR and reads
frames into local memory. The first layout retries busy opens every 40 ms for
up to four seconds at either resolution, within the absolute startup deadline,
refreshing the display mode between calls. A blocked mode
during a busy retry releases the session before waiting to resume.

Cleanup runs Stop, Close, Terminate, arbitrator STOP and unregister, according
to the stages reached. STOP is attempted even if RUNNING failed. A negative
result (any nonzero one from unregister) reports `Capture cleanup failed.` to the core. Cleanup continues
through later stages after an error. HDMI mode before/after remains diagnostic.

Mode zero and exactly `0x40` pause indefinitely in CAP_RECOVERING, with heartbeats
and cancellation. Three equal usable samples resume capture. Other mode changes
keep picture reads running; up to two mode-query misses are tolerated. Persistent
empty reads (`0x81950002`), `0x81950009`, and resource revocation can reopen a
session that delivered frames, within the existing four-reopens-per-minute
budget. Every reopen acquires a fresh resource and sends fresh headers. Unknown
read errors, invalid frames and cleanup failures end capture.

The encoder's progressive SPS timing is normalized to the requested 30/60 fps,
including repeated SPS in frames. Frame delivery still waits for the first IDR.
The socket protocol, picture guard, frame-gap statistics and keyframe commands
are unchanged.

## Record layouts

The built-in shifts are -32 below 10.00, -24 on 10.x, +8 on 13.40–13.99, and zero
otherwise. Negative shifts omit inner headers and use QP fields in place of rate
fields. `/data/dcord/capture-layout` stores a firmware-specific successful shift;
only regular files of exactly the expected size with a valid shift are accepted.

OpenVideo errors `0x81950001`, `0x80c70010`, or Start error `0x80c78000` can begin
layout discovery. Persistent `0x81950008` also permits discovery on unverified
firmwares. On measured 13.00 and 10.20 (including patch versions), that code
reports a busy encoder after the retry budget; it does not try other layouts. The cached shift precedes the firmware
table, followed by remaining candidates in a fixed order. At most 12 layout
candidates are opened per Go Live; the first candidate's normal busy repeats
count against its retry budget separately. Discovery stays within the startup
deadline. Following upstream `firmware_probe.cpp`, each candidate gets a fresh
session: failed attempts are closed/terminated and release their RA request and
registration before another candidate begins. Only OpenVideo, Start and valid
SPS/PPS together let a candidate stream. The shift is saved only after its first
IDR arrives at a real size (3000 bytes or more), so a record the service accepted
but that gives no picture is never remembered; a discovered shift then asks the
user to share the log. `0xffffffff` stops discovery immediately: only a
console restart frees that stuck capture path.

## Process and logs

The helper keeps the single-instance lock and runs capture on a worker thread in
the loader's original process. It does not fork: the SDK's kernel helpers must
stay in that process. A watchdog thread watches the heartbeat and requests
graceful cleanup after 15 seconds idle. After 25 seconds idle, or ten seconds
after a cleanup request, it logs the call in progress and exits the entire
process. SIGTERM and SIGINT also request cleanup with the same grace bound.
There is no total-duration limit. Main joins both threads before releasing the
lock. Logging uses a mutex and a fresh file per write, with a cross-process file
lock for rotation. Watchdog logs are best effort: held logger locks cannot delay
its exit deadline. Socket sends cancel when cleanup is requested. Both threads
use 2 MiB stacks. Forced exit cannot prove encoder
cleanup completed; no tracing, borrowed process state or restoration loop exists.

Logs rotate at `/data/dcord/logs/capture.log` and `capture.prev.log`. Share only
`/data/dcord/logs/`; connection tokens and locks remain private under
`/data/dcord/`.

## Build and test

From `capture/`, with the SDK installed:

    PS5_PAYLOAD_SDK=../.deps/ps5-payload-sdk make all
    make test CC=clang
    make test CC=gcc

Host tests fill the same Avcap2/RA API struct with fakes; no console is needed.
They cover profiles, protocol, mode pauses, recovery, resource ownership,
teardown, firmware records, layout discovery/cache, log rotation and the real
thread watchdog. H.264 tests keep the validated header fixtures.

Root builds and app packaging include the helper ELF and license. Root deploy
still sends only the core; updating the helper requires the packaged app assets.
Console acceptance remains a separate step, including 1080p60, mode changes,
Stop/restart, and a long mode-polling session with game audio.
