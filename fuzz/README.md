# Parser fuzzing

`bash fuzz/fetch-deps.sh` fetches the same pinned host sources as `tools/deps.sh`,
without the SDK, firmware or app dependency bootstrap. `make fuzz` builds every
harness with Clang and `-fsanitize=fuzzer,address,undefined`. For one harness:

```sh
make fuzz FUZZ_NAMES=voice_relay
mkdir -p build/fuzz/corpus/voice_relay build/fuzz/artifacts/voice_relay
build/fuzz/voice_relay build/fuzz/corpus/voice_relay/ fuzz/corpus/voice_relay/ \
  -max_total_time=600 -max_len=65536 -artifact_prefix=build/fuzz/artifacts/voice_relay/
```

These commands are for CI or an authorized build machine. No builds or fuzz runs
were performed locally for this change. To replay a crash, pass its artifact path
as the sole input argument to the matching executable. CI uses one matrix job per
harness, disables fail-fast, stops on sanitizer findings, and uploads libFuzzer's
crash/timeout/OOM artifacts on failure. A finding can stop a job before 600 seconds.
The first corpus directory, `build/fuzz/corpus/<target>/`, receives new inputs.
The second, `fuzz/corpus/<target>/`, supplies read-only seeds. Crash artifacts go
under `build/fuzz/artifacts/<target>/`; all generated files stay under ignored `build/`.

| Target | Real entry point | Seeds / format |
| --- | --- | --- |
| `uac_desc` | `uac_parse`, then `uac_playback_feature` after success | UAC1 headset and UAC2 DAC from `tools/usb-audio-probe/uac_desc_test.c`; corrected total length, plus truncation |
| `l2cap_reassembler` | `L2capReassembler::feed` | Sequence of LE16 flags, LE16 fragment length, fragment bytes; complete, split and orphan cases |
| `sdp_server` | `handleSdpRequest` | Raw SDP search, attribute and search-attribute requests; bounded response capacities |
| `avdtp` | `parseHeader`, `parseSetConfiguration`, `parseEndpoints`, `findSbcCapabilities` | Raw discovery/configuration/capabilities messages |
| `h264_timing` | `capture_h264_timing` | SPS/PPS heads from both existing capture fixtures, plus truncation; 30/60/invalid FPS, exact and expanded capacities |
| `voice_relay` | `voice_relay_feed` | Raw frames, oversize and truncated frames; whole-buffer versus incremental equivalence |
| `voice_proto` | Binary, RTP, RTCP/NACK, discovery, GCM-open and Annex-B packet parsers | Existing `tests/selftest.c` compound RTCP, discovery and Annex-B fixtures, plus small protocol frames |
| `update_manifest` | Manifest and version parsing in `update_verify.c` | Existing FIDO manifest and malformed short hash |
| `update_signature` | `update_signature_ok`, using real release public keys | Existing FIDO signature followed by its exact manifest; first 69 bytes signature, remainder text; shorter cases test rejection |
| `update_zip` | `update_unzip` in `update_verify.c` | Deterministic stored/deflated archives with paths/data matching `tests/update.c`, plus truncation |
| `png_decode` | `png_decode` | Sub/Paeth fixture recreated from `tests/selftest.c`, minimal RGB/RGBA/grayscale and truncation |
| `core_json` | Real `client.cpp` `apply_tree` / `message_from`, plus `mention_count` | Missing/null/wrong-type mention fixtures from `tests/client_read_state.cpp`, small chat/message replies and truncation |

Production parsers are included or linked, never duplicated. The C harnesses
include implementation files to expose static helpers where needed, following
`tests/update.c`. JSON includes the real client translation unit to reach its
internal model parsers; `emoji.cpp` and `sample.cpp` provide real emoji and model
lookup code. Section GC is enabled, but sanitizer instrumentation can retain
references from unused `Client::fetch_images`. Link-only image adapters in
`support/client_images.cpp` satisfy its stb/Lottie/GIF symbols and abort if called.
No `Client` is instantiated,
no threads start, and parsing calls do not read time or use network services. The
name cache is cleared between inputs, including rejected inputs. JSON model
exceptions are handled through the same `guarded` boundary as the app.

ZIP parsing actually resides in `src/update_verify.c`, called by `src/update.c`.
Only that verification file is included. The harness replaces its input `fopen`
with a read-only `fopencookie` memory stream: seeking past EOF succeeds, and reads
there return EOF, matching regular archive files. Its output
`mkdir/open/write/fsync/close` use memory-only adapters. Files and directories are
remembered per input; existing paths and file ancestors fail with the corresponding
`EEXIST`, `EISDIR` or `ENOTDIR` errors. Writes consume bytes but never create real
files. The real directory, local header,
path, duplicate-name, deflate, CRC and size checks run unchanged. Unpacked output
is capped at 1 MiB. Directory/file conflicts are modeled; other filesystem failures,
permissions, installation, journal recovery and networking are outside coverage. No updater lifecycle
function is called. BlueV logging is a no-op host stub; no parser is stubbed.

