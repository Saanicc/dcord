// SPDX-License-Identifier: AGPL-3.0-or-later
// Exercise packaging, signing, Makefile rules, and dependency-fetch checks without
// invoking the PS5 SDK, compiler, or network.
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    assert(f && fseek(f, 0, SEEK_END) == 0);
    long size = ftell(f);
    assert(size >= 0 && size < 4 * 1024 * 1024 && fseek(f, 0, SEEK_SET) == 0);
    char *text = calloc((size_t)size + 1, 1);
    assert(text && fread(text, 1, (size_t)size, f) == (size_t)size);
    assert(fclose(f) == 0);
    return text;
}

static void put(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}

static void put_fixture(const char *root, const char *rel, const char *text)
{
    char path[1024];
    int n = snprintf(path, sizeof path, "%s/%s", root, rel);
    assert(n > 0 && (size_t)n < sizeof path);
    for (char *p = path + strlen(root) + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (access(path, F_OK) != 0) assert(mkdir(path, 0700) == 0);
        *p = '/';
    }
    put(path, text);
}

static void put_exec(const char *path, const char *text)
{
    put(path, text);
    assert(chmod(path, 0700) == 0);
}

static void join_path(char *out, size_t cap, const char *a, const char *b)
{
    int n = snprintf(out, cap, "%s/%s", a, b);
    assert(n > 0 && (size_t)n < cap);
}

static void join_path3(char *out, size_t cap, const char *a, const char *b, const char *c)
{
    int n = snprintf(out, cap, "%s/%s/%s", a, b, c);
    assert(n > 0 && (size_t)n < cap);
}

static int run_sh_capture(const char *cmd, char **out_buf)
{
    int pipefd[2];
    assert(pipe(pipefd) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(pipefd[0]);
        assert(dup2(pipefd[1], STDOUT_FILENO) == STDOUT_FILENO);
        assert(dup2(pipefd[1], STDERR_FILENO) == STDERR_FILENO);
        close(pipefd[1]);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    assert(buf);
    for (;;) {
        if (len + 1024 > cap) {
            cap *= 2;
            buf = realloc(buf, cap);
            assert(buf);
        }
        ssize_t n = read(pipefd[0], buf + len, cap - len - 1);
        assert(n >= 0);
        if (n == 0) break;
        len += (size_t)n;
    }
    close(pipefd[0]);
    buf[len] = '\0';
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status));
    if (out_buf) *out_buf = buf;
    else free(buf);
    return WEXITSTATUS(status);
}

static int package(const char *script, const char *directory)
{
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        execlp("bash", "bash", script, directory, (char *)NULL);
        _exit(127);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status));
    return WEXITSTATUS(status);
}

static void remove_fixture(const char *path)
{
    struct stat st;
    assert(lstat(path, &st) == 0);
    if (!S_ISDIR(st.st_mode)) { assert(unlink(path) == 0); return; }
    DIR *dir = opendir(path);
    assert(dir);
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char child[1024];
        join_path(child, sizeof child, path, entry->d_name);
        remove_fixture(child);
    }
    assert(closedir(dir) == 0 && rmdir(path) == 0);
}

static int python(const char *script, const char *first, const char *second, const char *third)
{
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        if (third) execlp("python3", "python3", "-I", script, first, second, third, (char *)NULL);
        else execlp("python3", "python3", "-I", script, first, second, (char *)NULL);
        _exit(127);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status));
    return WEXITSTATUS(status);
}

static void required_release_files(const char *directory)
{
    char *source = read_file("app/tools/build.sh");
    char *core = strstr(source, "# The core payload,");
    char *core_end = core ? strstr(core, "# Automatic controller audio") : NULL;
    char *firmware = strstr(source, "# A USB Bluetooth adapter's firmware");
    char *firmware_end = firmware ? strstr(firmware, "# Root project licence") : NULL;
    assert(core && core_end && firmware && firmware_end);
    *core_end = *firmware_end = 0;
    char runner[512], path[512];
    join_path(runner, sizeof runner, directory, "required.sh");
    FILE *f = fopen(runner, "w");
    assert(f && fputs("set -eu\nroot=\"$1/app\"\napp=\"$1/package\"\nRELEASE=1\n", f) >= 0);
    assert(fputs(core, f) >= 0 && fputs(firmware, f) >= 0 && fclose(f) == 0);
    free(source);
    const char *folders[] = {"build", ".deps", ".deps/firmware"};
    for (unsigned i = 0; i < 3; i++) {
        join_path(path, sizeof path, directory, folders[i]);
        assert(mkdir(path, 0700) == 0);
    }
    const char *required[] = {"build/dcord.elf", ".deps/firmware/rtl8761bu_fw.bin",
                              ".deps/firmware/LICENCE.rtlwifi_firmware.txt"};
    for (int missing = 0; missing < 3; missing++) {
        for (int i = 0; i < 3; i++) {
            join_path(path, sizeof path, directory, required[i]);
            put(path, "current artifact");
        }
        join_path(path, sizeof path, directory, required[missing]);
        assert(unlink(path) == 0 && package(runner, directory) != 0);
        put(path, "");
        assert(package(runner, directory) != 0);
    }
    join_path(path, sizeof path, directory, required[2]);
    put(path, "license");
    assert(package(runner, directory) == 0);
}

