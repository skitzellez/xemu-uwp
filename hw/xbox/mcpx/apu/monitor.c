/*
 * QEMU MCPX Audio Processing Unit implementation
 *
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "apu_int.h"

#ifdef XEMU_UWP
void uwp_log(const char *fmt, ...);
#define UWP_MARK(s) uwp_log("apu monitor: %s", s)
#else
#define UWP_MARK(s)
#endif

void mcpx_apu_monitor_init(MCPXAPUState *d, Error **errp)
{
    SDL_AudioSpec spec = {
        .freq = 48000,
        .format = SDL_AUDIO_S16LE,
        .channels = 2,
    };

    d->monitor.stream = NULL;

#ifdef XEMU_UWP
    /*
     * On WinRT, starting SDL audio or opening a device from this (QEMU)
     * thread never returns, so the UI thread opens the stream before QEMU
     * starts (ui/xemu.c) with this same spec; use that one.
     */
    extern SDL_AudioStream *xemu_uwp_audio_stream;
    d->monitor.stream = xemu_uwp_audio_stream;
    UWP_MARK(d->monitor.stream ? "using UI-thread audio stream" : "no audio stream");
    if (d->monitor.stream == NULL) {
        return; /* run silently; every other use checks monitor.stream */
    }
#else
    if (!SDL_Init(SDL_INIT_AUDIO)) {
        error_setg(errp, "SDL_Init failed: %s", SDL_GetError());
        return;
    }

    d->monitor.stream = SDL_OpenAudioDeviceStream(
        SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
#endif
    if (d->monitor.stream == NULL) {
        error_setg(errp, "SDL_OpenAudioDeviceStream failed: %s",
                   SDL_GetError());
        return;
    }

    SDL_AudioDeviceID dev = SDL_GetAudioStreamDevice(d->monitor.stream);

    SDL_AudioSpec dev_spec;
    int dev_buf_frames = 0;
    int dev_drain_bytes = 0;
    if (SDL_GetAudioDeviceFormat(dev, &dev_spec, &dev_buf_frames)) {
        dev_drain_bytes = dev_buf_frames * spec.channels *
                          SDL_AUDIO_BYTESIZE(spec.format) *
                          spec.freq / dev_spec.freq;
    }
    int frame_bytes = sizeof(d->monitor.frame_buf);
    int drain = MAX(dev_drain_bytes, frame_bytes);
    d->monitor.queued_bytes_low = drain;
    d->monitor.queued_bytes_high = 3 * drain;
#ifdef XEMU_UWP
    /*
     * The stream has no SDL device behind it; the XAudio2 feeder takes
     * 4 KiB (~21 ms) chunks, so keep two to four chunks queued.
     */
    d->monitor.queued_bytes_low = 8192;
    d->monitor.queued_bytes_high = 16384;
#endif

    SDL_ResumeAudioDevice(dev);
}

void mcpx_apu_monitor_finalize(MCPXAPUState *d)
{
    if (d->monitor.stream) {
        SDL_DestroyAudioStream(d->monitor.stream);
    }
}

void mcpx_apu_monitor_frame(MCPXAPUState *d)
{
    if ((d->ep_frame_div + 1) % 8) {
        return;
    }

#ifdef XEMU_UWP
    {
        /* Game Vault remote play: the same sound to a linked phone (ui/gvrp_host.cpp; nothing without a phone) */
        extern void gvrp_audio(const void *data, size_t bytes, int is_float, unsigned rate);
        gvrp_audio(d->monitor.frame_buf, sizeof(d->monitor.frame_buf), 0, 48000);
    }
#endif
    if (d->monitor.stream) {
        float vu = pow(fmax(0.0, fmin(g_config.audio.volume_limit, 1.0)), M_E);
        SDL_SetAudioStreamGain(d->monitor.stream, vu);
        SDL_PutAudioStreamData(d->monitor.stream, d->monitor.frame_buf,
                            sizeof(d->monitor.frame_buf));
    }

    memset(d->monitor.frame_buf, 0, sizeof(d->monitor.frame_buf));
}
