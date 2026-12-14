/* Copyright (c) 2026 Skitzelles - part of Game Vault, https://github.com/skitzellez/xbox-game-vault
 * Licence: GPL-2.0-or-later (it is built into RetroArch for Game Vault and our xemu, both GPL).
 * The master copy is remote-stream/host/ in the Game Vault source; this one is copied in for the build.
 *
 * Game Vault remote play, the emulator's side (remote-stream/PROTOCOL.md): waits for the phone Game Vault sent here,
 * turns each finished picture into H.264 with the console's hardware encoder and sends it, and hands back the
 * phone's controller. One phone at a time. Everything heavy runs on the GPU and on the library's own threads; the
 * calls below are cheap and never wait for the network.
 *
 * Use:
 *   gvrp_start(port, token)        once, when the launch link carries remote=<port>.<token>
 *   gvrp_frame_d3d11(dev, ctx, t)  after the frame is drawn, before Present, on the thread that draws
 *   gvrp_pad(&p)                   when reading controllers: the phone's controller as player 1
 *   gvrp_quit_requested()          the phone asked to close the game
 *   gvrp_stop()                    when the game closes
 * The D3D11 device must be made with D3D11_CREATE_DEVICE_VIDEO_SUPPORT (the hardware encoder and the colour
 * conversion use it); the library turns on its multithread protection.
 */
#ifndef GVRP_HOST_H
#define GVRP_HOST_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PROTOCOL.md PAD: buttons bits 0 A, 1 B, 2 X, 3 Y, 4 LB, 5 RB, 6 View, 7 Menu, 8 LS, 9 RS, 10 up, 11 down,
 * 12 left, 13 right; sticks -32768..32767 with up positive; triggers 0..255 */
typedef struct gvrp_pad_state {
   uint16_t buttons;
   uint8_t lt, rt;
   int16_t lx, ly, rx, ry;
} gvrp_pad_state;

/* Starts listening on the port for the phone with this token (32 hex characters). The phone has 20 s to come;
 * after that the game goes on without it. False when the port cannot be opened. */
bool gvrp_start(int port, const char *token);

/* The picture of this frame: a BGRA or RGBA texture (the back buffer is fine). Scaled to the stream's size and
 * converted on the GPU; skipped while no phone is connected or the encoder is still busy with the last frame. */
void gvrp_frame_d3d11(void *d3d11_device, void *d3d11_context, void *d3d11_texture2d);

/* A line for the remote play log (from the emulator) */
void gvrp_log(const char *line);

/* A frame would be taken now: a renderer that must read its picture back (OpenGL, D3D12) asks first */
bool gvrp_wants_frame(void);

/* The picture of this frame from memory: RGBA8 rows (stride bytes apart), bottom row first when bottom_up */
void gvrp_frame_rgba(const void *pixels, int w, int h, int stride, int bottom_up);

/* The same with B G R A bytes, top row first (xemu's D3D12 presenter reads its picture back) */
void gvrp_frame_bgra(const void *bgra, int width, int height, int pitch);

/* The game's sound as it goes to the speakers: interleaved stereo, float (is_float) or signed 16-bit, at rate Hz.
 * Sent to the phone as 16-bit PCM in 10 ms messages; nothing while no phone is connected. */
void gvrp_audio(const void *data, size_t bytes, int is_float, unsigned rate);

/* The phone's controller; false (and all released) when no phone is connected or it went quiet for 2 s */
bool gvrp_pad(gvrp_pad_state *out);

/* The phone pressed back twice: close the game as if quit on the TV */
bool gvrp_quit_requested(void);

/* A phone is connected and being sent pictures */
bool gvrp_active(void);

/* Ends the stream (END "closed" to the phone) and frees everything */
void gvrp_stop(void);

/* Where the library writes its log lines (first occurrence of each kind; never the phone's address) */
void gvrp_set_log(void (*log)(const char *line));

#ifdef __cplusplus
}
#endif

#endif
