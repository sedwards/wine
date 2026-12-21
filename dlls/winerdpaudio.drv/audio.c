/*
 * Native headless RDP render endpoint.
 * WoW64 marshaling adapted from Wine's ALSA driver:
 * Copyright 2021-2022 Huw Davies
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#if 0
#pragma makedep unix
#endif
#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "ntstatus.h"
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "initguid.h"
#include "mmdeviceapi.h"
#include "wine/debug.h"
#include "wine/unixlib.h"
#include "../mmdevapi/unixlib.h"
#include "../winerdp.drv/audio_ipc.h"

WINE_DEFAULT_DEBUG_CHANNEL(rdpaudio);

static ULONG_PTR zero_bits;
static const REFERENCE_TIME def_period = 200000, min_period = 200000;

struct rdp_stream
{
    pthread_mutex_t lock;
    HANDLE thread, event;
    BOOL started, quit, floating;
    DWORD flags;
    UINT rate, channels, bits, align, capacity, head, held, reserved, remainder;
    UINT64 consumed;
    BYTE *ring, *buffer;
    float volume[8], mix[2][8];
    int fd;
    struct sockaddr_un addr;
};

static struct rdp_stream *get_stream(stream_handle handle)
{
    return (void *)(ULONG_PTR)handle;
}

static NTSTATUS noop(void *args) { return STATUS_SUCCESS; }

static BOOL get_address(struct sockaddr_un *addr)
{
    const char *path = getenv("WINE_RDP_AUDIO_SOCKET");
    char parent[sizeof(addr->sun_path)], *slash;
    struct stat st;

    if (!path || !*path)
    {
        TRACE("No RDP audio socket configured; using clocked silent playback\n");
        return FALSE;
    }
    if (path[0] != '/' || strlen(path) >= sizeof(addr->sun_path) || path[strlen(path) - 1] == '/')
    {
        WARN("Invalid RDP audio socket path; forwarding disabled\n");
        return FALSE;
    }
    strcpy(parent, path);
    slash = strrchr(parent, '/');
    *slash = 0;
    if (!*parent || lstat(parent, &st) || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0077))
    {
        WARN("RDP audio socket requires a private directory owned by the Wine user; forwarding disabled\n");
        return FALSE;
    }
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    strcpy(addr->sun_path, path);
    return TRUE;
}

static NTSTATUS rdp_test_connect(void *args)
{
    struct test_connect_params *p = args;
    /* The virtual endpoint has its own clock. Transport configuration
     * controls delivery only, not whether the device exists. MMDevAPI
     * selects this driver for RDP sessions or an explicit registry choice. */
    p->priority = Priority_Preferred;
    TRACE("Native RDP audio endpoint available (transport optional)\n");
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_get_endpoint_ids(void *args)
{
    static const WCHAR name[] = {'R','e','m','o','t','e',' ','A','u','d','i','o',0};
    static const char device[] = "rdp-render";
    struct get_endpoint_ids_params *p = args;
    unsigned int needed = sizeof(struct endpoint) + sizeof(name) + sizeof(device);

    p->num = 0;
    p->default_idx = 0;
    p->result = S_OK;
    if (p->flow != eRender) return STATUS_SUCCESS;
    if (p->size < needed)
    {
        p->size = needed;
        p->result = HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        return STATUS_SUCCESS;
    }
    p->endpoints[0].name = sizeof(struct endpoint);
    p->endpoints[0].device = sizeof(struct endpoint) + sizeof(name);
    memcpy((char *)p->endpoints + p->endpoints[0].name, name, sizeof(name));
    memcpy((char *)p->endpoints + p->endpoints[0].device, device, sizeof(device));
    p->num = 1;
    p->size = needed;
    return STATUS_SUCCESS;
}

static unsigned int speaker_count(DWORD mask)
{
    unsigned int count = 0;
    while (mask) { mask &= mask - 1; ++count; }
    return count;
}

