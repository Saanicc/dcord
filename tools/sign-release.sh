#!/usr/bin/env bash
# Signs a release for the in-app updater: checks the app zip, writes update.txt (the
# manifest the core checks), signs it with a FIDO key (touch it when it blinks) and
# writes update.sig in the core's format, plus SHA256SUMS. Publishes nothing: it prints
# the gh line to run.
#
# usage: tools/sign-release.sh VERSION [ZIP] [MIN_FROM]
#   VERSION   e.g. 0.5.0-alpha.1 (the tag is vVERSION; must equal the zip's version.txt)
#   ZIP       default app/dist/PPSA99072.zip
#   MIN_FROM  oldest installed version that may update to it (default 0.0.0)
# KEY=~/.ssh/ps5-discord-release-tpm to sign with the spare (default: the ZUKEY).
set -euo pipefail

version=${1:?usage: tools/sign-release.sh VERSION [ZIP] [MIN_FROM]}
zip=${2:-app/dist/PPSA99072.zip}
min_from=${3:-0.0.0}
key=${KEY:-$HOME/.ssh/ps5-discord-release-zukey}
out=dist/release-v$version
asset=dcord-app-v$version.zip

if git rev-parse -q --verify "refs/tags/v$version" >/dev/null; then
    echo "sign-release: tag v$version exists already: a new zip needs a new version" >&2
    exit 1
fi
ls_remote_rc=0
git ls-remote --exit-code --tags origin "refs/tags/v$version" >/dev/null || ls_remote_rc=$?
if (( ls_remote_rc == 0 )); then
    echo "sign-release: tag v$version exists already: a new zip needs a new version" >&2
    exit 1
elif (( ls_remote_rc != 2 )); then
    echo "sign-release: could not check remote tag v$version (git ls-remote exited $ls_remote_rc)" >&2
    exit 1
fi
mkdir -p "$out"
cp "$zip" "$out/$asset"

# The zip: stored entries only, all 0777, one PPSA99072/ folder with the app's own files.
python3 -I - "$out/$asset" "$version" <<'EOF'
import os, sys, zipfile
path, version = sys.argv[1:]
# What the core's reader takes: no comment (it reads the end record from the last 22 bytes),
# under 4096 entries, no ZIP64.
if os.path.getsize(path) >= 0xffffffff:
    sys.exit("sign-release: the zip needs ZIP64")
with zipfile.ZipFile(path) as z:
    if z.comment:
        sys.exit("sign-release: the zip has a comment")
    if len(z.infolist()) >= 4096:
        sys.exit("sign-release: too many entries")
    names = set()
    for i in z.infolist():
        n = i.filename
        part = n.split("/")
        if not n.startswith("PPSA99072/") or ".." in part or n in names or "\\" in n or len(n.rstrip("/").split("/")) > 17:
            sys.exit(f"sign-release: bad entry {n}")
        if part[1] in ("control.key", "previous", ".PPSA99072.update"):
            sys.exit(f"sign-release: {n} must not be in a release")
        if i.compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
            sys.exit(f"sign-release: {n} is neither stored nor deflated")
        if (i.external_attr >> 16) & 0o777 != 0o777:
            sys.exit(f"sign-release: {n} is not 0777 (tools/zip-open-modes.py)")
        names.add(n)
    for need in ("eboot.bin", "sce_sys/param.json", "assets/dcord.elf", "assets/ps5-discord.elf", "version.txt",
                 "LICENSE", "THIRD_PARTY_NOTICES.txt",
                 "assets/dcord-overlay.elf", "assets/dcord-overlay-restart.elf", "assets/dcord-overlay.build",
                 "assets/dcord-capture.elf", "assets/dcord-capture-LICENSE.txt", "assets/controller-audio.elf",
                 "firmware/rtl8761bu_fw.bin", "firmware/LICENCE.rtlwifi_firmware.txt"):
        entry = "PPSA99072/" + need
        if entry not in names or not z.getinfo(entry).file_size or z.getinfo(entry).is_dir():
            sys.exit(f"sign-release: missing or empty {need}")
    license_text = z.read("PPSA99072/LICENSE").decode("utf-8", errors="replace")
    if "GNU AFFERO GENERAL PUBLIC LICENSE" not in license_text:
        sys.exit("sign-release: LICENSE is not AGPL-3.0")
    notices_text = z.read("PPSA99072/THIRD_PARTY_NOTICES.txt").decode("utf-8", errors="replace")
    for component in ("chiaki-ng", "BlueV", "libsbc", "FFmpeg", "libdave", "shellui-loader", "ThorVG", "stb"):
        if component not in notices_text:
            sys.exit(f"sign-release: THIRD_PARTY_NOTICES.txt missing {component}")
    # The compatibility entry is mandatory until released old updaters are retired.
    if z.read("PPSA99072/assets/dcord.elf") != z.read("PPSA99072/assets/ps5-discord.elf"):
        sys.exit("sign-release: legacy core copy differs from assets/dcord.elf")
    inside = z.read("PPSA99072/version.txt").decode().strip()
    if inside != version:
        sys.exit(f"sign-release: the zip is {inside}, not {version}")
EOF

sha=$(sha256sum "$out/$asset" | cut -d' ' -f1)
size=$(stat -c %s "$out/$asset")
printf 'ps5-discord-update 1\nversion %s\nasset %s\nsize %s\nsha256 %s\nmin_from %s\n' \
    "$version" "$asset" "$size" "$sha" "$min_from" > "$out/update.txt"

rm -f "$out/update.txt.sig"
echo "sign-release: touch the key to sign"
ssh-keygen -Y sign -n ps5-discord-release -f "$key" "$out/update.txt"
ssh-keygen -Y check-novalidate -n ps5-discord-release -s "$out/update.txt.sig" < "$out/update.txt"

# update.sig: flags (1), counter (4), r (32), s (32), from the SSHSIG's signature.
python3 -I - "$out/update.txt.sig" "$out/update.sig" <<'EOF'
import base64, struct, sys
armored = open(sys.argv[1]).read().split("\n")
blob = base64.b64decode("".join(l for l in armored if l and not l.startswith("-----")))
def take(b, at):
    (n,) = struct.unpack(">I", b[at:at + 4])
    return b[at + 4:at + 4 + n], at + 4 + n
assert blob[:6] == b"SSHSIG"
at = 10  # magic and version
_, at = take(blob, at)  # public key
_, at = take(blob, at)  # namespace
_, at = take(blob, at)  # reserved
_, at = take(blob, at)  # hash algorithm
sig, _ = take(blob, at)
kind, at = take(sig, 0)
assert kind == b"sk-ecdsa-sha2-nistp256@openssh.com", kind
ecdsa, at = take(sig, at)
flags, counter = sig[at], struct.unpack(">I", sig[at + 1:at + 5])[0]
r, rat = take(ecdsa, 0)
s, _ = take(ecdsa, rat)
r, s = int.from_bytes(r, "big"), int.from_bytes(s, "big")
with open(sys.argv[2], "wb") as f:
    f.write(bytes([flags]) + struct.pack(">I", counter) + r.to_bytes(32, "big") + s.to_bytes(32, "big"))
EOF
rm "$out/update.txt.sig"
(cd "$out" && sha256sum "$asset" update.txt update.sig > SHA256SUMS)

echo "sign-release: $out ready. Publish with:"
echo "  gh release create v$version --target <commit> --prerelease --title v$version --notes-file <notes> \\"
echo "    $out/$asset $out/update.txt $out/update.sig $out/SHA256SUMS"
