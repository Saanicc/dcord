// SPDX-License-Identifier: AGPL-3.0-or-later
#define _POSIX_C_SOURCE 200809L
#include "../src/pcm_clients.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "socket_deadline.h"

static void pair(int fds[2])
{
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
}

int main(void)
{
    pcm_clients c = PCM_CLIENTS_INIT;
    int app[2], usb[2], next[2], busy[2];
    pair(app);
    pair(usb);
    pair(next);
    pair(busy);
    assert(pcm_clients_take(&c, app[0], 0) == 1);
    assert(pcm_clients_take(&c, usb[0], 1) == 1);
    assert(c.app.fd == app[0] && c.controller.fd == usb[0]);
    // Each direction keeps its own sample/frame boundary; draining one never reads the other.
    pcm_clients_sent(&c.app, 1);
    pcm_clients_sent(&c.controller, 2);
    assert(pcm_clients_playback_padding(&c.app) == 3);
    assert(pcm_clients_playback_padding(&c.controller) == 2);
    assert(send(app[1], "stale", 5, 0) == 5);
    assert(send(usb[1], "voice", 5, 0) == 5);
    pcm_clients_discard(&c.app);
    assert(c.app.mic_phase == 1 && c.controller.mic_phase == 0);
    char bytes[32];
    assert(test_recv_deadline(app[0], bytes, sizeof bytes, MSG_DONTWAIT) < 0 &&
           (errno == EAGAIN || errno == EWOULDBLOCK));
    assert(test_recv_deadline(c.controller.fd, bytes, 5, MSG_WAITALL) == 5 && memcmp(bytes, "voice", 5) == 0);
    assert(pcm_clients_take(&c, busy[0], 1) == -1);
    assert(c.app.fd == app[0] && c.controller.fd == usb[0]);
    close(busy[0]);
    close(busy[1]);
    assert(pcm_clients_take(&c, next[0], 0) == 1);
    assert(c.app.mic_phase == 0 && c.app.playback_phase == 0);
    assert(c.controller.playback_phase == 2);
    assert(test_recv_deadline(app[1], bytes, sizeof bytes, 0) == 0);
    close(app[1]);
    pcm_clients_drop(&c, 1);
    assert(c.app.fd == next[0] && c.controller.fd == -1);
    assert(test_recv_deadline(usb[1], bytes, sizeof bytes, 0) == 0);
    close(usb[1]);
    assert(send(next[1], "fresh", 5, 0) == 5);
    assert(test_recv_deadline(c.app.fd, bytes, 5, MSG_WAITALL) == 5 && memcmp(bytes, "fresh", 5) == 0);
    pcm_clients_drop(&c, 0);
    close(next[1]);

    pair(app);
    pair(usb);
    assert(pcm_clients_take(&c, app[0], 0) == 1);
    assert(pcm_clients_take(&c, usb[0], 1) == 1);
    close(app[1]);
    pcm_clients_discard(&c.app);
    assert(c.app.fd == -1 && c.controller.fd == usb[0]);
    pcm_clients_drop(&c, 1);
    close(usb[1]);
    assert(c.app.fd == -1 && c.controller.fd == -1);

    // More than the old 8 * 4096 byte limit must be drained before reselection.
    pair(app);
    pair(usb);
    assert(pcm_clients_take(&c, app[0], 0) == 1);
    assert(pcm_clients_take(&c, usb[0], 1) == 1);
    char backlog[65539];
    memset(backlog, 0x5a, sizeof backlog);
    int room = 2 * (int)sizeof backlog;
    assert(setsockopt(app[1], SOL_SOCKET, SO_SNDBUF, &room, sizeof room) == 0);
    assert(send(app[1], backlog, sizeof backlog, MSG_DONTWAIT) == sizeof backlog);
    pcm_clients_discard(&c.app);
    assert(c.app.mic_phase == 1 && c.controller.fd == usb[0]);
    assert(test_recv_deadline(c.app.fd, bytes, sizeof bytes, MSG_DONTWAIT) < 0 &&
           (errno == EAGAIN || errno == EWOULDBLOCK));
    pcm_clients_drop(&c, 1);
    assert(c.app.mic_phase == 1); // Controller disconnect cannot reset the app parser.
    pcm_clients_drop(&c, 0);
    close(app[1]);
    close(usb[1]);
    puts("PCM clients: simultaneous sockets, independent mic/stereo phases, busy rejection, "
         "replacement, disconnect and >32 KiB drain passed");
    return 0;
}