static void license_bundle_packaging(const char *directory)
{
    char *source = read_file("app/tools/build.sh");
    char *lic = strstr(source, "# Root project licence");
    char *lic_end = lic ? strstr(lic, "# Directory listing") : NULL;
    assert(lic && lic_end);
    *lic_end = 0;

    char runner[512], pkg[512], path[768], repo[512];
    join_path(repo, sizeof repo, directory, "license-repo");
    assert(mkdir(repo, 0700) == 0);
    const char *tracked[] = {
        "tools/bundle-licenses.sh", "LICENSE", "third_party/README.md", "app/THIRD_PARTY_NOTICES.md",
        "overlay/vendor/shellui-loader/SOURCES.md", "app/LICENSE.GPL-3.0",
        "third_party/chiaki-ng/LICENSE", "third_party/nanopb/LICENSE.txt",
        "third_party/jerasure/COPYING", "third_party/jerasure/License.txt",
        "third_party/gf-complete/COPYING", "third_party/gf-complete/License.txt",
        "third_party/bluev/LICENSE", "third_party/bluev/third_party/sbc/COPYING.LIB",
        "overlay/vendor/shellui-loader/COPYING", "app/src/third_party/stb/LICENSE",
        "app/src/third_party/thorvg/LICENSE", "app/src/third_party/thorvg/rapidjson/LICENSE",
    };
    for (size_t i = 0; i < sizeof tracked / sizeof *tracked; i++) {
        char *text = read_file(tracked[i]);
        put_fixture(repo, tracked[i], text);
        free(text);
    }
    const char *cached[] = {
        ".deps/src/mbedtls-3.6.4/LICENSE", ".deps/src/zlib-1.3.2/LICENSE",
        ".deps/src/opus-1.6.1/COPYING", ".deps/src/cJSON-1.7.18/LICENSE",
        ".deps/dave/src/libdave/LICENSE", ".deps/dave/src/mlspp/LICENSE",
        ".deps/dave/src/openssl-3.6.5/LICENSE.txt", ".deps/dave/src/json/LICENSE.MIT",
        ".deps/ffmpeg/src/ffmpeg-7.1.1/COPYING.LGPLv2.1",
        ".deps/src/QR-Code-generator-1.8.0/c/qrcodegen.h",
        "app/.deps/src/libwebp-1.4.0/COPYING", "app/.deps/src/harfbuzz-11.2.1/COPYING",
        "app/.deps/ps5-opengl/ps5-opengl-sdk-1.0.0/LICENSE",
        "app/.deps/ps5-opengl/ps5-opengl-sdk-1.0.0/THIRD_PARTY_NOTICES.md",
    };
    const char *sdk_texts[] = {
        "Dear-ImGui.txt", "NanoVG.txt", "OpenGNM-PSBC.txt", "OpenGNM.txt", "SDL2.txt",
        "SPIRV-Headers.txt", "Sokol-Samples.txt", "Sokol.txt", "VK-GL-CTS.txt",
        "Vulkan-Headers.txt", "vecmath.txt", "Mesa/Apache-2.0", "Mesa/BSL-1.0",
        "Mesa/GPL-1.0-or-later", "Mesa/GPL-2.0-only", "Mesa/MIT", "Mesa/SGI-B-2.0",
        "Mesa/exceptions/Linux-Syscall-Note",
    };
    const char *sdk_dir = "app/.deps/ps5-opengl/ps5-opengl-sdk-1.0.0/LICENSES";
    for (size_t i = 0; i < sizeof cached / sizeof *cached; i++)
        put_fixture(repo, cached[i], cached[i]);
    for (size_t i = 0; i < sizeof sdk_texts / sizeof *sdk_texts; i++) {
        char rel[256];
        join_path(rel, sizeof rel, sdk_dir, sdk_texts[i]);
        char text[320];
        int n = snprintf(text, sizeof text, "SDK license body: %s\n", sdk_texts[i]);
        assert(n > 0 && (size_t)n < sizeof text);
        put_fixture(repo, rel, text);
    }

    join_path(runner, sizeof runner, directory, "bundle-frag.sh");
    join_path(pkg, sizeof pkg, directory, "bundle-pkg");
    assert(mkdir(pkg, 0700) == 0);
    FILE *f = fopen(runner, "w");
    assert(f);
    assert(fprintf(f, "set -eu\nroot='%s/app'\napp='%s'\n", repo, pkg) > 0);
    assert(fputs(lic, f) >= 0 && fclose(f) == 0);
    free(source);

    assert(package(runner, directory) == 0);

    join_path(path, sizeof path, pkg, "LICENSE");
    char *lic_text = read_file(path);
    assert(strstr(lic_text, "GNU AFFERO GENERAL PUBLIC LICENSE"));
    free(lic_text);

    join_path(path, sizeof path, pkg, "THIRD_PARTY_NOTICES.txt");
    char *notices = read_file(path);
    const char *must_have[] = {"chiaki-ng", "BlueV", "libsbc", "FFmpeg", "libdave",
                               "shellui-loader", "ThorVG", "RapidJSON", "stb", "mbedTLS"};
    for (size_t i = 0; i < sizeof must_have / sizeof *must_have; i++)
        assert(strstr(notices, must_have[i]));
    for (size_t i = 0; i < sizeof cached / sizeof *cached; i++)
        assert(strstr(notices, cached[i]));
    for (size_t i = 0; i < sizeof sdk_texts / sizeof *sdk_texts; i++) {
        char text[320];
        int n = snprintf(text, sizeof text, "SDK license body: %s\n", sdk_texts[i]);
        assert(n > 0 && (size_t)n < sizeof text);
        assert(strstr(notices, text));
    }
    free(notices);

    // Every cached text, including nested SDK texts, must fail closed when missing or empty.
    for (size_t i = 0; i < sizeof cached / sizeof *cached + sizeof sdk_texts / sizeof *sdk_texts; i++) {
        if (i < sizeof cached / sizeof *cached) {
            join_path(path, sizeof path, repo, cached[i]);
        } else {
            char rel[256];
            join_path(rel, sizeof rel, sdk_dir, sdk_texts[i - sizeof cached / sizeof *cached]);
            join_path(path, sizeof path, repo, rel);
        }
        char *text = read_file(path);
        assert(unlink(path) == 0);
        assert(package(runner, directory) != 0);
        put(path, "");
        assert(package(runner, directory) != 0);
        put(path, text);
        free(text);
    }
    assert(package(runner, directory) == 0);

    // Tracked licences must also fail closed in an otherwise complete fixture.
    join_path(path, sizeof path, repo, "third_party/chiaki-ng/LICENSE");
    assert(unlink(path) == 0 && package(runner, directory) != 0);

}