## R20-3 timeout investigation

Recovered `fuzz-core_json-1` from [run 46889354105](https://github.com/abhi245y/dcord/actions/runs/46889354105),
artifact 15609431727. Its ZIP SHA-256 matches GitHub's recorded digest
`3a0bf91e7e0f62b11bf165922821fb283552a6e86f25c5513a7686c15d02429a`.
The exact 17,750-byte input is now a `core_json` corpus seed named
`timeout-b40b8e45201a3d7ba47c5818d369f42aa86c0dc4` (SHA-256
`635a7e013f10dc07da47a466c5a45762c44f98e18e35bd0870e699ee5e47526a`).

Source tracing isolates `readable()`'s Markdown-link pass: mention expansion yields
about 1.6 MB with 19,976 `[` characters and no `](` delimiter. Each opening previously
rescanned the remaining suffix, totaling about 16 GB of search ranges. Appending
`](x)` or `\n](http://x)` to the message keeps the old delimiter guards from firing;
`timeout-late-non-http` and `timeout-late-newline` retain those mutations as seeds.
Link stripping now skips messages over 16 KiB after mention expansion (Discord caps
messages at 4,000 characters), so the quadratic pass only runs on bounded input.

## Open coverage

`third_party/bluev/src/core/bluetooth/bt_stack_events.cpp` is **not covered** by a
harness in this change. Its private `BtStack::handleEvent` / `handleAcl` dispatchers
couple the controller command bookkeeping, inquiry parser, bond/link state, SCO,
and L2CAP handlers across `bt_stack*.cpp`. Driving public `poll()` also copies
short input into zero-filled 1100-byte buffers, hiding many logical truncation
reads from ASan. A useful follow-up needs the real stack with deterministic fake
ports and a narrow exact-length dispatcher entry point, rather than replacing
those parsing handlers. This is a scope/dependency deferral from source inspection,
not a demonstrated inability to build BlueV on a host; no link trial was allowed.

The JSON target covers chat trees and message models, not every `/api/state`,
voice, event or command-reply branch embedded in the client's HTTP polling methods.
GCM-open inputs use a fixed zero key; authenticated arbitrary plaintext paths need
additional seal/open round-trip coverage if desired.

## Source-review findings (not fixed)

These are inspection findings, not locally reproduced fuzz crashes:

- `third_party/bluev/src/core/bluetooth/bt_stack_events.cpp:154`: dispatcher reads
  `evt[0]` without a minimum length check and dispatches fixed-size handlers without
  checking event payload lengths. `onInquiryResults` at line 65 trusts the record
  count; `handleAcl` at line 483 reads the ACL header before validating its length.
- `third_party/bluev/src/core/bluetooth/sdp_server.cpp:146`: a 32-bit data-element
  length is checked through `elen + 5` and signed conversion. Large lengths can
  wrap/pass the check and subsequently drive reads outside the supplied element.
- `app/src/discord/client.cpp:475` (also lines 495, 575, 681, 695, 715, 720, 848): model
  parsing casts unbounded JSON numbers from double to int; out-of-range input can
  cause undefined behavior. The harness leaves this visible to UBSan.
- `src/png_circle.c:36`: a later invalid IHDR stores invalid dimensions/type before
  breaking the chunk loop. Earlier IDAT data can survive that break; line 60 checks
  only IDAT/channels, so invalid dimensions can reach allocation/arithmetic at lines
  64–65. Chunk truncation also breaks rather than unconditionally rejecting any
  previously accumulated image data.
- `src/voice_proto.c:343`: `h264_packetize` accepts zero MTU; a fragmented NAL makes
  no progress. The harness uses the caller's positive-MTU contract rather than
  fuzzing invalid caller configuration into a guaranteed timeout.

No production code or existing tests changed; no behavior-neutral exports added.

## Local verification

All 12 harnesses passed Clang `-fsyntax-only` with their C11/C++20 modes and
sanitizer flags. Dependency headers were read from the existing main checkout's
`.deps/src` (`/home/arl/Documents/code/ps5-discord/.deps/src`); no dependencies were
downloaded locally. The initial AVDTP check found a missing `<initializer_list>`
include, corrected before the final syntax pass. The USB follow-up parser gate
accepts both successful parser return values (0 and 1). Separately linked BlueV
parser/log and app emoji/model lookup translation units also passed syntax checks. No compilation to objects,
linking, tests, fuzz runs, deployment, SSH, or device access was performed.
Link completeness and sanitizer runtime behavior remain for CI to establish.

For the harness/CI follow-up, `core_json.cpp`, its new image adapters and
`update_zip.c` were checked with Clang `-fsyntax-only` and sanitizer flags.
No local link or runtime verification was performed; the build-host link and
adapter behavior remain for the caller to verify.