static BOOL valid_format(const WAVEFORMATEX *fmt, BOOL *floating)
{
    unsigned int tag = fmt->wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE)
    {
        const WAVEFORMATEXTENSIBLE *ext = (const void *)fmt;
        if (fmt->cbSize < 22 || !ext->Samples.wValidBitsPerSample ||
            ext->Samples.wValidBitsPerSample > fmt->wBitsPerSample) return FALSE;
        if (IsEqualGUID(&ext->SubFormat, &KSDATAFORMAT_SUBTYPE_PCM)) tag = WAVE_FORMAT_PCM;
        else if (IsEqualGUID(&ext->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) tag = WAVE_FORMAT_IEEE_FLOAT;
        else return FALSE;
    }
    *floating = tag == WAVE_FORMAT_IEEE_FLOAT;
    if (fmt->nChannels > 2)
    {
        const WAVEFORMATEXTENSIBLE *ext = (const void *)fmt;

        /* The transport is stereo, but the endpoint can downmix valid
         * multichannel PCM/float layouts. Require a defined speaker map. */
        if (fmt->wFormatTag != WAVE_FORMAT_EXTENSIBLE || fmt->nChannels > 8 ||
            (ext->dwChannelMask & ~0x3ffffu) || speaker_count(ext->dwChannelMask) != fmt->nChannels)
            return FALSE;
    }
    return fmt->nChannels >= 1 && fmt->nChannels <= 8 &&
           fmt->nSamplesPerSec >= 8000 && fmt->nSamplesPerSec <= 192000 &&
           fmt->nBlockAlign == fmt->nChannels * (fmt->wBitsPerSample / 8) &&
           fmt->nAvgBytesPerSec == fmt->nBlockAlign * fmt->nSamplesPerSec &&
           ((*floating && fmt->wBitsPerSample == 32) ||
            (tag == WAVE_FORMAT_PCM && (fmt->wBitsPerSample == 8 || fmt->wBitsPerSample == 16 ||
                                        fmt->wBitsPerSample == 24 || fmt->wBitsPerSample == 32)));
}