static void signing_validation(const char *directory)
{
    char *source = read_file("tools/sign-release.sh");
    char *begin = strstr(source, "import os, sys, zipfile\n");
    char *end = begin ? strstr(begin, "\nEOF\n") : NULL;
    assert(begin && end);
    *end = 0;
    char validator[512], generator[512], zip[512];
    join_path(validator, sizeof validator, directory, "validate.py");
    join_path(generator, sizeof generator, directory, "generate.py");
    join_path(zip, sizeof zip, directory, "release.zip");
    put(validator, begin);
    free(source);
    put(generator,
        "import sys, zipfile\n"
        "path, missing, empty = sys.argv[1:]\n"
        "names = ['eboot.bin', 'sce_sys/param.json', 'assets/dcord.elf', 'assets/ps5-discord.elf', 'version.txt',\n"
        " 'LICENSE', 'THIRD_PARTY_NOTICES.txt',\n"
        " 'assets/dcord-overlay.elf', 'assets/dcord-overlay-restart.elf', 'assets/dcord-overlay.build',\n"
        " 'assets/dcord-capture.elf', 'assets/dcord-capture-LICENSE.txt', 'assets/controller-audio.elf',\n"
        " 'firmware/rtl8761bu_fw.bin', 'firmware/LICENCE.rtlwifi_firmware.txt']\n"
        "with zipfile.ZipFile(path, 'w') as z:\n"
        " for index, name in enumerate(names):\n"
        "  if index == int(missing): continue\n"
        "  entry = zipfile.ZipInfo('PPSA99072/' + name)\n"
        "  entry.external_attr = 0o100777 << 16\n"
        "  if name == 'version.txt': data = b'0.5.0'\n"
        "  elif name == 'LICENSE': data = b'GNU AFFERO GENERAL PUBLIC LICENSE\\n'\n"
        "  elif name == 'THIRD_PARTY_NOTICES.txt':\n"
        "   data = b'chiaki-ng BlueV libsbc FFmpeg libdave shellui-loader ThorVG stb\\n'\n"
        "  else: data = b'payload'\n"
        "  if empty == 'bad-lic' and name == 'LICENSE': data = b'MIT\\n'\n"
        "  elif empty == 'bad-notices' and name == 'THIRD_PARTY_NOTICES.txt': data = b'chiaki-ng only\\n'\n"
        "  elif empty.lstrip('-').isdigit() and index == int(empty): data = b''\n"
        "  z.writestr(entry, data)\n");
    assert(python(generator, zip, "-1", "-1") == 0);
    assert(python(validator, zip, "0.5.0", NULL) == 0);
    for (int i = 0; i < 15; i++) {
        char index[16];
        snprintf(index, sizeof index, "%d", i);
        assert(python(generator, zip, index, "-1") == 0);
        assert(python(validator, zip, "0.5.0", NULL) != 0);
        assert(python(generator, zip, "-1", index) == 0);
        assert(python(validator, zip, "0.5.0", NULL) != 0);
    }
    assert(python(generator, zip, "-1", "bad-lic") == 0);
    assert(python(validator, zip, "0.5.0", NULL) != 0);
    assert(python(generator, zip, "-1", "bad-notices") == 0);
    assert(python(validator, zip, "0.5.0", NULL) != 0);
}

static void signing_tag_check(const char *directory)
{
    char *source = read_file("tools/sign-release.sh");
    char *begin = strstr(source, "if git rev-parse ");
    char *end = begin ? strstr(begin, "mkdir -p \"$out\"") : NULL;
    assert(begin && end);
    *end = 0;

    char fakebin[512], fakegit[768], runner[512], cmd[1200];
    join_path(fakebin, sizeof fakebin, directory, "fakegit-bin");
    assert(mkdir(fakebin, 0700) == 0);
    join_path(fakegit, sizeof fakegit, fakebin, "git");
    put_exec(fakegit,
             "#!/usr/bin/env bash\n"
             "if [[ ${1:-} == rev-parse ]]; then exit 1; fi\n"
             "if [[ ${1:-} == ls-remote ]]; then exit \"${FAKE_LS_REMOTE_RC:?}\"; fi\n"
             "exit 1\n");

    join_path(runner, sizeof runner, directory, "tag-check.sh");
    FILE *f = fopen(runner, "w");
    assert(f && fputs("set -euo pipefail\nversion=9.9.9\n", f) >= 0);
    assert(fputs(begin, f) >= 0 && fclose(f) == 0);
    free(source);

    // 0 = tag exists -> must reject; 128 = network/auth error -> must reject; 2 = tag absent -> allow.
    int n = snprintf(cmd, sizeof cmd, "PATH='%s':\"$PATH\" FAKE_LS_REMOTE_RC=0 bash '%s'", fakebin, runner);
    assert(n > 0 && (size_t)n < sizeof cmd);
    assert(run_sh_capture(cmd, NULL) != 0);

    n = snprintf(cmd, sizeof cmd, "PATH='%s':\"$PATH\" FAKE_LS_REMOTE_RC=128 bash '%s'", fakebin, runner);
    assert(n > 0 && (size_t)n < sizeof cmd);
    assert(run_sh_capture(cmd, NULL) != 0);

    n = snprintf(cmd, sizeof cmd, "PATH='%s':\"$PATH\" FAKE_LS_REMOTE_RC=2 bash '%s'", fakebin, runner);
    assert(n > 0 && (size_t)n < sizeof cmd);
    assert(run_sh_capture(cmd, NULL) == 0);
}

