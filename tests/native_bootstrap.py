#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Exercise bootstrap serialization with complete fixture dependencies; never build or fetch.
import fcntl
import os
import pathlib
import shutil
import subprocess
import tempfile

source = pathlib.Path(__file__).resolve().parents[1] / "app/tools/setup-native-dependencies.sh"
with tempfile.TemporaryDirectory(prefix="native-bootstrap-") as directory:
    root = pathlib.Path(directory)
    tools = root / "tools"
    tools.mkdir()
    script = tools / source.name
    shutil.copyfile(source, script)
    cache = root / ".deps/native"
    zlib = cache / "zlib/root"
    (zlib / "usr/include").mkdir(parents=True)
    (zlib / "usr/lib").mkdir()
    (zlib / "usr/include/zlib.h").touch()
    (zlib / "usr/lib/libz.a").touch()
    (zlib / ".source-version").write_text("1.3.2\n")
    # Any accidental rebuild/fetch fails rather than invoking real tools.
    commands = root / "bin"
    commands.mkdir()
    for command in ("make", "wget", "unzip", "tar", "clang-18", "llvm-ar-18", "llvm-ranlib-18"):
        path = commands / command
        path.write_text("#!/bin/sh\nexit 99\n")
        path.chmod(0o755)
    env = dict(os.environ, PATH=f"{commands}:{os.environ['PATH']}")
    with (cache / ".bootstrap.lock").open("w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        workers = [subprocess.Popen(["bash", str(script), "--skip-sdk"], env=env,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE) for _ in range(2)]
        try:
            for worker in workers:
                try:
                    worker.wait(timeout=0.2)
                except subprocess.TimeoutExpired:
                    pass
                else:
                    raise AssertionError("bootstrap bypassed shared lock")
            fcntl.flock(lock, fcntl.LOCK_UN)
            for worker in workers:
                out, err = worker.communicate(timeout=5)
                assert worker.returncode == 0, err.decode()
                assert b"ZLIB_ARCHIVE=" in out
        finally:
            for worker in workers:
                if worker.poll() is None:
                    worker.kill()
                worker.wait()
print("native bootstrap: concurrent callers wait on shared lock; no build/fetch passed")