static NTSTATUS rdp_is_format_supported(void *args)
{
    struct is_format_supported_params *p = args;
    BOOL floating;
    p->result = p->flow == eRender && p->share == AUDCLNT_SHAREMODE_SHARED &&
                valid_format(p->fmt_in, &floating) ? S_OK : AUDCLNT_E_UNSUPPORTED_FORMAT;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_get_mix_format(void *args)
{
    struct get_mix_format_params *p = args;
    WAVEFORMATEXTENSIBLE *fmt = p->fmt;
    memset(fmt, 0, sizeof(*fmt));
    fmt->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    fmt->Format.nChannels = 2;
    fmt->Format.nSamplesPerSec = RDP_AUDIO_RATE;
    fmt->Format.wBitsPerSample = 32;
    fmt->Format.nBlockAlign = 8;
    fmt->Format.nAvgBytesPerSec = RDP_AUDIO_RATE * 8;
    fmt->Format.cbSize = 22;
    fmt->Samples.wValidBitsPerSample = 32;
    fmt->dwChannelMask = KSAUDIO_SPEAKER_STEREO;
    fmt->SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    p->result = p->flow == eRender ? S_OK : AUDCLNT_E_WRONG_ENDPOINT_TYPE;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_get_device_period(void *args)
{
    struct get_device_period_params *p = args;
    if (p->def_period) *p->def_period = def_period;
    if (p->min_period) *p->min_period = min_period;
    p->result = S_OK;
    return STATUS_SUCCESS;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static float sample(const struct rdp_stream *s, const BYTE *p)
{
    if (s->floating)
    {
        float f;
        memcpy(&f, p, sizeof(f));
        if (!(f >= -1.0f && f <= 1.0f)) return f > 1.0f ? 1.0f : f < -1.0f ? -1.0f : 0;
        return f;
    }
    switch (s->bits)
    {
    case 8: return ((int)p[0] - 128) / 128.0f;
    case 16: return (int16_t)(p[0] | (p[1] << 8)) / 32768.0f;
    case 24: return (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) / 2147483648.0f;
    default: return (int32_t)((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
                             (uint32_t)p[3] << 24) / 2147483648.0f;
    }
}

/* WAVEFORMATEXTENSIBLE channels are ordered by increasing speaker bit.
 * Keep mono/stereo bit-for-bit compatible. For surround, distribute
 * centre/LFE/back-centre across both sides, and normalize each side to
 * avoid clipping coherent full-scale inputs. */
static void init_mix(struct rdp_stream *s, const WAVEFORMATEX *fmt)
{
    unsigned int i, bit, channel = 0;
    DWORD mask;
    float sum[2] = {0};

    for (i = 0; i < s->channels; ++i) s->volume[i] = 1.f;
    if (s->channels <= 2)
    {
        s->mix[0][0] = s->mix[1][s->channels - 1] = 1.f;
        return;
    }
    mask = ((const WAVEFORMATEXTENSIBLE *)fmt)->dwChannelMask;
    for (bit = 0; bit < 18 && channel < s->channels; ++bit)
    {
        float left = 0.70710678f, right = 0.70710678f;

        if (!(mask & (1u << bit))) continue;
        switch (bit)
        {
        case 0: left = 1.f; right = 0.f; break; /* front left */
        case 1: left = 0.f; right = 1.f; break; /* front right */
        case 4: case 6: case 9: case 12: case 15: right = 0.f; break;
        case 5: case 7: case 10: case 14: case 17: left = 0.f; break;
        case 3: left = right = 0.5f; break; /* LFE */
        }
        s->mix[0][channel] = left;
        s->mix[1][channel++] = right;
        sum[0] += left;
        sum[1] += right;
    }
    for (bit = 0; bit < 2; ++bit)
        if (sum[bit] > 1.f)
            for (i = 0; i < s->channels; ++i) s->mix[bit][i] /= sum[bit];
}

static void render_period(struct rdp_stream *s, uint64_t slot)
{
    struct rdp_audio_packet packet = {0};
    unsigned int i, ch, source, frames, available;
    float value;
    const BYTE *p;

    s->remainder += s->rate;
    frames = s->remainder / 50;
    s->remainder %= 50;
    available = min(s->held, frames);
    if (available)
    {
        packet.slot = slot;
        /* Bounded nearest-neighbour conversion. Higher quality SRC is a
         * future improvement; native 48 kHz has no resampling. */
        for (i = 0; i < RDP_AUDIO_FRAMES; ++i)
        {
            source = (uint64_t)i * frames / RDP_AUDIO_FRAMES;
            if (source >= available) break;
            p = s->ring + ((s->head + source) % s->capacity) * s->align;
            for (ch = 0; ch < 2; ++ch)
            {
                unsigned int c;
                value = 0.f;
                for (c = 0; c < s->channels; ++c)
                    if (s->mix[ch][c])
                        value += sample(s, p + c * (s->bits / 8)) * s->volume[c] * s->mix[ch][c];
                if (!(value >= -1.f)) value = -1.f;
                if (value > 1.f) value = 1.f;
                packet.samples[2 * i + ch] = (int16_t)(value * 32767.f);
            }
        }
        /* A disconnected or congested client must not block applications
         * or create an unbounded backlog. The local clock keeps running. */
        if (s->fd >= 0)
            sendto(s->fd, &packet, sizeof(packet), 0, (struct sockaddr *)&s->addr, sizeof(s->addr));
        s->head = (s->head + available) % s->capacity;
        s->held -= available;
        s->consumed += available;
    }
    if (s->event) NtSetEvent(s->event, NULL);
}

static void render_thread(void *arg)
{
    struct rdp_stream *s = arg;
    uint64_t last = UINT64_MAX, slot;
    struct timespec delay;

    for (;;)
    {
        uint64_t now = now_ns(), remaining;
        slot = now / RDP_AUDIO_PERIOD_NS;
        pthread_mutex_lock(&s->lock);
        if (s->quit)
        {
            pthread_mutex_unlock(&s->lock);
            break;
        }
        if (s->started && slot != last) render_period(s, slot);
        last = slot;
        pthread_mutex_unlock(&s->lock);
        remaining = RDP_AUDIO_PERIOD_NS - now_ns() % RDP_AUDIO_PERIOD_NS;
        delay.tv_sec = 0;
        delay.tv_nsec = remaining;
        nanosleep(&delay, NULL);
    }
}

static NTSTATUS rdp_create_stream(void *args)
{
    struct create_stream_params *p = args;
    struct rdp_stream *s;
    BOOL floating;
    SIZE_T bytes;
    uint64_t frames;

    p->result = AUDCLNT_E_UNSUPPORTED_FORMAT;
    if (p->flow != eRender || p->share != AUDCLNT_SHAREMODE_SHARED ||
        p->flags & (AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_RATEADJUST) ||
        !valid_format(p->fmt, &floating)) return STATUS_SUCCESS;
    if (p->duration < 0 || p->duration > 20000000)
    {
        p->result = E_INVALIDARG;
        return STATUS_SUCCESS;
    }
    p->result = E_OUTOFMEMORY;
    if (!(s = calloc(1, sizeof(*s)))) return STATUS_SUCCESS;
    s->fd = -1;
    s->rate = p->fmt->nSamplesPerSec;
    s->channels = p->fmt->nChannels;
    s->align = p->fmt->nBlockAlign;
    s->bits = p->fmt->wBitsPerSample;
    s->floating = floating;
    s->flags = p->flags;
    init_mix(s, p->fmt);
    frames = ((uint64_t)p->duration * s->rate + 9999999) / 10000000;
    s->capacity = max(frames, (uint64_t)s->rate * 2 / 50);
    bytes = (SIZE_T)s->capacity * s->align;
    /* No transport is needed for a render stream to consume samples.
     * Never send to an unvalidated path. A valid destination may not yet
     * exist; keep its address so later server startup/reconnect works. */
    if (get_address(&s->addr))
    {
        if ((s->fd = socket(AF_UNIX, SOCK_DGRAM, 0)) < 0 ||
            fcntl(s->fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(s->fd, F_SETFL, O_NONBLOCK) < 0)
        {
            WARN("Unable to open RDP audio transport socket: %s; using clocked silent playback\n",
                 strerror(errno));
            if (s->fd >= 0) close(s->fd);
            s->fd = -1;
        }
    }
    if (!(s->ring = malloc(bytes)) ||
        NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&s->buffer, zero_bits,
                                &bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) goto fail;
    if (pthread_mutex_init(&s->lock, NULL)) goto fail;
    *p->channel_count = s->channels;
    *p->stream = (ULONG_PTR)s;
    p->result = S_OK;
    return STATUS_SUCCESS;
fail:
    if (s->fd >= 0) close(s->fd);
    if (s->buffer)
    {
        bytes = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&s->buffer, &bytes, MEM_RELEASE);
    }
    free(s->ring);
    free(s);
    return STATUS_SUCCESS;
}

static NTSTATUS unlock(struct rdp_stream *s, HRESULT *result, HRESULT hr)
{
    *result = hr;
    pthread_mutex_unlock(&s->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_release_stream(void *args)
{
    struct release_stream_params *p = args;
    struct rdp_stream *s = get_stream(p->stream);
    SIZE_T bytes = 0;
    pthread_mutex_lock(&s->lock);
    s->quit = TRUE;
    pthread_mutex_unlock(&s->lock);
    if (s->thread)
    {
        NtWaitForSingleObject(s->thread, FALSE, NULL);
        NtClose(s->thread);
    }
    if (s->fd >= 0) close(s->fd);
    NtFreeVirtualMemory(GetCurrentProcess(), (void **)&s->buffer, &bytes, MEM_RELEASE);
    free(s->ring);
    pthread_mutex_destroy(&s->lock);
    free(s);
    p->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_start(void *args)
{
    static const WCHAR name[] = {'r','d','p','_','a','u','d','i','o',0};
    struct start_params *p = args;
    struct rdp_stream *s = get_stream(p->stream);
    pthread_mutex_lock(&s->lock);
    if (s->started) return unlock(s, &p->result, AUDCLNT_E_NOT_STOPPED);
    if ((s->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) && !s->event)
        return unlock(s, &p->result, AUDCLNT_E_EVENTHANDLE_NOT_SET);
    if (!s->thread && create_unix_thread(&s->thread, name, render_thread, s))
        return unlock(s, &p->result, E_FAIL);
    s->started = TRUE;
    return unlock(s, &p->result, S_OK);
}

static NTSTATUS rdp_stop(void *args)
{
    struct stop_params *p = args;
    struct rdp_stream *s = get_stream(p->stream);
    pthread_mutex_lock(&s->lock);
    if (!s->started) return unlock(s, &p->result, S_FALSE);
    s->started = FALSE;
    return unlock(s, &p->result, S_OK);
}

static NTSTATUS rdp_reset(void *args)
{
    struct reset_params *p = args;
    struct rdp_stream *s = get_stream(p->stream);
    pthread_mutex_lock(&s->lock);
    if (s->started) return unlock(s, &p->result, AUDCLNT_E_NOT_STOPPED);
    if (s->reserved) return unlock(s, &p->result, AUDCLNT_E_BUFFER_OPERATION_PENDING);
    s->head = s->held = s->remainder = 0;
    s->consumed = 0;
    return unlock(s, &p->result, S_OK);
}

static NTSTATUS rdp_get_render_buffer(void *args)
{
    struct get_render_buffer_params *p = args;
    struct rdp_stream *s = get_stream(p->stream);
    pthread_mutex_lock(&s->lock);
    if (s->reserved) return unlock(s, &p->result, AUDCLNT_E_OUT_OF_ORDER);
    if (p->frames > s->capacity - s->held) return unlock(s, &p->result, AUDCLNT_E_BUFFER_TOO_LARGE);
    *p->data = p->frames ? s->buffer : NULL;
    s->reserved = p->frames;
    memset(s->buffer, s->bits == 8 ? 128 : 0, (SIZE_T)p->frames * s->align);
    return unlock(s, &p->result, S_OK);
}

static NTSTATUS rdp_release_render_buffer(void *args)
{
    struct release_render_buffer_params *p = args;
    struct rdp_stream *s = get_stream(p->stream);
    unsigned int pos, first;
    pthread_mutex_lock(&s->lock);
    if (!p->written_frames)
    {
        s->reserved = 0;
        return unlock(s, &p->result, S_OK);
    }
    if (!s->reserved) return unlock(s, &p->result, AUDCLNT_E_OUT_OF_ORDER);
    if (p->written_frames > s->reserved) return unlock(s, &p->result, AUDCLNT_E_INVALID_SIZE);
    if (p->flags & AUDCLNT_BUFFERFLAGS_SILENT)
        memset(s->buffer, s->bits == 8 ? 128 : 0, (SIZE_T)p->written_frames * s->align);
    pos = (s->head + s->held) % s->capacity;
    first = min(p->written_frames, s->capacity - pos);
    memcpy(s->ring + pos * s->align, s->buffer, first * s->align);
    memcpy(s->ring, s->buffer + first * s->align, (p->written_frames - first) * s->align);
    s->held += p->written_frames;
    s->reserved = 0;
    return unlock(s, &p->result, S_OK);
}

static NTSTATUS rdp_get_buffer_size(void *args)
{
    struct get_buffer_size_params *p = args;
    *p->frames = get_stream(p->stream)->capacity;
    p->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_get_latency(void *args)
{
    struct get_latency_params *p = args;
    *p->latency = 400000; /* local packetization estimate, not network latency */
    p->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_get_current_padding(void *args)
{
    struct get_current_padding_params *p = args;
    struct rdp_stream *s = get_stream(p->stream);
    pthread_mutex_lock(&s->lock);
    *p->padding = s->held;
    return unlock(s, &p->result, S_OK);
}

static NTSTATUS rdp_get_frequency(void *args)
{
    struct get_frequency_params *p = args;
    struct rdp_stream *s = get_stream(p->stream);
    *p->freq = (UINT64)s->rate * s->align;
    p->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_get_position(void *args)
{
    struct get_position_params *p = args;
    struct rdp_stream *s = get_stream(p->stream);
    LARGE_INTEGER stamp;
    pthread_mutex_lock(&s->lock);
    *p->pos = p->device ? s->consumed : s->consumed * s->align;
    if (p->qpctime)
    {
        NtQueryPerformanceCounter(&stamp, NULL);
        *p->qpctime = stamp.QuadPart;
    }
    return unlock(s, &p->result, S_OK);
}

static NTSTATUS rdp_set_volumes(void *args)
{
    struct set_volumes_params *p = args;
    struct rdp_stream *s = get_stream(p->stream);
    unsigned int i;
    pthread_mutex_lock(&s->lock);
    for (i = 0; i < s->channels; ++i)
        s->volume[i] = p->master_volume * p->volumes[i] * p->session_volumes[i];
    pthread_mutex_unlock(&s->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_set_event_handle(void *args)
{
    struct set_event_handle_params *p = args;
    struct rdp_stream *s = get_stream(p->stream);
    pthread_mutex_lock(&s->lock);
    if (!(s->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK))
        return unlock(s, &p->result, AUDCLNT_E_EVENTHANDLE_NOT_EXPECTED);
    if (s->event) return unlock(s, &p->result, HRESULT_FROM_WIN32(ERROR_INVALID_NAME));
    s->event = p->event;
    return unlock(s, &p->result, S_OK);
}

static NTSTATUS rdp_is_started(void *args)
{
    struct is_started_params *p = args;
    struct rdp_stream *s = get_stream(p->stream);
    pthread_mutex_lock(&s->lock);
    return unlock(s, &p->result, s->started ? S_OK : S_FALSE);
}

static NTSTATUS rdp_get_prop_value(void *args)
{
    struct get_prop_value_params *p = args;
    if (p->flow == eRender && IsEqualPropertyKey(*p->prop, PKEY_AudioEndpoint_PhysicalSpeakers))
    {
        p->value->vt = VT_UI4;
        p->value->ulVal = KSAUDIO_SPEAKER_STEREO;
        p->result = S_OK;
    }
    else p->result = E_NOTIMPL;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_get_loopback_capture_device(void *args)
{
    ((struct get_loopback_capture_device_params *)args)->result = E_NOTIMPL;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_set_sample_rate(void *args)
{
    ((struct set_sample_rate_params *)args)->result = E_NOTIMPL;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_get_capture_buffer(void *args)
{
    ((struct get_capture_buffer_params *)args)->result = AUDCLNT_E_WRONG_ENDPOINT_TYPE;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_release_capture_buffer(void *args)
{
    ((struct release_capture_buffer_params *)args)->result = AUDCLNT_E_WRONG_ENDPOINT_TYPE;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_get_next_packet_size(void *args)
{
    ((struct get_next_packet_size_params *)args)->result = AUDCLNT_E_WRONG_ENDPOINT_TYPE;
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    noop,
    noop,
    noop,
    noop,
    rdp_get_endpoint_ids,
    rdp_create_stream,
    rdp_release_stream,
    rdp_start,
    rdp_stop,
    rdp_reset,
    rdp_get_render_buffer,
    rdp_release_render_buffer,
    rdp_get_capture_buffer,
    rdp_release_capture_buffer,
    rdp_is_format_supported,
    rdp_get_loopback_capture_device,
    rdp_get_mix_format,
    rdp_get_device_period,
    rdp_get_buffer_size,
    rdp_get_latency,
    rdp_get_current_padding,
    rdp_get_next_packet_size,
    rdp_get_frequency,
    rdp_get_position,
    rdp_set_volumes,
    rdp_set_event_handle,
    rdp_set_sample_rate,
    rdp_test_connect,
    rdp_is_started,
    rdp_get_prop_value,
    noop,
    noop,
    noop,
    noop,
    noop,
    noop,
    noop,
};
C_ASSERT(ARRAYSIZE(__wine_unix_call_funcs) == funcs_count);

#ifdef _WIN64
typedef UINT PTR32;

static NTSTATUS rdp_wow64_process_attach(void *args)
{
    SYSTEM_BASIC_INFORMATION info;

    if (!NtQuerySystemInformation(SystemEmulationBasicInformation, &info, sizeof(info), NULL))
        zero_bits = (ULONG_PTR)info.HighestUserAddress | 0x7fffffff;
    else zero_bits = 0xffffffffu;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_get_endpoint_ids(void *args)
{
    struct
    {
        EDataFlow flow;
        PTR32 endpoints;
        unsigned int size;
        HRESULT result;
        unsigned int num;
        unsigned int default_idx;
    } *params32 = args;
    struct get_endpoint_ids_params params =
    {
        .flow = params32->flow,
        .endpoints = ULongToPtr(params32->endpoints),
        .size = params32->size
    };
    rdp_get_endpoint_ids(&params);
    params32->size = params.size;
    params32->result = params.result;
    params32->num = params.num;
    params32->default_idx = params.default_idx;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_create_stream(void *args)
{
    struct
    {
        PTR32 name;
        PTR32 device;
        EDataFlow flow;
        AUDCLNT_SHAREMODE share;
        DWORD flags;
        REFERENCE_TIME duration;
        REFERENCE_TIME period;
        PTR32 fmt;
        HRESULT result;
        PTR32 channel_count;
        PTR32 stream;
    } *params32 = args;
    struct create_stream_params params =
    {
        .name = ULongToPtr(params32->name),
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .share = params32->share,
        .flags = params32->flags,
        .duration = params32->duration,
        .period = params32->period,
        .fmt = ULongToPtr(params32->fmt),
        .channel_count = ULongToPtr(params32->channel_count),
        .stream = ULongToPtr(params32->stream)
    };
    rdp_create_stream(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_release_stream(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
    } *params32 = args;
    struct release_stream_params params =
    {
        .stream = params32->stream,
    };
    rdp_release_stream(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_get_render_buffer(void *args)
{
    struct
    {
        stream_handle stream;
        UINT32 frames;
        HRESULT result;
        PTR32 data;
    } *params32 = args;
    BYTE *data = NULL;
    struct get_render_buffer_params params =
    {
        .stream = params32->stream,
        .frames = params32->frames,
        .data = &data
    };
    rdp_get_render_buffer(&params);
    params32->result = params.result;
    *(unsigned int *)ULongToPtr(params32->data) = PtrToUlong(data);
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_get_capture_buffer(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 data;
        PTR32 frames;
        PTR32 flags;
        PTR32 devpos;
        PTR32 qpcpos;
    } *params32 = args;
    BYTE *data = NULL;
    struct get_capture_buffer_params params =
    {
        .stream = params32->stream,
        .data = &data,
        .frames = ULongToPtr(params32->frames),
        .flags = ULongToPtr(params32->flags),
        .devpos = ULongToPtr(params32->devpos),
        .qpcpos = ULongToPtr(params32->qpcpos)
    };
    rdp_get_capture_buffer(&params);
    params32->result = params.result;
    *(unsigned int *)ULongToPtr(params32->data) = PtrToUlong(data);
    return STATUS_SUCCESS;
};

static NTSTATUS rdp_wow64_is_format_supported(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        AUDCLNT_SHAREMODE share;
        PTR32 fmt_in;
        HRESULT result;
    } *params32 = args;
    struct is_format_supported_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .share = params32->share,
        .fmt_in = ULongToPtr(params32->fmt_in),
    };
    rdp_is_format_supported(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_get_mix_format(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        PTR32 fmt;
        HRESULT result;
    } *params32 = args;
    struct get_mix_format_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .fmt = ULongToPtr(params32->fmt)
    };
    rdp_get_mix_format(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_get_device_period(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        HRESULT result;
        PTR32 def_period;
        PTR32 min_period;
    } *params32 = args;
    struct get_device_period_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .def_period = ULongToPtr(params32->def_period),
        .min_period = ULongToPtr(params32->min_period),
    };
    rdp_get_device_period(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_get_buffer_size(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 frames;
    } *params32 = args;
    struct get_buffer_size_params params =
    {
        .stream = params32->stream,
        .frames = ULongToPtr(params32->frames)
    };
    rdp_get_buffer_size(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_get_latency(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 latency;
    } *params32 = args;
    struct get_latency_params params =
    {
        .stream = params32->stream,
        .latency = ULongToPtr(params32->latency)
    };
    rdp_get_latency(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_get_current_padding(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 padding;
    } *params32 = args;
    struct get_current_padding_params params =
    {
        .stream = params32->stream,
        .padding = ULongToPtr(params32->padding)
    };
    rdp_get_current_padding(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_get_next_packet_size(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 frames;
    } *params32 = args;
    struct get_next_packet_size_params params =
    {
        .stream = params32->stream,
        .frames = ULongToPtr(params32->frames)
    };
    rdp_get_next_packet_size(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_get_frequency(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 freq;
    } *params32 = args;
    struct get_frequency_params params =
    {
        .stream = params32->stream,
        .freq = ULongToPtr(params32->freq)
    };
    rdp_get_frequency(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_get_position(void *args)
{
    struct
    {
        stream_handle stream;
        BOOL device;
        HRESULT result;
        PTR32 pos;
        PTR32 qpctime;
    } *params32 = args;
    struct get_position_params params =
    {
        .stream = params32->stream,
        .device = params32->device,
        .pos = ULongToPtr(params32->pos),
        .qpctime = ULongToPtr(params32->qpctime)
    };
    rdp_get_position(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_set_volumes(void *args)
{
    struct
    {
        stream_handle stream;
        float master_volume;
        PTR32 volumes;
        PTR32 session_volumes;
    } *params32 = args;
    struct set_volumes_params params =
    {
        .stream = params32->stream,
        .master_volume = params32->master_volume,
        .volumes = ULongToPtr(params32->volumes),
        .session_volumes = ULongToPtr(params32->session_volumes),
    };
    return rdp_set_volumes(&params);
}

static NTSTATUS rdp_wow64_set_event_handle(void *args)
{
    struct
    {
        stream_handle stream;
        PTR32 event;
        HRESULT result;
    } *params32 = args;
    struct set_event_handle_params params =
    {
        .stream = params32->stream,
        .event = ULongToHandle(params32->event)
    };

    rdp_set_event_handle(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_get_prop_value(void *args)
{
    struct propvariant32
    {
        WORD vt;
        WORD pad1, pad2, pad3;
        union
        {
            ULONG ulVal;
            PTR32 ptr;
            ULARGE_INTEGER uhVal;
        };
    } *value32;
    struct
    {
        PTR32 device;
        EDataFlow flow;
        PTR32 guid;
        PTR32 prop;
        HRESULT result;
        PTR32 value;
        PTR32 buffer; /* caller allocated buffer to hold value's strings */
        PTR32 buffer_size;
    } *params32 = args;
    PROPVARIANT value;
    struct get_prop_value_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .guid = ULongToPtr(params32->guid),
        .prop = ULongToPtr(params32->prop),
        .value = &value,
        .buffer = ULongToPtr(params32->buffer),
        .buffer_size = ULongToPtr(params32->buffer_size)
    };
    rdp_get_prop_value(&params);
    params32->result = params.result;
    if (SUCCEEDED(params.result))
    {
        value32 = UlongToPtr(params32->value);
        value32->vt = value.vt;
        switch (value.vt)
        {
        case VT_UI4:
            value32->ulVal = value.ulVal;
            break;
        case VT_LPWSTR:
            value32->ptr = params32->buffer;
            break;
        default:
            FIXME("Unhandled vt %04x\n", value.vt);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS rdp_wow64_get_loopback_capture_device(void *args)
{
    struct { PTR32 name, device, ret_device; UINT32 ret_device_len; HRESULT result; } *p = args;
    p->result = E_NOTIMPL;
    return STATUS_SUCCESS;
}

/* test_connect contains a native-width name pointer. */
static NTSTATUS rdp_wow64_test_connect(void *args)
{
    struct { PTR32 name; enum driver_priority priority; } *p = args;
    struct test_connect_params params = { .name = ULongToPtr(p->name) };
    rdp_test_connect(&params);
    p->priority = params.priority;
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    rdp_wow64_process_attach,
    noop,
    noop,
    noop,
    rdp_wow64_get_endpoint_ids,
    rdp_wow64_create_stream,
    rdp_wow64_release_stream,
    rdp_start,
    rdp_stop,
    rdp_reset,
    rdp_wow64_get_render_buffer,
    rdp_release_render_buffer,
    rdp_wow64_get_capture_buffer,
    rdp_release_capture_buffer,
    rdp_wow64_is_format_supported,
    rdp_wow64_get_loopback_capture_device,
    rdp_wow64_get_mix_format,
    rdp_wow64_get_device_period,
    rdp_wow64_get_buffer_size,
    rdp_wow64_get_latency,
    rdp_wow64_get_current_padding,
    rdp_wow64_get_next_packet_size,
    rdp_wow64_get_frequency,
    rdp_wow64_get_position,
    rdp_wow64_set_volumes,
    rdp_wow64_set_event_handle,
    rdp_set_sample_rate,
    rdp_wow64_test_connect,
    rdp_is_started,
    rdp_wow64_get_prop_value,
    noop,
    noop,
    noop,
    noop,
    noop,
    noop,
    noop,
};
C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == funcs_count);
#endif