static int has_debug_flag(const char *s)
{
    for (const char *p = s; (p = strstr(p, "-g")) != NULL; p += 2) {
        int before_ok = (p == s) || isspace((unsigned char)p[-1]);
        int after_ok = (p[2] == '\0') || isspace((unsigned char)p[2]);
        if (before_ok && after_ok) return 1;
    }
    return 0;
}

static const char *find_line_prefix(const char *haystack, const char *prefix)
{
    size_t plen = strlen(prefix);
    const char *p = haystack;
    while (p && *p) {
        if (strncmp(p, prefix, plen) == 0) return p;
        p = strchr(p, '\n');
        if (p) p++;
    }
    return NULL;
}

static void assert_ps5_compile_flags(const char *out, int stack_protector, int expected)
{
    int seen = 0;
    const char *line = out;
    while (line && *line) {
        const char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        char *copy = strndup(line, len);
        assert(copy);
        if (strstr(copy, "prospero-clang")) {
            seen++;
            assert((strstr(copy, "-fstack-protector-strong") != NULL) == stack_protector);
            assert(strstr(copy, "-Wformat"));
            assert(strstr(copy, "-Wformat-security"));
            assert(!has_debug_flag(copy));
        }
        free(copy);
        line = nl ? nl + 1 : NULL;
    }
    assert(seen == expected);
}

