// SPDX-License-Identifier: AGPL-3.0-or-later
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <sys/stat.h>
#include <unistd.h>
#include "../third_party/bluev/src/core/bluetooth/realtek_firmware.cpp"
#include "../third_party/bluev/src/platform/posix/file_bond_store.cpp"
#include "../src/bt/hfp_sdp.hpp"

using namespace bluev;
namespace bluev { void logLine(const char*, ...) {} }
static void firmwareWalker()
{
    // Synthetic v1, one patch, project 14 (rtl8761bu), then an unknown extension.
    // Linux walk consumes opcode 7, length 2, data 0xbb, then skips 0xaa
    // and 0x00 before reading the preceding project-ID instruction.
    std::vector<std::uint8_t> image(26);
    std::memcpy(image.data(), "Realtech", 8);
    putLe16(image.data() + 12, 1);
    putLe16(image.data() + 14, 1);
    putLe16(image.data() + 16, 4);
    image[18] = 22;
    image.insert(image.end(), {0xff, 14, 1, 0, 0x00, 0xaa, 0xbb, 2, 7, 0x51, 4, 0xfd, 0x77});
    std::vector<std::uint8_t> out;
    std::string why;
    assert(realtekImage(image, {}, {0x8761, 0, 0}, out, why) && out.size() == 4);
    image[image.size() - 6] = 255; // extension exceeds available data
    assert(!realtekImage(image, {}, {0x8761, 0, 0}, out, why));
}
static void privateAtomicBond()
{
    char directory[] = "/tmp/w3-bt-bonds-XXXXXX";
    assert(mkdtemp(directory));
    FileBondStore store(directory);
    BondKey key{}; key.have = true; key.peer = {1, 2, 3, 4, 5, 6}; key.key.fill(0xab);
    BdAddr local{6, 5, 4, 3, 2, 1};
    const auto mask = umask(0);
    assert(store.saveKey(local, key));
    const std::string path = std::string(directory) + "/bond-010203040506-060504030201.key";
    struct stat before{}, after{};
    assert(stat(path.c_str(), &before) == 0 && (before.st_mode & 0777) == 0600);
    // An open reader must retain the complete old inode during replacement.
    FILE* old = fopen(path.c_str(), "rb"); assert(old);
    key.key.fill(0xcd); assert(store.saveKey(local, key));
    assert(stat(path.c_str(), &after) == 0 && before.st_ino != after.st_ino);
    unsigned char bytes[23]; assert(fread(bytes, 1, 23, old) == 23 && bytes[6] == 0xab);
    fclose(old);
    BondKey loaded{};
    assert(store.loadKey(local, key.peer, loaded) && loaded.key[0] == 0xcd);
    assert((after.st_mode & 0777) == 0600);
    umask(mask); unlink(path.c_str()); rmdir(directory);
}
static void continuedSdp()
{
    HfpSdpReply reply;
    const std::vector<std::uint8_t> first{7, 0, 1, 0, 8, 0, 4, 0x35, 5, 0x19, 0, 1, 0xaa};
    const std::vector<std::uint8_t> second{7, 0, 2, 0, 6, 0, 3, 3, 8, 7, 0};
    assert(reply.append(first, 1) && reply.channel() == 0);
    const std::vector<std::uint8_t> stalled{7, 0, 2, 0, 4, 0, 0, 1, 0xaa};
    assert(!reply.append(stalled, 2)); // No attributes added, even with a valid token.
    assert(!reply.append(second, 3)); // mismatched transaction
    assert(reply.append(second, 2) && reply.channel() == 7);
    // Split a valid descriptor over three replies carrying the same token.
    HfpSdpReply repeated;
    assert(repeated.append({7,0,1,0,6,0,2,0x35,5,1,0xaa}, 1));
    assert(repeated.append({7,0,2,0,6,0,2,0x19,0,1,0xaa}, 2));
    auto final = second;final[2] = 3;
    assert(repeated.append(final, 3) && repeated.channel() == 7);
    HfpSdpReply oversized; oversized.attributes.resize(4096);
    assert(!oversized.append(second, 2));
    HfpSdpReply malformed; malformed.attributes = {0x35, 6, 0x19, 0, 3, 8, 7};
    assert(malformed.channel() == 0);
    HfpSdpReply string; string.attributes = {0x25, 5, 0x19, 0, 3, 8, 7};
    assert(string.channel() == 0); // bytes inside a string are not protocol descriptors
}
int main()
{
    firmwareWalker(); privateAtomicBond(); continuedSdp();
    puts("PASS: firmware extensions, private atomic bonds, bounded continued SDP");
}
