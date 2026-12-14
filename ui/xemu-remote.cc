/*
 * Copyright (c) 2026 Skitzelles - part of xemu for Xbox Dev Mode (github.com/skitzellez/xemu-uwp). GPL-2.0-or-later.
 *
 * Remote play: Game Vault starts a game with "remote=<port>.<token>" when a linked phone (Game Vault for Android /
 * iPhone, FROM XBOX) asked for it. xemu then listens for that phone (gvrp_host.cpp, protocol 1 in Game Vault's
 * remote-stream/PROTOCOL.md), sends it the picture the D3D12 presenter reads back each frame, and takes the phone's
 * controller as player 1 next to the TV's.
 */

#include "gvrp_host.h"

#include <stdint.h>
#include <string.h>

#include "d3d12-presenter-compat.h"

extern "C" {
void uwp_log(const char *fmt, ...);
bool xemu_remote_start(const char *arg);
bool xemu_remote_pad(uint32_t *buttons, int16_t *axis);
bool xemu_remote_quit_requested(void);
void xemu_remote_stop(void);
bool xemu_remote_phone_connected(void);
}

static bool started;

static void remote_log(const char *line)
{
    uwp_log("%s", line);
}

/* "<port>.<token>": a port of 1024-65535 and 32 hex characters */
bool xemu_remote_start(const char *arg)
{
    const char *dot = arg ? strchr(arg, '.') : NULL;
    if (!dot || started) {
        return false;
    }
    int port = 0;
    for (const char *c = arg; c < dot; c++) {
        if (*c < '0' || *c > '9' || port > 65535) {
            return false;
        }
        port = port * 10 + (*c - '0');
    }
    const char *token = dot + 1;
    bool ok = port >= 1024 && port <= 65535 && strlen(token) == 32;
    for (const char *c = token; ok && *c; c++) {
        ok = (*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f');
    }
    if (!ok) {
        uwp_log("remote play: link value refused");
        return false;
    }
    gvrp_set_log(remote_log);
    started = gvrp_start(port, token);
    uwp_log("remote play: %s on port %d", started ? "waiting for the phone" : "could not listen", port);
    return started;
}

/* The phone's controller in xemu's terms (ui/xemu-input.h): false while no phone is connected */
bool xemu_remote_pad(uint32_t *buttons, int16_t *axis)
{
    gvrp_pad_state p;
    if (!started || !gvrp_pad(&p)) {
        return false;
    }
    /* PROTOCOL.md bits -> CONTROLLER_BUTTON_*: A B X Y, LB = White, RB = Black, View = Back, Menu = Start,
     * stick presses, d-pad */
    static const struct { int from; uint32_t to; } map[] = {
        {0, 1u << 0}, {1, 1u << 1}, {2, 1u << 2}, {3, 1u << 3}, {4, 1u << 10}, {5, 1u << 11},
        {6, 1u << 8}, {7, 1u << 9}, {8, 1u << 12}, {9, 1u << 13},
        {10, 1u << 5}, {11, 1u << 7}, {12, 1u << 4}, {13, 1u << 6},
    };
    uint32_t b = 0;
    for (const auto &m : map) {
        if (p.buttons & (1u << m.from)) {
            b |= m.to;
        }
    }
    *buttons = b;
    /* CONTROLLER_AXIS_*: LTRIG, RTRIG, LSTICK_X, LSTICK_Y, RSTICK_X, RSTICK_Y (up is +, as on the phone) */
    axis[0] = (int16_t)(p.lt * 32767 / 255);
    axis[1] = (int16_t)(p.rt * 32767 / 255);
    axis[2] = p.lx;
    axis[3] = p.ly;
    axis[4] = p.rx;
    axis[5] = p.ry;
    return true;
}

bool xemu_remote_quit_requested(void)
{
    return started && gvrp_quit_requested();
}

void xemu_remote_stop(void)
{
    if (started) {
        started = false;
        gvrp_stop();
    }
}

/* a phone is connected now (ui/xemu-input.c makes it player 1 when no controller is) */
bool xemu_remote_phone_connected(void)
{
    return started && gvrp_active();
}

/* the D3D12 presenter's stream hooks (d3d12-presenter-compat.h) */
bool xemu_stream_is_active(void)
{
    return (started && gvrp_active()) || xemu_uwp_latency_probe == 1;
}

bool xemu_stream_wants_frame(void)
{
    return (started && gvrp_wants_frame()) || xemu_uwp_latency_probe == 1;
}

void xemu_stream_submit_bgra_borrowed(const uint8_t *bgra, int width, int height, int pitch, int64_t capture_us,
                                      XemuStreamFrameRelease release, void *opaque)
{
    if (started && gvrp_wants_frame()) {
        gvrp_frame_bgra(bgra, width, height, pitch);
    }
    if (xemu_uwp_latency_probe == 1) {
        xemu_latency_probe_frame(bgra, width, height, pitch, capture_us);
    }
    release(opaque);
}