static void makefile_hardening_and_ffmpeg(const char *directory, const char *cwd)
{
    // R0-9: PS5_CXXFLAGS must expand HARDEN after HARDEN is defined.
    char probe[512], cmd[1600];
    join_path(probe, sizeof probe, directory, "probe.mk");
    put(probe, "print-ps5-cxxflags:\n\t@printf '%s\\n' '$(PS5_CXXFLAGS)'\n");

    char *out = NULL;
    int n = snprintf(cmd, sizeof cmd, "make --no-print-directory -f Makefile -f '%s' print-ps5-cxxflags", probe);
    assert(n > 0 && (size_t)n < sizeof cmd);
    assert(run_sh_capture(cmd, &out) == 0);
    assert(strstr(out, "-fstack-protector-strong"));
    assert(strstr(out, "-Wformat=2"));
    assert(strstr(out, "-Wformat-security"));
    free(out);

    // R0-10: capture, overlay, and controller-audio PS5 targets use hardening and omit -g.
    assert(run_sh_capture("make --no-print-directory -C capture -B -n PS5_PAYLOAD_SDK=/fake/sdk build/dcord-capture.elf", &out) == 0);
    // R0-21: the separate -MM pass tracks all four translation units before
    // the original compile/link command. Both compiler invocations retain hardening.
    assert_ps5_compile_flags(out, 1, 2);
    free(out);

    assert(run_sh_capture("make --no-print-directory -C overlay -B -n PS5_PAYLOAD_SDK=/fake/sdk "
                          "build/pt.o build/loader.o build/parent-service.o build/parent-lab.o", &out) == 0);
    assert_ps5_compile_flags(out, 1, 4);
    free(out);

    // ShellUI workers must never import __stack_chk_* through stack protection.
    assert(run_sh_capture("make --no-print-directory -C overlay -B -n PS5_PAYLOAD_SDK=/fake/sdk "
                          "build/dcord-overlay-worker.elf build/pill-lab-worker.elf", &out) == 0);
    assert_ps5_compile_flags(out, 0, 2);
    free(out);

    assert(run_sh_capture("make --no-print-directory -C tools/vpad-probe -B -n PS5_PAYLOAD_SDK=/fake/sdk controller-audio.elf", &out) == 0);
    assert_ps5_compile_flags(out, 1, 1);
    free(out);

    // R0-17: FFmpeg config header and archive prerequisites on objects and link target.
    char ff_dir[512], ff_lib[640], ff_a[768];
    join_path(ff_dir, sizeof ff_dir, directory, "r0-17-ff");
    join_path(ff_lib, sizeof ff_lib, ff_dir, "lib");
    assert(mkdir(ff_dir, 0700) == 0 && mkdir(ff_lib, 0700) == 0);
    join_path(ff_a, sizeof ff_a, ff_lib, "libavcodec.a");
    put(ff_a, "archive");
    join_path(ff_a, sizeof ff_a, ff_lib, "libavutil.a");
    put(ff_a, "archive");

    n = snprintf(cmd, sizeof cmd,
                 "make --no-print-directory -r -R -p -n -f Makefile -f '%s' FFMPEG_PS5='%s' print-ps5-cxxflags",
                 probe, ff_dir);
    assert(n > 0 && (size_t)n < sizeof cmd);
    assert(run_sh_capture(cmd, &out) == 0);

    const char *aacp = find_line_prefix(out, "build/ps5/src/bt/aacp_mic.o:");
    assert(aacp);
    const char *aacp_nl = strchr(aacp, '\n');
    size_t aacp_len = aacp_nl ? (size_t)(aacp_nl - aacp) : strlen(aacp);
    char *aacp_line = strndup(aacp, aacp_len);
    assert(aacp_line && strstr(aacp_line, "build/ffmpeg_config.h"));
    free(aacp_line);

    const char *elf = find_line_prefix(out, "build/dcord.elf:");
    assert(elf);
    const char *elf_nl = strchr(elf, '\n');
    size_t elf_len = elf_nl ? (size_t)(elf_nl - elf) : strlen(elf);
    char *elf_line = strndup(elf, elf_len);
    assert(elf_line && strstr(elf_line, "libavcodec.a") && strstr(elf_line, "libavutil.a") &&
           strstr(elf_line, "build/ffmpeg_config.h"));
    free(elf_line);
    free(out);

    // Run build/ffmpeg_config.h generation in an isolated work directory across absent -> present.
    char work[512], empty_ff[512], link_dst[768], link_src[768], cfg_path[768];
    join_path(work, sizeof work, directory, "r0-17-work");
    join_path(empty_ff, sizeof empty_ff, directory, "r0-17-empty");
    assert(mkdir(work, 0700) == 0 && mkdir(empty_ff, 0700) == 0);
    const char *links[] = {"VERSION", "src", "tools", "fuzz", "third_party"};
    for (size_t i = 0; i < sizeof links / sizeof *links; i++) {
        join_path(link_src, sizeof link_src, cwd, links[i]);
        join_path(link_dst, sizeof link_dst, work, links[i]);
        assert(symlink(link_src, link_dst) == 0);
    }

    n = snprintf(cmd, sizeof cmd,
                 "make --no-print-directory -C '%s' -f '%s/Makefile' FFMPEG_PS5='%s' build/ffmpeg_config.h",
                 work, cwd, empty_ff);
    assert(n > 0 && (size_t)n < sizeof cmd);
    assert(run_sh_capture(cmd, NULL) == 0);
    join_path(cfg_path, sizeof cfg_path, work, "build/ffmpeg_config.h");
    char *cfg = read_file(cfg_path);
    assert(strstr(cfg, "BUILD_HAVE_FFMPEG 0"));
    free(cfg);

    n = snprintf(cmd, sizeof cmd,
                 "make --no-print-directory -C '%s' -f '%s/Makefile' FFMPEG_PS5='%s' build/ffmpeg_config.h",
                 work, cwd, ff_dir);
    assert(n > 0 && (size_t)n < sizeof cmd);
    assert(run_sh_capture(cmd, NULL) == 0);
    cfg = read_file(cfg_path);
    assert(strstr(cfg, "BUILD_HAVE_FFMPEG 1") && strstr(cfg, "-DHAVE_FFMPEG"));
    free(cfg);

    // Re-running with unchanged FFmpeg must keep the file timestamp intact (cmp -s).
    struct timespec old_ts[2] = {{1700000000, 0}, {1700000000, 0}};
    assert(utimensat(AT_FDCWD, cfg_path, old_ts, 0) == 0);
    assert(run_sh_capture(cmd, NULL) == 0);
    struct stat st;
    assert(stat(cfg_path, &st) == 0 && st.st_mtime == 1700000000);

    // Exercise the real release guards without entering any build recipe.
    char preflight[512];
    join_path(preflight, sizeof preflight, directory, "release-preflight.mk");
    char *makefile = read_file("Makefile");
    char *guards = strstr(makefile, "\nrelease:\n");
    assert(guards);
    guards += strlen("\nrelease:\n");
    char *guards_end = strstr(guards, "\t@test -f .deps/firmware/");
    assert(guards_end);
    *guards_end = 0;
    FILE *f = fopen(preflight, "w");
    assert(f && fputs("release-preflight:\n", f) >= 0);
    assert(fputs(guards, f) >= 0 && fclose(f) == 0);
    free(makefile);
    join_path(ff_a, sizeof ff_a, ff_lib, "libdave.a");
    put(ff_a, "archive");
    for (int mask = 0; mask < 4; mask++) {
        const char *archives[] = {"libavcodec.a", "libavutil.a"};
        for (int i = 0; i < 2; i++) {
            join_path(ff_a, sizeof ff_a, ff_lib, archives[i]);
            if (mask & (1 << i)) put(ff_a, "archive");
            else if (access(ff_a, F_OK) == 0) assert(unlink(ff_a) == 0);
        }
        n = snprintf(cmd, sizeof cmd,
                     "make --no-print-directory -f Makefile -f '%s' DAVE_PS5='%s' FFMPEG_PS5='%s' release-preflight",
                     preflight, ff_dir, ff_dir);
        assert(n > 0 && (size_t)n < sizeof cmd);
        assert((run_sh_capture(cmd, &out) == 0) == (mask == 3));
        if (mask != 3) assert(strstr(out, "release: FFmpeg is missing"));
        free(out);

        // Overriding detection must not bypass either archive check.
        n = snprintf(cmd, sizeof cmd,
                     "make --no-print-directory -f Makefile -f '%s' DAVE_PS5='%s' FFMPEG_PS5='%s' FFMPEG_ENABLED=1 release-preflight",
                     preflight, ff_dir, ff_dir);
        assert(n > 0 && (size_t)n < sizeof cmd);
        assert((run_sh_capture(cmd, NULL) == 0) == (mask == 3));

        n = snprintf(cmd, sizeof cmd,
                     "make --no-print-directory -C '%s' -f '%s/Makefile' FFMPEG_PS5='%s' build/ffmpeg_config.h",
                     work, cwd, ff_dir);
        assert(n > 0 && (size_t)n < sizeof cmd);
        assert(run_sh_capture(cmd, NULL) == 0);
        cfg = read_file(cfg_path);
        assert(strstr(cfg, mask == 3 ? "BUILD_HAVE_FFMPEG 1" : "BUILD_HAVE_FFMPEG 0"));
        free(cfg);
    }
    n = snprintf(cmd, sizeof cmd,
                 "make --no-print-directory -f Makefile -f '%s' DAVE_PS5='%s' FFMPEG_PS5='%s' FFMPEG_ENABLED=0 release-preflight",
                 preflight, ff_dir, ff_dir);
    assert(n > 0 && (size_t)n < sizeof cmd);
    assert(run_sh_capture(cmd, &out) != 0);
    assert(strstr(out, "release: FFmpeg is missing"));
    free(out);
}

static void overlay_build_id_regeneration(const char *directory, const char *cwd)
{
    // R0-18: deleting build/dcord-overlay.build must regenerate it without relinking service ELF.
    char root[512], ov[640], ov_build[768], src[768], dst[768], cmd[1200];
    join_path(root, sizeof root, directory, "r0-18");
    join_path(ov, sizeof ov, root, "overlay");
    join_path(ov_build, sizeof ov_build, ov, "build");
    assert(mkdir(root, 0700) == 0 && mkdir(ov, 0700) == 0 && mkdir(ov_build, 0700) == 0);

    const char *parent_links[] = {"src", "tools"};
    for (size_t i = 0; i < 2; i++) {
        join_path(src, sizeof src, cwd, parent_links[i]);
        join_path(dst, sizeof dst, root, parent_links[i]);
        assert(symlink(src, dst) == 0);
    }
    const char *ov_links[] = {"Makefile", "src", "vendor", "tools"};
    for (size_t i = 0; i < 4; i++) {
        join_path3(src, sizeof src, cwd, "overlay", ov_links[i]);
        join_path(dst, sizeof dst, ov, ov_links[i]);
        assert(symlink(src, dst) == 0);
    }

    char svc[896], bid[896], obj[896];
    time_t base = time(NULL);
    const struct { const char *name; time_t offset; } prebuilt[] = {
        {"dcord-overlay-worker.elf", 20},
        {"blob.c", 40},
        {"blob.o", 60},
        {"pt.o", 60},
        {"loader.o", 60},
        {"injector.o", 60},
        {"remote-call.o", 60},
        {"parent-service.o", 60},
        {"dcord-overlay-service.elf", 120},
    };
    for (size_t i = 0; i < sizeof prebuilt / sizeof *prebuilt; i++) {
        join_path(obj, sizeof obj, ov_build, prebuilt[i].name);
        put(obj, "prebuilt");
        struct timespec ts[2] = {{base + prebuilt[i].offset, 0}, {base + prebuilt[i].offset, 0}};
        assert(utimensat(AT_FDCWD, obj, ts, 0) == 0);
    }
    join_path(svc, sizeof svc, ov_build, "dcord-overlay-service.elf");
    join_path(bid, sizeof bid, ov_build, "dcord-overlay.build");
    (void)svc;

    char *out = NULL;
    int n = snprintf(cmd, sizeof cmd, "make --no-print-directory -C '%s' -n PS5_PAYLOAD_SDK=/fake/sdk all", ov);
    assert(n > 0 && (size_t)n < sizeof cmd);
    assert(run_sh_capture(cmd, &out) == 0);
    assert(strstr(out, "dcord-overlay.build"));
    free(out);

    n = snprintf(cmd, sizeof cmd, "make --no-print-directory -C '%s' PS5_PAYLOAD_SDK=/fake/sdk build/dcord-overlay.build", ov);
    assert(n > 0 && (size_t)n < sizeof cmd);
    assert(run_sh_capture(cmd, NULL) == 0);

    char *id = read_file(bid);
    assert(strlen(id) == 16);
    for (int i = 0; i < 16; i++)
        assert(isxdigit((unsigned char)id[i]));
    assert(unlink(bid) == 0);
    assert(run_sh_capture(cmd, NULL) == 0);
    char *id2 = read_file(bid);
    assert(strcmp(id, id2) == 0);
    free(id);
    free(id2);
}

static void dep_fetch_and_stamp_checks(const char *directory)
{
    // R0-19: verify .part before mv in download scripts and detect stale SDK in tools/deps.sh.
    char fakebin[512], fakecurl[640], marker[640], cmd[1600];
    join_path(fakebin, sizeof fakebin, directory, "r0-19-bin");
    assert(mkdir(fakebin, 0700) == 0);
    join_path(fakecurl, sizeof fakecurl, fakebin, "curl");
    put_exec(fakecurl,
             "#!/usr/bin/env bash\n"
             "args=\"$*\"\n"
             "out=''\n"
             "while [[ $# -gt 0 ]]; do\n"
             "  if [[ $1 == -o ]]; then out=$2; shift 2; else shift; fi\n"
             "done\n"
             "if [[ -n ${FAKE_CURL_MARKER:-} ]]; then printf '%s\\n' \"$args\" >> \"$FAKE_CURL_MARKER\"; fi\n"
             "if [[ -n ${FAKE_CURL_RC:-} ]]; then exit \"$FAKE_CURL_RC\"; fi\n"
             "printf '%s' \"${FAKE_CURL_BODY:-bad}\" > \"$out\"\n");

    // 1. tools/ffmpeg/build.sh: bad download must fail without publishing final tarball or leaving .part.
    char ff_out[512], ff_sdk[512], ff_tar[768], ff_part[768];
    join_path(ff_out, sizeof ff_out, directory, "r0-19-ff-out");
    join_path(ff_sdk, sizeof ff_sdk, directory, "r0-19-sdk");
    assert(mkdir(ff_sdk, 0700) == 0);
    int n = snprintf(cmd, sizeof cmd,
                     "PATH='%s':\"$PATH\" FAKE_CURL_BODY=corrupt bash tools/ffmpeg/build.sh '%s' '%s'",
                     fakebin, ff_sdk, ff_out);
    assert(n > 0 && (size_t)n < sizeof cmd);
    assert(run_sh_capture(cmd, NULL) != 0);
    join_path(ff_tar, sizeof ff_tar, ff_out, "dl/ffmpeg-7.1.1.tar.xz");
    join_path(ff_part, sizeof ff_part, ff_out, "dl/ffmpeg-7.1.1.tar.xz.part");
    assert(access(ff_tar, F_OK) != 0 && access(ff_part, F_OK) != 0);

    // 2. fetch() in tools/dave/build.sh, app/tools/build-deps.sh, tools/deps.sh: verify before publish.
    const char *scripts[] = {"tools/dave/build.sh", "app/tools/build-deps.sh", "tools/deps.sh"};
    const char *good_sha = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"; // sha256("abc")
    for (size_t i = 0; i < 3; i++) {
        char *src = read_file(scripts[i]);
        char *fn = strstr(src, "fetch() {");
        assert(fn);
        char *end = strstr(fn, "\n}\n");
        assert(end);
        end[2] = '\0';

        char runner[512], dest[640], part[640];
        n = snprintf(runner, sizeof runner, "%s/r0-19-fetch-%zu.sh", directory, i);
        assert(n > 0 && (size_t)n < sizeof runner);
        n = snprintf(dest, sizeof dest, "%s/r0-19-dest-%zu.bin", directory, i);
        assert(n > 0 && (size_t)n < sizeof dest);
        n = snprintf(part, sizeof part, "%s.part", dest);
        assert(n > 0 && (size_t)n < sizeof part);

        FILE *f = fopen(runner, "w");
        assert(f && fputs("set -euo pipefail\n", f) >= 0 && fputs(fn, f) >= 0);
        assert(fprintf(f, "\nfetch http://example.invalid/x '%s' '%s'\n", good_sha, dest) > 0);
        assert(fclose(f) == 0);
        free(src);

        n = snprintf(cmd, sizeof cmd, "PATH='%s':\"$PATH\" FAKE_CURL_BODY=corrupt bash '%s'", fakebin, runner);
        assert(n > 0 && (size_t)n < sizeof cmd);
        assert(run_sh_capture(cmd, NULL) != 0);
        assert(access(dest, F_OK) != 0 && access(part, F_OK) != 0);

        n = snprintf(cmd, sizeof cmd, "PATH='%s':\"$PATH\" FAKE_CURL_BODY=abc bash '%s'", fakebin, runner);
        assert(n > 0 && (size_t)n < sizeof cmd);
        assert(run_sh_capture(cmd, NULL) == 0);
        assert(access(dest, F_OK) == 0 && access(part, F_OK) != 0);
    }

    // 3. tools/deps.sh: existing prospero-clang with missing or stale .sha256 must trigger SDK fetch.
    char dep_root[512], dep_tools[640], dep_script[768], sdk_bin[768], clang_bin[896], stamp[768];
    join_path(dep_root, sizeof dep_root, directory, "r0-19-deps");
    join_path(dep_tools, sizeof dep_tools, dep_root, "tools");
    join_path(dep_script, sizeof dep_script, dep_tools, "deps.sh");
    join_path(sdk_bin, sizeof sdk_bin, dep_root, ".deps/ps5-payload-sdk/bin");
    join_path(clang_bin, sizeof clang_bin, sdk_bin, "prospero-clang");
    join_path(stamp, sizeof stamp, dep_root, ".deps/ps5-payload-sdk/.sha256");
    join_path(marker, sizeof marker, directory, "r0-19-curl.log");

    assert(mkdir(dep_root, 0700) == 0 && mkdir(dep_tools, 0700) == 0);
    char d1[640], d2[640];
    join_path(d1, sizeof d1, dep_root, ".deps");
    join_path(d2, sizeof d2, d1, "ps5-payload-sdk");
    assert(mkdir(d1, 0700) == 0 && mkdir(d2, 0700) == 0 && mkdir(sdk_bin, 0700) == 0);
    char *deps_src = read_file("tools/deps.sh");
    put_exec(dep_script, deps_src);
    free(deps_src);
    put_exec(clang_bin, "#!/bin/sh\nexit 0\n");

    // Missing stamp: must invoke curl for ps5-payload-sdk.zip.
    n = snprintf(cmd, sizeof cmd,
                 "PATH='%s':\"$PATH\" FAKE_CURL_MARKER='%s' FAKE_CURL_RC=9 bash '%s'",
                 fakebin, marker, dep_script);
    assert(n > 0 && (size_t)n < sizeof cmd);
    assert(run_sh_capture(cmd, NULL) != 0);
    char *log = read_file(marker);
    assert(strstr(log, "ps5-payload-sdk.zip"));
    free(log);
    assert(unlink(marker) == 0);

    // Stale stamp: must still invoke curl for ps5-payload-sdk.zip.
    put(stamp, "0000000000000000000000000000000000000000000000000000000000000000\n");
    assert(run_sh_capture(cmd, NULL) != 0);
    log = read_file(marker);
    assert(strstr(log, "ps5-payload-sdk.zip"));
    free(log);
    assert(unlink(marker) == 0);

    // Matching stamp: skips SDK download and moves on to mbedtls.
    put(stamp, "8cfbc7cd5811e719eb4f0c47eea668d3dc7b40bc8ab11c4a5031d40c23ec02da\n");
    assert(run_sh_capture(cmd, NULL) != 0);
    log = read_file(marker);
    assert(!strstr(log, "ps5-payload-sdk.zip") && strstr(log, "mbedtls-3.6.4"));
    free(log);
}

int main(void)
{
    // Isolate child make checks from a parent `make -j test` jobserver/flags.
    unsetenv("MAKEFLAGS");
    unsetenv("MFLAGS");
    unsetenv("MAKELEVEL");

    char cwd[512];
    assert(getcwd(cwd, sizeof cwd));

    char *makefile = read_file("Makefile");
    char *recipe = strstr(makefile, "\nrelease:\n");
    assert(recipe);
    char *end = strstr(recipe, "\nall:");
    assert(end);
    *end = 0;
    char *clean = strstr(recipe, "$(MAKE) -C overlay clean");
    char *build = strstr(recipe, "$(MAKE) -C overlay PS5_PAYLOAD_SDK=$(abspath $(SDK)) all");
    char *test = strstr(recipe, "$(MAKE) -C overlay test");
    char *app = strstr(recipe, "cd app && RELEASE=1 $(MAKE)");
    assert(clean && build && test && app && clean < build && build < test && test < app);
    free(makefile);

    char *script = read_file("app/tools/build.sh");
    char *begin = strstr(script, "# The in-game overlay service");
    assert(begin);
    end = strstr(begin, "# Build the helper from current sources");
    assert(end);
    *end = 0;
    char directory[] = "/tmp/dcord-release-test-XXXXXX";
    assert(mkdtemp(directory));
    char path[512], runner[512];
    const char *folders[] = {"app", "overlay", "overlay/build", "package"};
    for (size_t i = 0; i < sizeof folders / sizeof *folders; i++) {
        join_path(path, sizeof path, directory, folders[i]);
        assert(mkdir(path, 0700) == 0);
    }
    join_path(runner, sizeof runner, directory, "package.sh");
    FILE *f = fopen(runner, "w");
    assert(strstr(begin, "make -C \"$root/../overlay\" all PS5_PAYLOAD_SDK="));
    assert(f && fputs("set -eu\nroot=\"$1/app\"\napp=\"$1/package\"\n"
                      "make() { printf '%s\\n' \"$*\" >>\"$root/../overlay-make.log\"; }\n", f) >= 0);
    assert(fputs(begin, f) >= 0 && fclose(f) == 0);
    free(script);

    const char *inputs[] = {"dcord-overlay-service.elf", "dcord-overlay-restart.elf", "dcord-overlay.build"};
    const char *outputs[] = {"dcord-overlay.elf", "dcord-overlay-restart.elf", "dcord-overlay.build"};
    const char *contents[] = {"current service", "current restart", "current build id"};
    assert(package(runner, directory) != 0);
    for (int missing = 0; missing < 3; missing++) {
        for (int i = 0; i < 3; i++) {
            join_path3(path, sizeof path, directory, "overlay/build", inputs[i]);
            put(path, contents[i]);
        }
        join_path3(path, sizeof path, directory, "overlay/build", inputs[missing]);
        assert(unlink(path) == 0);
        assert(package(runner, directory) != 0);
        put(path, ""); // Empty artifacts also fail closed.
        assert(package(runner, directory) != 0);
    }
    for (int i = 0; i < 3; i++) {
        join_path3(path, sizeof path, directory, "overlay/build", inputs[i]);
        put(path, contents[i]);
    }
    assert(package(runner, directory) == 0);
    for (int i = 0; i < 3; i++) {
        join_path3(path, sizeof path, directory, "package/assets", outputs[i]);
        char *copied = read_file(path);
        assert(!strcmp(copied, contents[i]));
        free(copied);
        assert(unlink(path) == 0);
        join_path3(path, sizeof path, directory, "overlay/build", inputs[i]);
        assert(unlink(path) == 0);
    }
    join_path(path, sizeof path, directory, "overlay-make.log");
    char *invocations = read_file(path);
    assert(strstr(invocations, "/overlay all PS5_PAYLOAD_SDK="));
    free(invocations);

    required_release_files(directory);
    license_bundle_packaging(directory);
    signing_validation(directory);
    signing_tag_check(directory);
    makefile_hardening_and_ffmpeg(directory, cwd);
    overlay_build_id_regeneration(directory, cwd);
    dep_fetch_and_stamp_checks(directory);
    remove_fixture(directory);
    puts("release: build flags, ffmpeg/overlay deps, license bundle, fetch checks, and signing OK");
    return 0;
}
