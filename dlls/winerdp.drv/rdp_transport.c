/*
 * Experimental Wine RDP driver
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* Do not include Wine Win32 headers here. FreeRDP/WinPR headers use
 * mixed declarations and retain deprecated compatibility declarations.
 * Suppress those diagnostics only while parsing the external headers. */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
#include <freerdp/freerdp.h>
#include <freerdp/listener.h>
#include <freerdp/version.h>
#include <freerdp/peer.h>
#include <freerdp/pointer.h>
#ifdef HAVE_FREERDP_GFX
#include <freerdp/channels/channels.h>
#include <freerdp/channels/wtsvc.h>
#include <freerdp/server/rdpgfx.h>
#ifdef HAVE_FREERDP_AUDIO
#include <freerdp/server/rdpsnd.h>
#endif
#include <freerdp/codec/color.h>
#include <freerdp/codec/h264.h>
#include <winpr/wtsapi.h>
#endif
#include <winpr/sam.h>
#if FREERDP_VERSION_MAJOR == 3 && FREERDP_VERSION_MINOR >= 33
#include <winpr/ntlm.h>
#define RDP_NTLM_IDENTITY_CALLBACK 1
#endif
#include <winpr/synch.h>
#include <winpr/winsock.h>
#if FREERDP_VERSION_MAJOR >= 3
#include <freerdp/crypto/certificate.h>
#include <freerdp/crypto/privatekey.h>
#endif
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include "rdp_transport.h"
#include "cursor.h"
#include "ipc.h"
#include "bitmap.h"
#include "audio_ipc.h"
#include "stream_profile.h"

#define INPUT_LIMIT 512
#define TILE_LIMIT 128
#define TILE_BATCH 3
#define BITMAP_PDU_LIMIT 24576
#define SEND_BUDGET_NS 4000000

struct rdp_transport
{
    pthread_mutex_t mutex;
    pthread_cond_t input_ready;
    pthread_t worker;
    HANDLE frame_event;
    int have_latest;
    int listen_fd, interrupt_fd, stopping, alive, reset;
    unsigned int port, head, count;
    uint32_t width, height;
    uint32_t resize_width, resize_height;
    enum { RESIZE_IDLE, RESIZE_PENDING, RESIZE_APPLYING, RESIZE_OK, RESIZE_FAILED } resize_state;
    int fixed_size;
    uint32_t min_width, min_height, max_width, max_height;
    time_t handshake_start;
    int active, stats_enabled;
#ifdef HAVE_FREERDP_GFX
    int gfx_requested, avc_requested, avc444_requested, hw_requested, async_requested, video_content, gfx_adaptive;
    unsigned int fps, bitrate, gfx_max_inflight;
    uint64_t gfx_rate_limit;
#endif
    char *cert, *key, *sam, *user;
    char endpoint[RDP_IPC_PATH_MAX];
#ifdef HAVE_FREERDP_AUDIO
    int audio_fd, audio_native;
    struct { uint64_t slot; unsigned int count; int32_t sum[RDP_AUDIO_SAMPLES]; } audio_mix[2];
    uint64_t audio_last_slot;
    char audio_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
#endif
    struct rdp_framebuffer latest;
    struct rdp_input_event events[INPUT_LIMIT];
};

#ifdef HAVE_FREERDP_GFX
/* One immutable snapshot and one encoded result. The network worker
 * never overwrites the snapshot or frees the codec while a job owns it. */
struct gfx_encode_job
{
    const struct rdp_framebuffer *snapshot;
    RECTANGLE_16 rect;
    int full, reset, result;
    unsigned int bitrate;
    uint64_t elapsed;
    RDPGFX_AVC420_BITMAP_STREAM avc;
    RDPGFX_AVC444_BITMAP_STREAM avc444;
    size_t payload;
};
enum gfx_job_state { GFX_JOB_IDLE, GFX_JOB_WORK, GFX_JOB_READY };
#endif

struct peer_context
{
    rdpContext context;
    struct rdp_framebuffer *snapshot, *sent;
    int active, suppress, refresh, refreshing, write_blocked, pending, have_snapshot;
    int pointer_pending;
    uint64_t pointer_position_serial;
    struct rdp_cursor_shape pointer_shape;
    unsigned int next_tile;
    unsigned int refresh_tiles;
    uint64_t stats_since, stats_tiles, stats_bytes, stats_blocked;
    uint64_t stats_frames, stats_acks, stats_encode_ns, stats_encode_count;
    uint64_t stats_copy_bytes, stats_dirty_pixels, stats_nochange, stats_coalesced;
#ifdef HAVE_FREERDP_GFX
    HANDLE vcm;
    RdpgfxServerContext *gfx;
    H264_CONTEXT *encoder;
    int gfx_open, gfx_ready, gfx_disabled, gfx_inflight, gfx_have_frame, gfx_have_snapshot;
    UINT32 gfx_frame;
    uint64_t gfx_serial, gfx_started, gfx_rtt_ns;
    uint64_t gfx_next_ns, gfx_budget_ns, gfx_adapt_at, gfx_min_rtt_ns;
    unsigned int gfx_target_bitrate;
    int gfx_congested;
    unsigned int gfx_empty_retries;
    int gfx_avc444;
    int gfx_reset_encoder, gfx_thread_started, gfx_thread_stop;
    pthread_t gfx_thread;
    pthread_mutex_t gfx_mutex;
    pthread_cond_t gfx_cond;
    HANDLE gfx_done;
    enum gfx_job_state gfx_job_state;
    struct gfx_encode_job gfx_job;
    struct { UINT32 id; uint64_t sent_at; } gfx_pending[4];
    unsigned int gfx_head, gfx_window;
    uint64_t gfx_last_ack_ns;
#ifdef HAVE_FREERDP_AUDIO
    RdpsndServerContext *sound;
    int audio_tried, audio_ready;
    unsigned char audio_pending[256];
    unsigned int audio_outstanding;
#endif
#endif
#ifdef RDP_NTLM_IDENTITY_CALLBACK
    int account_key_supplied;
#endif
};

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return 0;
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void report_transport_stats(struct peer_context *ctx)
{
    uint64_t now = monotonic_ns();
    double seconds;

    if (!ctx->stats_since || now < ctx->stats_since) { ctx->stats_since = now; return; }
    if (now - ctx->stats_since < 1000000000) return;
    seconds = (now - ctx->stats_since) / 1e9;
    fprintf(stderr, "winerdp: transport stats tiles/s %.1f payload_mbps %.3f blocked_iterations %llu "
            "gfx_frames/s %.1f gfx_acks/s %.1f encode_ms %.3f copy_MB/s %.2f dirty_Mpixels/s %.2f nochange %llu coalesced %llu\n",
            ctx->stats_tiles / seconds, ctx->stats_bytes * 8 / (seconds * 1e6),
            (unsigned long long)ctx->stats_blocked, ctx->stats_frames / seconds,
            ctx->stats_acks / seconds, ctx->stats_encode_count ?
            ctx->stats_encode_ns / (ctx->stats_encode_count * 1e6) : 0.0,
            ctx->stats_copy_bytes / (seconds * 1e6), ctx->stats_dirty_pixels / (seconds * 1e6),
            (unsigned long long)ctx->stats_nochange, (unsigned long long)ctx->stats_coalesced);
#ifdef HAVE_FREERDP_GFX
    if (ctx->gfx_ready)
        fprintf(stderr, "winerdp: gfx stats ack_ms %.2f inflight %d/%u target_kbps %u\n",
                ctx->gfx_rtt_ns / 1e6, ctx->gfx_inflight, ctx->gfx_window,
                ctx->gfx_target_bitrate / 1000);
#endif
    ctx->stats_since = now;
    ctx->stats_tiles = ctx->stats_bytes = ctx->stats_blocked = 0;
    ctx->stats_frames = ctx->stats_acks = ctx->stats_encode_ns = ctx->stats_encode_count = 0;
    ctx->stats_copy_bytes = ctx->stats_dirty_pixels = ctx->stats_nochange = ctx->stats_coalesced = 0;
}

int rdp_transport_probe(void)
{
    freerdp_listener *listener;

    if (!(listener = freerdp_listener_new())) return 0;
    freerdp_listener_free(listener);
    return 1;
}

int rdp_transport_requested(void)
{
    return getenv("WINE_RDP_CERT") || getenv("WINE_RDP_KEY") || getenv("WINE_RDP_SAM") ||
           getenv("WINE_RDP_USER") || getenv("WINE_RDP_PORT");
}

static int valid_file(const char *path, int secret)
{
    struct stat st;
    return path && path[0] == '/' && !lstat(path, &st) && S_ISREG(st.st_mode) &&
           st.st_size > 0 && st.st_size <= 1024 * 1024 &&
           (secret ? st.st_uid == geteuid() && !(st.st_mode & 0077) :
                     (st.st_uid == geteuid() || !st.st_uid) && !(st.st_mode & 0022));
}

static int valid_tls_credentials(const char *cert, const char *key)
{
#if FREERDP_VERSION_MAJOR >= 3
    rdpPrivateKey *private_key = freerdp_key_new_from_file(key);
    rdpCertificate *certificate = freerdp_certificate_new_from_file(cert);
    int ret = private_key && certificate && freerdp_key_is_rsa(private_key) &&
              freerdp_certificate_is_rsa(certificate);

    if (private_key) freerdp_key_free(private_key);
    if (certificate) freerdp_certificate_free(certificate);
    return ret;
#else
    /* FreeRDP 2 loads the PEM key and cert during its TLS handshake. */
    return 1;
#endif
}

static int valid_nt_hash(const BYTE *hash)
{
    static const BYTE empty_hash[16] = {0x31,0xd6,0xcf,0xe0,0xd1,0x6a,0xe9,0x31,
                                         0xb7,0x3c,0x59,0xd7,0xe0,0xc0,0x89,0xc0};
    static const BYTE zero_hash[16];

    return memcmp(hash, empty_hash, 16) && memcmp(hash, zero_hash, 16);
}

static int valid_account(struct rdp_transport *t)
{
    WINPR_SAM_ENTRY *entry;
    WINPR_SAM *sam;
    size_t len = strlen(t->user), i;
    int ret;

    if (!len || len > 64) return 0;
    for (i = 0; i < len; ++i)
    {
        unsigned char c = t->user[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) return 0;
    }
    if (!(sam = SamOpen(t->sam, TRUE)))
    {
        fprintf(stderr, "winerdp: WinPR could not open the SAM file\n");
        return 0;
    }
    /* WinPR compares UserLength against the parsed field length, which
     * excludes the terminating NUL in both FreeRDP 2 and 3. */
    entry = SamLookupUserA(sam, t->user, (UINT32)len, NULL, 0);
    ret = entry && valid_nt_hash(entry->NtHash);
    if (!entry) fprintf(stderr, "winerdp: WinPR SAM lookup did not find the configured account\n");
    else if (!ret) fprintf(stderr, "winerdp: SAM entry has an empty or invalid NT hash\n");
    if (entry) SamFreeEntry(sam, entry);
    SamClose(sam);
    return ret;
}

static int is_stopping(struct rdp_transport *t)
{
    int ret;
    pthread_mutex_lock(&t->mutex);
    ret = t->stopping;
    pthread_mutex_unlock(&t->mutex);
    return ret;
}

static BOOL queue_input(rdpInput *input, uint16_t kind, uint16_t flags, uint16_t code,
                        uint16_t x, uint16_t y)
{
    freerdp_peer *peer = input->context->peer;
    struct rdp_transport *t = peer->ContextExtra;
    struct peer_context *ctx = (struct peer_context *)peer->context;
    struct rdp_input_event event = {kind, flags, code, x, y, 0};
    BOOL ret = TRUE;

    /* Synchronization PDUs may precede activation; never inject those. */
    if (!ctx->active || !peer->authenticated) return TRUE;
    if (t->stats_enabled) event.queued_ns = monotonic_ns();
    pthread_mutex_lock(&t->mutex);
    if (t->count == INPUT_LIMIT || t->stopping)
    {
        t->count = t->head = 0;
        t->reset = 1;
        ret = FALSE;
    }
    else
    {
        t->events[(t->head + t->count) % INPUT_LIMIT] = event;
        ++t->count;
    }
    pthread_cond_signal(&t->input_ready);
    pthread_mutex_unlock(&t->mutex);
    return ret;
}

#if FREERDP_VERSION_MAJOR >= 3
static BOOL keyboard(rdpInput *input, UINT16 flags, UINT8 code)
#else
static BOOL keyboard(rdpInput *input, UINT16 flags, UINT16 code)
#endif
{
    return queue_input(input, RDP_INPUT_SCAN, flags, code, 0, 0);
}

static BOOL unicode_keyboard(rdpInput *input, UINT16 flags, UINT16 code)
{
    return queue_input(input, RDP_INPUT_UNICODE, flags, code, 0, 0);
}

static BOOL mouse(rdpInput *input, UINT16 flags, UINT16 x, UINT16 y)
{
    return queue_input(input, RDP_INPUT_MOUSE, flags, 0, x, y);
}

static BOOL extended_mouse(rdpInput *input, UINT16 flags, UINT16 x, UINT16 y)
{
    return queue_input(input, RDP_INPUT_EXT_MOUSE, flags, 0, x, y);
}

static BOOL synchronize(rdpInput *input, UINT32 flags)
{
    return queue_input(input, RDP_INPUT_SYNC, flags, 0, 0, 0);
}

/* FreeRDP 3.33 stores delegated credentials in settings rather than
 * filling the legacy Logon identity. Authorize the actual NTLM username
 * when WinPR asks for its response key. WinPR still verifies the client's
 * challenge response and MIC; providing a key alone is not authentication. */
#ifdef RDP_NTLM_IDENTITY_CALLBACK
static SECURITY_STATUS ntlm_hash(void *arg, const SEC_WINNT_AUTH_IDENTITY *identity,
                                 const SecBuffer *proof, const BYTE *randkey, const BYTE *mic,
                                 const SecBuffer *micvalue, BYTE *hash)
{
    freerdp_peer *peer = arg;
    struct rdp_transport *t = peer->ContextExtra;
    struct peer_context *ctx = (struct peer_context *)peer->context;
    size_t len = strlen(t->user), i;
    WINPR_SAM_ENTRY *entry;
    WINPR_SAM *sam;
    BOOL ok;

    ctx->account_key_supplied = 0;
    if (!identity || !identity->User || identity->UserLength != len ||
        !(identity->Flags & SEC_WINNT_AUTH_IDENTITY_UNICODE) ||
        identity->DomainLength > UINT32_MAX / sizeof(WCHAR) ||
        (identity->DomainLength && !identity->Domain)) return SEC_E_LOGON_DENIED;
    for (i = 0; i < len; ++i)
        if (identity->User[i] != (unsigned char)t->user[i]) return SEC_E_LOGON_DENIED;
    if (!(sam = SamOpen(t->sam, TRUE))) return SEC_E_LOGON_DENIED;
    entry = SamLookupUserA(sam, t->user, (UINT32)len, NULL, 0);
    ok = entry && valid_nt_hash(entry->NtHash) &&
         NTOWFv2FromHashW(entry->NtHash, (LPCWSTR)identity->User,
                          identity->UserLength * sizeof(WCHAR), (LPCWSTR)identity->Domain,
                          identity->DomainLength * sizeof(WCHAR), hash);
    if (entry) SamFreeEntry(sam, entry);
    SamClose(sam);
    if (!ok) return SEC_E_LOGON_DENIED;
    ctx->account_key_supplied = 1;
    fprintf(stderr, "winerdp: supplied NTLM response key for configured account\n");
    return SEC_E_OK;
}
#endif

/* Called only after FreeRDP has completed CredSSP. Never authorize a
 * TLS-only or legacy RDP peer, even if negotiation changes unexpectedly. */
#if FREERDP_VERSION_MAJOR >= 3
static BOOL logon(freerdp_peer *peer, const SEC_WINNT_AUTH_IDENTITY *identity, BOOL automatic)
#else
static BOOL logon(freerdp_peer *peer, SEC_WINNT_AUTH_IDENTITY *identity, BOOL automatic)
#endif
{
#ifdef RDP_NTLM_IDENTITY_CALLBACK
    struct peer_context *ctx = (struct peer_context *)peer->context;

    if (!automatic || !ctx->account_key_supplied)
    {
        fprintf(stderr, "winerdp: rejected logon without completed NLA for configured NTLM account\n");
        return FALSE;
    }
#else
    struct rdp_transport *t = peer->ContextExtra;
    size_t len = strlen(t->user), i;

    if (!automatic || !identity || !identity->User || identity->UserLength != len ||
        !(identity->Flags & SEC_WINNT_AUTH_IDENTITY_UNICODE))
    {
        fprintf(stderr, "winerdp: rejected logon identity (automatic %d, length %u, flags %#x)\n",
                automatic, identity ? identity->UserLength : 0, identity ? identity->Flags : 0);
        return FALSE;
    }
    for (i = 0; i < len; ++i)
        if (identity->User[i] != (unsigned char)t->user[i])
        {
            fprintf(stderr, "winerdp: logon account does not match configured user\n");
            return FALSE;
        }
#endif
    fprintf(stderr, "winerdp: NLA logon account accepted\n");
    return TRUE;
}

/* Called only by the single peer worker before activation. The owner
 * performs Wine calls without holding the transport lock. A timed-out
 * pending request is canceled; an applying transaction owns its buffers
 * and must finish before another peer can start. */
static BOOL request_resize(struct rdp_transport *t, uint32_t width, uint32_t height)
{
    uint64_t deadline = monotonic_ns() + 5000000000ull;
    struct timespec delay = {0, 10000000};
    BOOL ok = FALSE;

    pthread_mutex_lock(&t->mutex);
    if (t->resize_state == RESIZE_OK || t->resize_state == RESIZE_FAILED)
        t->resize_state = RESIZE_IDLE;
    if (t->resize_state != RESIZE_IDLE || t->stopping)
    {
        pthread_mutex_unlock(&t->mutex);
        return FALSE;
    }
    t->resize_width = width;
    t->resize_height = height;
    t->resize_state = RESIZE_PENDING;
    for (;;)
    {
        if (t->resize_state == RESIZE_OK || t->resize_state == RESIZE_FAILED)
        {
            ok = t->resize_state == RESIZE_OK;
            t->resize_state = RESIZE_IDLE;
            break;
        }
        if (t->stopping || monotonic_ns() >= deadline)
        {
            if (t->resize_state == RESIZE_PENDING) t->resize_state = RESIZE_IDLE;
            break;
        }
        pthread_mutex_unlock(&t->mutex);
        nanosleep(&delay, NULL);
        pthread_mutex_lock(&t->mutex);
    }
    pthread_mutex_unlock(&t->mutex);
    return ok;
}

static BOOL post_connect(freerdp_peer *peer)
{
    struct rdp_transport *t = peer->ContextExtra;
    rdpSettings *settings = peer->context->settings;

    struct peer_context *ctx = (struct peer_context *)peer->context;
    struct rdp_framebuffer snapshot = {0}, sent = {0};
    /* FreeRDP exposes the client mode after the capability exchange. */
    UINT32 width = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
    UINT32 height = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
    UINT32 depth = freerdp_settings_get_uint32(settings, FreeRDP_ColorDepth);
    BOOL fastpath = freerdp_settings_get_bool(settings, FreeRDP_FastPathOutput);

    if (!peer->authenticated || depth != 32 || !fastpath ||
        !rdp_fb_size(width, height) ||
        ((width != t->width || height != t->height) &&
         (t->fixed_size || ctx->active || width < t->min_width || height < t->min_height ||
          width > t->max_width || height > t->max_height)))
    {
        fprintf(stderr, "winerdp: rejected peer capabilities: authenticated %d client %ux%u server %ux%u depth %u fastpath %d\n",
                peer->authenticated, width, height, t->width, t->height, depth, fastpath);
        return FALSE;
    }
    if (ctx->snapshot->pixels) return width == t->width && height == t->height;

    /* Reserve peer buffers before making the owner alter the desktop. */
    if (!rdp_fb_init(&snapshot, width, height) || !rdp_fb_init(&sent, width, height)) goto failed;
    if (width != t->width || height != t->height)
    {
        if (!request_resize(t, width, height))
        {
            fprintf(stderr, "winerdp: desktop resize to %ux%u rejected\n", width, height);
            goto failed;
        }
        fprintf(stderr, "winerdp: accepted client desktop %ux%u\n", width, height);
    }
    *ctx->snapshot = snapshot;
    *ctx->sent = sent;
    return TRUE;

failed:
    rdp_fb_destroy(&snapshot);
    rdp_fb_destroy(&sent);
    return FALSE;
}

static BOOL activate(freerdp_peer *peer)
{
    struct rdp_transport *t = peer->ContextExtra;
    struct peer_context *ctx = (struct peer_context *)peer->context;

    if (!post_connect(peer)) return FALSE;
    ctx->active = ctx->refresh = ctx->pointer_pending = 1;
    ctx->pointer_position_serial = monotonic_ns();
    fprintf(stderr, "winerdp: authenticated peer activated (%ux%u)\n", t->width, t->height);
    pthread_mutex_lock(&t->mutex);
    t->active = 1;
    pthread_mutex_unlock(&t->mutex);
    return TRUE;
}

/* The peer worker is the sole producer of RDP pointer PDUs. A separate
 * latest-state mailbox keeps application cursor handles out of FreeRDP. */
static void send_pointer(freerdp_peer *peer)
{
    struct peer_context *ctx = (struct peer_context *)peer->context;
    struct rdp_transport *t = peer->ContextExtra;
    rdpUpdate *update = peer->context->update;
    struct rdp_cursor_shape shape = { .magic = RDP_CURSOR_MAGIC, .kind = RDP_CURSOR_DEFAULT };
    struct rdp_cursor_position pos;
    POINTER_SYSTEM_UPDATE system = {0};
    POINTER_NEW_UPDATE pointer = {0};
    POINTER_POSITION_UPDATE position = {0};
    BOOL ok = FALSE;
    unsigned int limit;

    if (ctx->suppress || !update || !update->pointer) return;
    if (!rdp_cursor_read(t->endpoint, 0, &shape, sizeof(shape)) || !rdp_cursor_valid(&shape))
    {
        memset(&shape, 0, sizeof(shape));
        shape.magic = RDP_CURSOR_MAGIC;
        shape.kind = RDP_CURSOR_DEFAULT;
    }
    if (ctx->pointer_pending || memcmp(&shape, &ctx->pointer_shape, sizeof(shape)))
    {
        limit = freerdp_settings_get_uint32(peer->context->settings, FreeRDP_LargePointerFlag) &
                LARGE_POINTER_FLAG_96x96 ? 96 : 32;
        if (shape.kind == RDP_CURSOR_SHAPE && shape.width <= limit && shape.height <= limit &&
            freerdp_settings_get_uint32(peer->context->settings, FreeRDP_PointerCacheSize) &&
            update->pointer->PointerNew)
        {
            pointer.xorBpp = shape.bpp;
            pointer.colorPtrAttr.cacheIndex = 0;
            pointer.colorPtrAttr.hotSpotX = shape.hot_x;
            pointer.colorPtrAttr.hotSpotY = shape.hot_y;
            pointer.colorPtrAttr.width = shape.width;
            pointer.colorPtrAttr.height = shape.height;
            pointer.colorPtrAttr.lengthXorMask = shape.xor_len;
            pointer.colorPtrAttr.lengthAndMask = shape.and_len;
            pointer.colorPtrAttr.xorMaskData = shape.xor_bits;
            pointer.colorPtrAttr.andMaskData = shape.and_bits;
            ok = update->pointer->PointerNew(peer->context, &pointer);
        }
        if (!ok && update->pointer->PointerSystem)
        {
            system.type = shape.kind == RDP_CURSOR_HIDDEN ? SYSPTR_NULL : SYSPTR_DEFAULT;
            ok = update->pointer->PointerSystem(peer->context, &system);
        }
        /* Do not flood a broken client or terminate a working graphics
         * connection just because a cursor update was unsupported. */
        if (!ok) fprintf(stderr, "winerdp: pointer update unavailable or failed\n");
        else if (ctx->pointer_pending) fprintf(stderr, "winerdp: initial system/shape pointer sent\n");
        ctx->pointer_shape = shape;
        ctx->pointer_pending = 0;
    }
    if (rdp_cursor_read(t->endpoint, 1, &pos, sizeof(pos)) &&
        pos.serial > ctx->pointer_position_serial)
    {
        ctx->pointer_position_serial = pos.serial;
        position.xPos = pos.x < 0 ? 0 : (uint32_t)pos.x >= t->width ? t->width - 1 : (uint32_t)pos.x;
        position.yPos = pos.y < 0 ? 0 : (uint32_t)pos.y >= t->height ? t->height - 1 : (uint32_t)pos.y;
        if (update->pointer->PointerPosition && !update->pointer->PointerPosition(peer->context, &position))
            fprintf(stderr, "winerdp: pointer position update failed\n");
    }
}

static BOOL refresh_rect(rdpContext *context, BYTE count, const RECTANGLE_16 *areas)
{
    ((struct peer_context *)context)->refresh = 1;
    fprintf(stderr, "winerdp: client requested bitmap refresh (%u rectangles)\n", count);
    return TRUE;
}

static BOOL suppress_output(rdpContext *context, BYTE allow, const RECTANGLE_16 *area)
{
    struct peer_context *ctx = (struct peer_context *)context;
    ctx->suppress = !allow;
    fprintf(stderr, "winerdp: client output %s\n", allow ? "resumed" : "suppressed");
    if (allow) ctx->refresh = ctx->pointer_pending = 1;
    return TRUE;
}

#ifdef HAVE_FREERDP_GFX
#define GFX_MAX_FRAME_BYTES (16u * 1024 * 1024)

static UINT gfx_ack(RdpgfxServerContext *gfx, const RDPGFX_FRAME_ACKNOWLEDGE_PDU *ack)
{
    struct peer_context *ctx = gfx->custom;

    struct rdp_transport *t = ctx->context.peer->ContextExtra;
    unsigned int i, slot, desired;
    uint64_t now = monotonic_ns(), rtt;

    for (i = 0; i < ctx->gfx_inflight; ++i)
    {
        slot = (ctx->gfx_head + i) % 4;
        if (ctx->gfx_pending[slot].id != ack->frameId) continue;
        rtt = now - ctx->gfx_pending[slot].sent_at;
        ctx->gfx_last_ack_ns = now;
        if (!ctx->gfx_min_rtt_ns || rtt < ctx->gfx_min_rtt_ns) ctx->gfx_min_rtt_ns = rtt;
        if (ack->queueDepth == SUSPEND_FRAME_ACKNOWLEDGEMENT || ack->queueDepth > 262144 ||
            rtt > ctx->gfx_min_rtt_ns + 50000000ULL) ctx->gfx_congested = 1;
        ctx->gfx_rtt_ns = ctx->gfx_rtt_ns ? (7 * ctx->gfx_rtt_ns + rtt) / 8 : rtt;
        ctx->gfx_head = (slot + 1) % 4;
        ctx->gfx_inflight -= i + 1;
        ctx->stats_acks += i + 1;

        /* Pipeline just enough frames to cover measured ACK latency.
         * A reported decoder backlog reduces the window. Zero means
         * queue depth unavailable, not a guarantee of an empty queue. */
        desired = 1 + (ctx->gfx_rtt_ns * t->fps / 1000000000ULL);
        if (desired > t->gfx_max_inflight) desired = t->gfx_max_inflight;
        if (ack->queueDepth == SUSPEND_FRAME_ACKNOWLEDGEMENT)
            ctx->gfx_window = 1; /* retain fail-closed ACK timeout */
        else if (ack->queueDepth > 262144)
        {
            if (ctx->gfx_window > 1) --ctx->gfx_window;
        }
        else if (desired > ctx->gfx_window) ++ctx->gfx_window;
        else ctx->gfx_window = desired;
        break;
    }
    return CHANNEL_RC_OK;
}

/* A new encoder is necessary on a full refresh. FreeRDP 3.33's reset
 * reallocates YUV buffers but does not clear all change-detection state. */
static H264_CONTEXT *gfx_try_encoder(struct rdp_transport *t, unsigned int bitrate, int hardware)
{
    H264_CONTEXT *encoder = h264_context_new(TRUE);

    if (encoder &&
        (!h264_context_set_option(encoder, H264_CONTEXT_OPTION_HW_ACCEL, hardware) ||
         !h264_context_set_option(encoder, H264_CONTEXT_OPTION_RATECONTROL, H264_RATECONTROL_VBR) ||
         !h264_context_set_option(encoder, H264_CONTEXT_OPTION_BITRATE, bitrate) ||
         !h264_context_set_option(encoder, H264_CONTEXT_OPTION_FRAMERATE, t->fps) ||
         !h264_context_set_option(encoder, H264_CONTEXT_OPTION_USAGETYPE,
                                  t->video_content ? H264_CAMERA_VIDEO_REAL_TIME : H264_SCREEN_CONTENT_REAL_TIME) ||
         !h264_context_reset(encoder, t->width, t->height)))
    {
        h264_context_free(encoder);
        encoder = NULL;
    }
    return encoder;
}

static H264_CONTEXT *gfx_new_encoder(struct rdp_transport *t, unsigned int bitrate)
{
    H264_CONTEXT *encoder = gfx_try_encoder(t, bitrate, t->hw_requested);

    if (!encoder && t->hw_requested)
    {
        fprintf(stderr, "winerdp: hardware encoder request failed, trying software H.264\n");
        encoder = gfx_try_encoder(t, bitrate, 0);
    }
    return encoder;
}

/* The codec is exclusively owned by the encoder thread during WORK.
 * The encoded buffer belongs to the codec until the next encode/reset.
 * Do not discard an encoded reference frame without forcing a reset. */
static void gfx_encode(struct peer_context *ctx)
{
    struct rdp_transport *t = ctx->context.peer->ContextExtra;
    struct gfx_encode_job *job = &ctx->gfx_job;
    const struct rdp_framebuffer *snapshot = job->snapshot;
    uint64_t start = monotonic_ns();
    INT32 encoded;

    job->result = -1;
    if (job->reset)
    {
        h264_context_free(ctx->encoder);
        if (!(ctx->encoder = gfx_new_encoder(t, job->bitrate))) goto done;
    }
    if (h264_context_get_option(ctx->encoder, H264_CONTEXT_OPTION_BITRATE) != job->bitrate &&
        !h264_context_set_option(ctx->encoder, H264_CONTEXT_OPTION_BITRATE, job->bitrate)) goto done;
    if (ctx->gfx_avc444)
    {
        RDPGFX_AVC444_BITMAP_STREAM *avc = &job->avc444;
        RDPGFX_AVC420_BITMAP_STREAM *first = &avc->bitstream[0], *second = &avc->bitstream[1];
        uint64_t first_size, second_size;

        /* AVC444 v1 is supported by RDPGFX 10.x. A chroma-only result
         * comes back in the auxiliary slot but the wire format always
         * uses bitstream[0] for the first (or only) stream. */
        encoded = avc444_compress(ctx->encoder, snapshot->pixels, PIXEL_FORMAT_BGRX32,
                                  snapshot->stride, snapshot->width, snapshot->height, 1, &job->rect,
                                  &avc->LC, &first->data, &first->length, &second->data, &second->length,
                                  &first->meta, &second->meta);
        if (encoded < 0) goto done;
        if (!encoded)
        {
            job->result = !job->full && !first->meta.numRegionRects && !second->meta.numRegionRects ? 0 : 2;
            goto done;
        }
        if (avc->LC > 2) goto done;
        if (avc->LC == 2)
        {
            free_h264_metablock(&first->meta);
            *first = *second;
            memset(second, 0, sizeof(*second));
        }
        if (!first->data || !first->length || !first->meta.numRegionRects ||
            (!avc->LC && (!second->data || !second->length || !second->meta.numRegionRects)) ||
            (job->full && avc->LC))
        {
            job->result = 2;
            goto done;
        }
        first_size = 4 + 10ULL * first->meta.numRegionRects + first->length;
        second_size = avc->LC ? 0 : 4 + 10ULL * second->meta.numRegionRects + second->length;
        if (first_size >= (1ULL << 30) || first_size + second_size + 4 > GFX_MAX_FRAME_BYTES) goto done;
        avc->cbAvc420EncodedBitstream1 = (UINT32)first_size;
        job->payload = (size_t)(first_size + second_size + 4);
        job->result = 1;
    }
    else
    {
        encoded = avc420_compress(ctx->encoder, snapshot->pixels, PIXEL_FORMAT_BGRX32,
                                  snapshot->stride, snapshot->width, snapshot->height, &job->rect,
                                  &job->avc.data, &job->avc.length, &job->avc.meta);
        if (encoded < 0) goto done;
        if (!encoded && !job->avc.meta.numRegionRects && !job->full) job->result = 0;
        else if (!encoded || !job->avc.length || !job->avc.data || !job->avc.meta.numRegionRects) job->result = 2;
        else
        {
            uint64_t bytes = 4 + 10ULL * job->avc.meta.numRegionRects + job->avc.length;
            if (bytes > GFX_MAX_FRAME_BYTES) goto done;
            job->payload = (size_t)bytes;
            job->result = 1;
        }
    }
done:
    job->elapsed = monotonic_ns() - start;
}

static void *gfx_encode_thread(void *arg)
{
    struct peer_context *ctx = arg;

    pthread_mutex_lock(&ctx->gfx_mutex);
    while (!ctx->gfx_thread_stop)
    {
        while (!ctx->gfx_thread_stop && ctx->gfx_job_state != GFX_JOB_WORK)
            pthread_cond_wait(&ctx->gfx_cond, &ctx->gfx_mutex);
        if (ctx->gfx_thread_stop) break;
        pthread_mutex_unlock(&ctx->gfx_mutex);
        gfx_encode(ctx);
        pthread_mutex_lock(&ctx->gfx_mutex);
        ctx->gfx_job_state = GFX_JOB_READY;
        SetEvent(ctx->gfx_done);
    }
    pthread_mutex_unlock(&ctx->gfx_mutex);
    return NULL;
}

static int gfx_start_encoder_thread(struct peer_context *ctx)
{
    if (pthread_mutex_init(&ctx->gfx_mutex, NULL)) return 0;
    if (pthread_cond_init(&ctx->gfx_cond, NULL)) goto failed_mutex;
    if (!(ctx->gfx_done = CreateEvent(NULL, TRUE, FALSE, NULL))) goto failed_cond;
    if (pthread_create(&ctx->gfx_thread, NULL, gfx_encode_thread, ctx)) goto failed_event;
    ctx->gfx_thread_started = 1;
    return 1;
failed_event:
    CloseHandle(ctx->gfx_done);
    ctx->gfx_done = NULL;
failed_cond:
    pthread_cond_destroy(&ctx->gfx_cond);
failed_mutex:
    pthread_mutex_destroy(&ctx->gfx_mutex);
    return 0;
}

static void gfx_stop_encoder_thread(struct peer_context *ctx)
{
    if (!ctx->gfx_thread_started) return;
    pthread_mutex_lock(&ctx->gfx_mutex);
    ctx->gfx_thread_stop = 1;
    pthread_cond_signal(&ctx->gfx_cond);
    pthread_mutex_unlock(&ctx->gfx_mutex);
    pthread_join(ctx->gfx_thread, NULL);
    CloseHandle(ctx->gfx_done);
    pthread_cond_destroy(&ctx->gfx_cond);
    pthread_mutex_destroy(&ctx->gfx_mutex);
    ctx->gfx_done = NULL;
    ctx->gfx_thread_started = 0;
}

static enum gfx_job_state gfx_state(struct peer_context *ctx)
{
    enum gfx_job_state state;

    if (!ctx->gfx_thread_started) return ctx->gfx_job_state;
    pthread_mutex_lock(&ctx->gfx_mutex);
    state = ctx->gfx_job_state;
    pthread_mutex_unlock(&ctx->gfx_mutex);
    return state;
}

static void gfx_release_job(struct peer_context *ctx)
{
    /* Only after READY or after joining the thread. */
    free_h264_metablock(&ctx->gfx_job.avc.meta);
    free_h264_metablock(&ctx->gfx_job.avc444.bitstream[0].meta);
    free_h264_metablock(&ctx->gfx_job.avc444.bitstream[1].meta);
    memset(&ctx->gfx_job, 0, sizeof(ctx->gfx_job));
    if (ctx->gfx_thread_started) pthread_mutex_lock(&ctx->gfx_mutex);
    ctx->gfx_job_state = GFX_JOB_IDLE;
    if (ctx->gfx_thread_started) pthread_mutex_unlock(&ctx->gfx_mutex);
}

static UINT gfx_caps(RdpgfxServerContext *gfx, const RDPGFX_CAPS_ADVERTISE_PDU *advertise)
{
    struct peer_context *ctx = gfx->custom;
    struct rdp_transport *t = ctx->context.peer->ContextExtra;
    RDPGFX_CAPSET caps = {0};
    RDPGFX_CAPS_CONFIRM_PDU confirm = {&caps};
    RDPGFX_RESET_GRAPHICS_PDU reset = {0};
    RDPGFX_CREATE_SURFACE_PDU create = {0};
    RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU map = {0};
    MONITOR_DEF monitor = {0};
    unsigned int i;
    BOOL avc = FALSE;
    UINT rc;

    if (ctx->gfx_ready) return ERROR_INVALID_DATA;
    for (i = 0; i < advertise->capsSetCount; ++i)
    {
        const RDPGFX_CAPSET *candidate = &advertise->capsSets[i];
        BOOL supported_avc = FALSE;

        switch (candidate->version)
        {
        case RDPGFX_CAPVERSION_8: break;
        case RDPGFX_CAPVERSION_81:
            supported_avc = !!(candidate->flags & RDPGFX_CAPS_FLAG_AVC420_ENABLED);
            break;
        case RDPGFX_CAPVERSION_10:
        case RDPGFX_CAPVERSION_101:
        case RDPGFX_CAPVERSION_102:
        case RDPGFX_CAPVERSION_103:
        case RDPGFX_CAPVERSION_104:
        case RDPGFX_CAPVERSION_105:
        case RDPGFX_CAPVERSION_106:
        case RDPGFX_CAPVERSION_106_ERR:
        case RDPGFX_CAPVERSION_107:
            supported_avc = !(candidate->flags & RDPGFX_CAPS_FLAG_AVC_DISABLED);
            break;
        default: continue;
        }
        if (candidate->version > caps.version)
        {
            caps = *candidate;
            avc = supported_avc;
        }
    }
    if (!caps.version) return ERROR_NOT_SUPPORTED;
    ctx->gfx_target_bitrate = t->bitrate;
    if (avc && t->avc_requested) ctx->encoder = gfx_new_encoder(t, ctx->gfx_target_bitrate);
    ctx->gfx_avc444 = ctx->encoder && t->avc444_requested && caps.version >= RDPGFX_CAPVERSION_10;
    if (!ctx->encoder)
    {
        if (caps.version == RDPGFX_CAPVERSION_81) caps.flags &= ~RDPGFX_CAPS_FLAG_AVC420_ENABLED;
        else if (caps.version >= RDPGFX_CAPVERSION_10) caps.flags |= RDPGFX_CAPS_FLAG_AVC_DISABLED;
    }
    if ((rc = gfx->CapsConfirm(gfx, &confirm))) return rc;
    monitor.right = t->width - 1;
    monitor.bottom = t->height - 1;
    monitor.flags = 1; /* primary */
    reset.width = t->width;
    reset.height = t->height;
    reset.monitorCount = 1;
    reset.monitorDefArray = &monitor;
    create.surfaceId = map.surfaceId = 1;
    create.width = t->width;
    create.height = t->height;
    create.pixelFormat = GFX_PIXEL_FORMAT_XRGB_8888;
    if ((rc = gfx->ResetGraphics(gfx, &reset)) ||
        (rc = gfx->CreateSurface(gfx, &create)) ||
        (rc = gfx->MapSurfaceToOutput(gfx, &map))) return rc;
    if (ctx->encoder && t->async_requested)
    {
        if (gfx_start_encoder_thread(ctx)) fprintf(stderr, "winerdp: asynchronous encoder worker enabled\n");
        else fprintf(stderr, "winerdp: asynchronous encoder unavailable, using synchronous encoding\n");
    }
    ctx->gfx_ready = 1;
    ctx->gfx_window = 1;
    ctx->gfx_adapt_at = monotonic_ns();
    fprintf(stderr, "winerdp: RDPGFX surface ready, codec %s, max in-flight %u\n",
            ctx->encoder ? (ctx->gfx_avc444 ? "AVC444" : "AVC420") : "uncompressed", t->gfx_max_inflight);
    return CHANNEL_RC_OK;
}

#ifdef HAVE_FREERDP_AUDIO
/* The producer sends one 20 ms block of stereo PCM16LE at 48 kHz.
 * A private Unix datagram endpoint avoids unbounded queues, blocking
 * audio capture and any dependence on a physical host sound device. */
#define AUDIO_FRAMES 960
#define AUDIO_BYTES (AUDIO_FRAMES * 4)
#define AUDIO_MAX_PENDING 6

static void audio_open_source(struct rdp_transport *t)
{
    const char *path = getenv("WINE_RDP_AUDIO_SOCKET");
    struct sockaddr_un addr = {0};
    char dir[sizeof(addr.sun_path)], *slash;
    struct stat st;
    int fd, size = AUDIO_BYTES * 8;

    if (!path || !*path) return;
    if (path[0] != '/' || strlen(path) >= sizeof(addr.sun_path)) goto invalid;
    strcpy(dir, path);
    slash = strrchr(dir, '/');
    *slash = 0;
    if (!*dir || lstat(dir, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0077)) goto invalid;
    if ((fd = socket(AF_UNIX, SOCK_DGRAM, 0)) == -1) goto invalid;
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, path);
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) == -1 || fcntl(fd, F_SETFL, O_NONBLOCK) == -1 ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)))
    {
        close(fd);
        goto invalid;
    }
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    if (chmod(path, 0600))
    {
        close(fd);
        unlink(path);
        goto invalid;
    }
    strcpy(t->audio_path, path);
    t->audio_fd = fd;
    {
        const char *native = getenv("WINE_RDP_AUDIO_NATIVE");

        if (native && (!strcmp(native, "1") || !strcmp(native, "0")))
            t->audio_native = !strcmp(native, "1");
#ifdef WINE_RDP_ONLY
        else t->audio_native = 1;
#else
        else
        {
            const char *rdp_only = getenv("WINE_RDP_ONLY");
            t->audio_native = rdp_only && !strcmp(rdp_only, "1");
        }
#endif
    }
    fprintf(stderr, "winerdp: private PCM audio source ready (%s)\n", t->audio_native ? "native mixer" : "PulseAudio bridge");
    return;

invalid:
    fprintf(stderr, "winerdp: audio socket unavailable; continuing without audio\n");
}

/* Producers share a monotonic 20 ms clock. Accumulate independent
 * streams in two slots; emit a completed slot once and never replay a
 * stale one after congestion. Bound both work and summed amplitude. */
static int audio_mix_latest(struct rdp_transport *t, unsigned char *pcm)
{
    struct rdp_audio_packet packet;
    uint64_t now = monotonic_ns() / RDP_AUDIO_PERIOD_NS, slot;
    unsigned int i, j, index;
    ssize_t n;
    int32_t value;
    int16_t sample;
    unsigned char bytes[sizeof(packet) + 1];

    for (i = 0; i < 128; ++i)
    {
        n = recv(t->audio_fd, bytes, sizeof(bytes), 0);
        if (n < 0) break;
        if (!pcm || n != sizeof(packet)) continue;
        memcpy(&packet, bytes, sizeof(packet));
        slot = packet.slot;
        if (slot > now || now - slot > 1 || slot <= t->audio_last_slot) continue;
        index = slot % 2;
        if (t->audio_mix[index].slot != slot)
        {
            t->audio_mix[index].slot = slot;
            t->audio_mix[index].count = 0;
            memset(t->audio_mix[index].sum, 0, sizeof(t->audio_mix[index].sum));
        }
        if (t->audio_mix[index].count >= 64) continue;
        ++t->audio_mix[index].count;
        for (j = 0; j < RDP_AUDIO_SAMPLES; ++j)
            t->audio_mix[index].sum[j] += packet.samples[j];
    }
    if (!pcm)
    {
        memset(t->audio_mix, 0, sizeof(t->audio_mix));
        t->audio_last_slot = now;
        return 0;
    }
    if (!now || now - 1 <= t->audio_last_slot) return 0;
    slot = now - 1;
    index = slot % 2;
    /* Do not finalize an empty slot until a new tick, so slightly late
     * datagrams may still be collected during this interval. */
    if (t->audio_mix[index].slot != slot || !t->audio_mix[index].count) return 0;
    t->audio_last_slot = slot;
    for (j = 0; j < RDP_AUDIO_SAMPLES; ++j)
    {
        value = t->audio_mix[index].sum[j];
        sample = value > 32767 ? 32767 : value < -32768 ? -32768 : value;
        pcm[2 * j] = (unsigned char)sample;
        pcm[2 * j + 1] = (unsigned char)((uint16_t)sample >> 8);
    }
    t->audio_mix[index].count = 0;
    return 1;
}

static int audio_latest(struct rdp_transport *t, unsigned char *pcm)
{
    unsigned char block[AUDIO_BYTES + 1];
    ssize_t n;
    unsigned int i;
    int have = 0;

    if (t->audio_fd < 0) return 0;
    if (t->audio_native) return audio_mix_latest(t, pcm);
    for (i = 0; i < 32; ++i)
    {
        n = recv(t->audio_fd, block, sizeof(block), 0);
        if (n < 0) break;
        if (n != AUDIO_BYTES || !pcm) continue;
        memcpy(pcm, block, AUDIO_BYTES);
        have = 1;
    }
    /* If the bounded drain was exhausted, discard rather than send a
     * potentially stale sample. The next tick continues draining. */
    return have && i < 32;
}

static void audio_activated(RdpsndServerContext *snd)
{
    struct peer_context *ctx = snd->data;
    unsigned int i;

    for (i = 0; i < snd->num_client_formats; ++i)
    {
        const AUDIO_FORMAT *fmt = &snd->client_formats[i];
        if (fmt->wFormatTag != 1 || fmt->nChannels != 2 || fmt->nSamplesPerSec != 48000 ||
            fmt->wBitsPerSample != 16 || fmt->nBlockAlign != 4 ||
            fmt->nAvgBytesPerSec != 192000 || fmt->cbSize) continue;
        if (!snd->SelectFormat(snd, i))
        {
            ctx->audio_ready = 1;
            fprintf(stderr, "winerdp: RDPSND active, 48000 Hz stereo PCM\n");
            return;
        }
    }
    fprintf(stderr, "winerdp: client has no compatible PCM audio format\n");
}

static UINT audio_confirm(RdpsndServerContext *snd, BYTE block, UINT16 timestamp)
{
    struct peer_context *ctx = snd->data;
    if (ctx->audio_pending[block])
    {
        ctx->audio_pending[block] = 0;
        --ctx->audio_outstanding;
    }
    return CHANNEL_RC_OK;
}

static void audio_destroy(struct peer_context *ctx)
{
    if (ctx->sound) rdpsnd_server_context_free(ctx->sound);
    ctx->sound = NULL;
    ctx->audio_ready = 0;
}

/* Run on the authenticated peer worker, including all RDPSND callbacks. */
static void audio_tick(freerdp_peer *peer)
{
    struct peer_context *ctx = (struct peer_context *)peer->context;
    struct rdp_transport *t = peer->ContextExtra;
    unsigned char pcm[AUDIO_BYTES];
    HANDLE event;
    UINT rc;
    BYTE block;
    unsigned int i;

    if (t->audio_fd < 0) return;
    if (!ctx->active || !peer->authenticated || !ctx->vcm)
    {
        audio_latest(t, NULL);
        return;
    }
    if (!ctx->audio_tried)
    {
        ctx->audio_tried = 1;
        if (WTSVirtualChannelManagerIsChannelJoined(ctx->vcm, "rdpsnd") &&
            (ctx->sound = rdpsnd_server_context_new(ctx->vcm)))
        {
            RdpsndServerContext *snd = ctx->sound;
            snd->rdpcontext = peer->context;
            snd->data = ctx;
            snd->latency = 20;
            snd->server_formats = calloc(1, sizeof(*snd->server_formats));
            if (snd->server_formats)
            {
                snd->num_server_formats = 1;
                snd->src_format = snd->server_formats;
                snd->src_format->wFormatTag = 1; /* WAVE_FORMAT_PCM */
                snd->src_format->nChannels = 2;
                snd->src_format->nSamplesPerSec = 48000;
                snd->src_format->nAvgBytesPerSec = 192000;
                snd->src_format->nBlockAlign = 4;
                snd->src_format->wBitsPerSample = 16;
                snd->Activated = audio_activated;
                snd->ConfirmBlock = audio_confirm;
                if (snd->Initialize(snd, FALSE)) audio_destroy(ctx);
            }
            else audio_destroy(ctx);
        }
        if (!ctx->sound) fprintf(stderr, "winerdp: RDPSND unavailable for this peer\n");
    }
    if (ctx->sound && (event = rdpsnd_server_get_event_handle(ctx->sound)))
        for (i = 0; i < 32 && WaitForSingleObject(event, 0) == WAIT_OBJECT_0; ++i)
        {
            rc = rdpsnd_server_handle_messages(ctx->sound);
            if (rc == ERROR_NO_DATA) break;
            if (rc)
            {
                audio_destroy(ctx);
                break;
            }
        }
    if (!audio_latest(t, pcm) || !ctx->audio_ready ||
        ctx->audio_outstanding >= AUDIO_MAX_PENDING || peer->IsWriteBlocked(peer)) return;
    block = ctx->sound->block_no;
    if (ctx->audio_pending[block]) return;
    rc = ctx->sound->SendSamples(ctx->sound, pcm, AUDIO_FRAMES, (UINT16)(monotonic_ns() / 1000000));
    if (rc)
    {
        fprintf(stderr, "winerdp: RDPSND sample submission failed (%u)\n", rc);
        audio_destroy(ctx);
    }
    else if (ctx->sound->block_no != block)
    {
        ctx->audio_pending[block] = 1;
        ++ctx->audio_outstanding;
    }
}
#endif

static void gfx_destroy(struct peer_context *ctx)
{
    gfx_stop_encoder_thread(ctx);
    gfx_release_job(ctx);
    if (ctx->encoder) h264_context_free(ctx->encoder);
    if (ctx->gfx) rdpgfx_server_context_free(ctx->gfx);
    ctx->encoder = NULL;
    ctx->gfx = NULL;
}

static void channels_destroy(struct peer_context *ctx)
{
#ifdef HAVE_FREERDP_AUDIO
    audio_destroy(ctx);
#endif
    gfx_destroy(ctx);
    if (ctx->vcm && ctx->vcm != INVALID_HANDLE_VALUE) WTSCloseServer(ctx->vcm);
    ctx->vcm = NULL;
}

/* Return 1 to use gfx, 0 for classic bitmap fallback, -1 on error.
 * Keep all DVC and graphics operations on the existing peer worker. */
static int gfx_prepare(freerdp_peer *peer)
{
    struct peer_context *ctx = (struct peer_context *)peer->context;
    HANDLE event;
    BYTE state;

    if (!ctx->gfx || ctx->gfx_disabled || !ctx->active) return 0;
    if (!ctx->gfx_started) ctx->gfx_started = monotonic_ns();
    if (!freerdp_settings_get_bool(peer->context->settings, FreeRDP_SupportGraphicsPipeline) ||
        !WTSVirtualChannelManagerIsChannelJoined(ctx->vcm, "drdynvc"))
    {
        ctx->gfx_disabled = 1;
        return 0;
    }
    if (!WTSVirtualChannelManagerCheckFileDescriptor(ctx->vcm)) return -1;
    state = WTSVirtualChannelManagerGetDrdynvcState(ctx->vcm);
    if (!ctx->gfx_open && state == DRDYNVC_STATE_READY)
    {
        if (!ctx->gfx->Open(ctx->gfx))
        {
            ctx->gfx_disabled = 1;
            return 0;
        }
        ctx->gfx_open = 1;
    }
    if (ctx->gfx_open && (event = rdpgfx_server_get_event_handle(ctx->gfx)) &&
        WaitForSingleObject(event, 0) == WAIT_OBJECT_0 &&
        rdpgfx_server_handle_messages(ctx->gfx) != CHANNEL_RC_OK) return -1;
    if (!ctx->gfx_ready && (state == DRDYNVC_STATE_FAILED ||
        monotonic_ns() - ctx->gfx_started > 5000000000ULL))
    {
        /* Once the graphics channel opened, reconnect in classic mode
         * on failure rather than switch an ambiguously mapped client. */
        if (ctx->gfx_open) return -1;
        ctx->gfx_disabled = 1;
        return 0;
    }
    return 1;
}

static BOOL gfx_emit(freerdp_peer *peer, struct rdp_framebuffer *snapshot,
                     RDPGFX_SURFACE_COMMAND *command, size_t payload)
{
    struct peer_context *ctx = (struct peer_context *)peer->context;
    struct rdp_transport *t = peer->ContextExtra;
    RDPGFX_START_FRAME_PDU start = {0};
    RDPGFX_END_FRAME_PDU end = {0};
    UINT rc;
    unsigned int slot;
    uint64_t now = monotonic_ns();

    start.frameId = end.frameId = ++ctx->gfx_frame;
    start.timestamp = (UINT32)((now / 1000000) % 86400000);
    rc = ctx->gfx->SurfaceFrameCommand(ctx->gfx, command, &start, &end);
    if (rc) return FALSE;
    ++ctx->stats_frames;
    ctx->stats_bytes += payload;
    if (t->gfx_rate_limit)
    {
        /* Optional payload pacing (not a wire-rate or codec guarantee).
         * Bound the debt to one second so a large keyframe cannot stall
         * updates indefinitely. ACKs, input and audio continue to run. */
        uint64_t delay = (payload) * 8000000000ULL / t->gfx_rate_limit;
        ctx->gfx_budget_ns = monotonic_ns() + (delay > 1000000000ULL ? 1000000000ULL : delay);
    }
    if (!ctx->gfx_have_frame)
        fprintf(stderr, "winerdp: first RDPGFX frame submitted (hardware encoder option %u)\n",
                ctx->encoder ? h264_context_get_option(ctx->encoder, H264_CONTEXT_OPTION_HW_ACCEL) : 0);
    ctx->gfx_have_frame = 1;
    ctx->gfx_serial = snapshot->serial;
    slot = (ctx->gfx_head + ctx->gfx_inflight) % 4;
    ctx->gfx_pending[slot].id = ctx->gfx_frame;
    ctx->gfx_pending[slot].sent_at = monotonic_ns();
    ++ctx->gfx_inflight;
    return WTSVirtualChannelManagerCheckFileDescriptor(ctx->vcm);
}

static BOOL gfx_finish_encode(freerdp_peer *peer, struct rdp_framebuffer *snapshot)
{
    struct peer_context *ctx = (struct peer_context *)peer->context;
    struct gfx_encode_job *job = &ctx->gfx_job;
    RDPGFX_SURFACE_COMMAND cmd = {0};
    BOOL ok = TRUE;

    if (job->result < 0)
    {
        gfx_release_job(ctx);
        return FALSE;
    }
    if (ctx->suppress || ctx->refresh)
    {
        /* A refresh/suppress arrived during encoding. Do not send a
         * stale reference frame after resumption. */
        ctx->refresh = ctx->gfx_reset_encoder = 1;
        gfx_release_job(ctx);
        return TRUE;
    }
    if (job->result == 1)
    {
        if (ctx->gfx_inflight >= ctx->gfx_window) return TRUE;
        if (peer->IsWriteBlocked(peer))
        {
            ++ctx->stats_blocked;
            ctx->gfx_congested = 1;
            return peer->DrainOutputBuffer(peer) >= 0;
        }
        cmd.surfaceId = 1;
        cmd.format = PIXEL_FORMAT_BGRX32;
        cmd.width = cmd.right = snapshot->width;
        cmd.height = cmd.bottom = snapshot->height;
        cmd.codecId = ctx->gfx_avc444 ? RDPGFX_CODECID_AVC444 : RDPGFX_CODECID_AVC420;
        cmd.extra = ctx->gfx_avc444 ? (void *)&job->avc444 : (void *)&job->avc;
        ok = gfx_emit(peer, snapshot, &cmd, job->payload);
        ctx->gfx_empty_retries = 0;
    }
    else if (job->result == 0) ++ctx->stats_nochange;
    else if (job->result == 2)
    {
        /* Codec history advanced without sending a changed frame. */
        ctx->refresh = ctx->gfx_reset_encoder = 1;
        ok = ++ctx->gfx_empty_retries <= 3;
    }
    else ok = FALSE;
    ctx->stats_encode_ns += job->elapsed;
    ++ctx->stats_encode_count;
    gfx_release_job(ctx);
    return ok;
}

/* Optional AIMD controller. FreeRDP backends differ in whether they
 * apply a live bitrate change (OpenH264 supports it). This is a codec
 * request, not an enforced network bandwidth guarantee. */
static void gfx_adapt_bitrate(struct peer_context *ctx, struct rdp_transport *t, uint64_t now)
{
    unsigned int target = ctx->gfx_target_bitrate, floor = t->bitrate / 4;

    if (!t->gfx_adaptive || now - ctx->gfx_adapt_at < 1000000000ULL) return;
    if (floor < 1000000) floor = 1000000;
    if (ctx->gfx_congested)
    {
        target = target * 3 / 4;
        if (target < floor) target = floor;
    }
    else if (ctx->gfx_last_ack_ns && now - ctx->gfx_last_ack_ns < 1000000000ULL)
    {
        target += t->bitrate / 20;
        if (target > t->bitrate) target = t->bitrate;
    }
    ctx->gfx_target_bitrate = target;
    ctx->gfx_congested = 0;
    ctx->gfx_adapt_at = now;
}

static BOOL gfx_send(freerdp_peer *peer, struct rdp_framebuffer *snapshot, struct rdp_framebuffer *sent)
{
    struct peer_context *ctx = (struct peer_context *)peer->context;
    struct rdp_transport *t = peer->ContextExtra;
    RDPGFX_SURFACE_COMMAND cmd = {0};
    struct rdp_rect full = {0, 0, snapshot->width, snapshot->height}, dirty;
    enum gfx_job_state state;
    int force_full;
    uint64_t now = monotonic_ns();

    if (!ctx->gfx_ready || !peer->authenticated) return TRUE;
    if (!ctx->suppress && ctx->gfx_inflight &&
        now - ctx->gfx_pending[ctx->gfx_head].sent_at >= 5000000000ULL) return FALSE;
    gfx_adapt_bitrate(ctx, t, now);
    state = gfx_state(ctx);
    if (state == GFX_JOB_WORK) return TRUE;
    if (state == GFX_JOB_READY) return gfx_finish_encode(peer, snapshot);
    if (ctx->suppress || ctx->gfx_inflight >= ctx->gfx_window ||
        (ctx->refresh && ctx->gfx_inflight)) return TRUE;
    if (now < ctx->gfx_next_ns || now < ctx->gfx_budget_ns) return TRUE;
    if (peer->IsWriteBlocked(peer))
    {
        ++ctx->stats_blocked;
            ctx->gfx_congested = 1;
        return peer->DrainOutputBuffer(peer) >= 0;
    }
    pthread_mutex_lock(&t->mutex);
    if (!t->have_latest || (ctx->gfx_have_snapshot && snapshot->serial == t->latest.serial && !ctx->refresh))
    {
        pthread_mutex_unlock(&t->mutex);
        return TRUE;
    }
    force_full = !ctx->gfx_have_frame || ctx->refresh;
    dirty = !ctx->gfx_have_snapshot || force_full ? full : t->latest.damage;
    rdp_fb_clear_damage(snapshot);
    if (!rdp_fb_copy_rect(snapshot, &t->latest, dirty))
    {
        dirty = full;
        rdp_fb_copy_rect(snapshot, &t->latest, full);
    }
    if (ctx->gfx_have_snapshot && t->latest.serial > snapshot->serial)
        ctx->stats_coalesced += t->latest.serial - snapshot->serial - 1;
    snapshot->serial = t->latest.serial;
    ctx->gfx_have_snapshot = 1;
    ctx->gfx_serial = snapshot->serial;
    rdp_fb_clear_damage(&t->latest);
    pthread_mutex_unlock(&t->mutex);
    /* Never queue missed frame deadlines. Advance on the original
     * cadence when possible, but resume from now after a long stall. */
    {
        uint64_t period = 1000000000ULL / t->fps;
        if (!ctx->gfx_next_ns || now - ctx->gfx_next_ns >= period)
            ctx->gfx_next_ns = now;
        ctx->gfx_next_ns += period;
    }
    ctx->stats_copy_bytes += (uint64_t)(dirty.right - dirty.left) * (dirty.bottom - dirty.top) * 4;
    ctx->stats_dirty_pixels += (uint64_t)(dirty.right - dirty.left) * (dirty.bottom - dirty.top);
    ctx->refresh = 0;
    if (ctx->encoder)
    {
        struct gfx_encode_job *job = &ctx->gfx_job;

        job->snapshot = snapshot;
        job->rect = (RECTANGLE_16){dirty.left, dirty.top, dirty.right, dirty.bottom};
        job->full = force_full;
        job->bitrate = ctx->gfx_target_bitrate;
        job->reset = ctx->gfx_reset_encoder || (force_full && (ctx->gfx_have_frame || ctx->gfx_empty_retries));
        ctx->gfx_reset_encoder = 0;
        if (ctx->gfx_thread_started)
        {
            pthread_mutex_lock(&ctx->gfx_mutex);
            ctx->gfx_job_state = GFX_JOB_WORK;
            pthread_cond_signal(&ctx->gfx_cond);
            pthread_mutex_unlock(&ctx->gfx_mutex);
            return TRUE;
        }
        gfx_encode(ctx);
        ctx->gfx_job_state = GFX_JOB_READY;
        return gfx_finish_encode(peer, snapshot);
    }
    cmd.surfaceId = 1;
    cmd.format = PIXEL_FORMAT_BGRX32;
    cmd.left = dirty.left;
    cmd.top = dirty.top;
    cmd.right = dirty.right;
    cmd.bottom = dirty.bottom;
    cmd.width = dirty.right - dirty.left;
    cmd.height = dirty.bottom - dirty.top;
    cmd.codecId = RDPGFX_CODECID_UNCOMPRESSED;
    cmd.length = cmd.width * cmd.height * 4;
    if (cmd.width == snapshot->width)
        cmd.data = snapshot->pixels + (size_t)dirty.top * snapshot->stride;
    else
    {
        unsigned int row;
        size_t bytes = cmd.width * 4;

        /* In GFX mode the classic last-sent framebuffer is not needed.
         * Reuse its allocation as a tightly packed top-down rectangle. */
        for (row = 0; row < cmd.height; ++row)
            memcpy(sent->pixels + row * bytes,
                   snapshot->pixels + (size_t)(dirty.top + row) * snapshot->stride + dirty.left * 4, bytes);
        cmd.data = sent->pixels;
    }
    return gfx_emit(peer, snapshot, &cmd, cmd.length);
}
#endif

/* Called before waiting for network, input, frame or channel events.
 * A pending coalesced frame must not be stranded behind a lost wakeup
 * just because it arrived before the next allowed encode deadline. */
#ifdef HAVE_FREERDP_GFX
static DWORD gfx_wait_timeout(struct peer_context *ctx, DWORD timeout)
{
    struct rdp_transport *t = ctx->context.peer->ContextExtra;
    uint64_t now, deadline, delay;
    int pending;
    enum gfx_job_state state = gfx_state(ctx);

    if (state == GFX_JOB_WORK) return timeout;
    if (state == GFX_JOB_READY && ctx->gfx_inflight < ctx->gfx_window) return timeout > 2 ? 2 : timeout;
    if (!ctx->gfx_ready || ctx->suppress || ctx->gfx_inflight >= ctx->gfx_window ||
        (ctx->refresh && ctx->gfx_inflight)) return timeout;
    pthread_mutex_lock(&t->mutex);
    pending = t->have_latest && (ctx->refresh || !ctx->gfx_have_snapshot ||
                                 ctx->gfx_serial != t->latest.serial);
    pthread_mutex_unlock(&t->mutex);
    if (!pending) return timeout;
    now = monotonic_ns();
    deadline = ctx->gfx_next_ns > ctx->gfx_budget_ns ? ctx->gfx_next_ns : ctx->gfx_budget_ns;
    if (deadline <= now) return timeout > 1 ? 1 : timeout;
    delay = (deadline - now + 999999) / 1000000;
    return delay < timeout ? (DWORD)delay : timeout;
}
#endif

static BOOL setup_peer(freerdp_peer *peer, struct rdp_transport *t)
{
    rdpSettings *settings = peer->context->settings;
    rdpInput *input = peer->context->input;
    rdpUpdate *update = peer->context->update;
    BOOL enable_gfx = FALSE;
#if FREERDP_VERSION_MAJOR >= 3
    rdpPrivateKey *key;
    rdpCertificate *cert;
#endif
#ifdef HAVE_FREERDP_GFX
    struct peer_context *ctx = (struct peer_context *)peer->context;

    if (t->gfx_requested
#ifdef HAVE_FREERDP_AUDIO
        || t->audio_fd >= 0
#endif
        )
    {
        ctx->vcm = WTSOpenServerA((LPSTR)peer->context);
        if (ctx->vcm == INVALID_HANDLE_VALUE) ctx->vcm = NULL;
    }
    if (t->gfx_requested)
    {
        if (ctx->vcm && (ctx->gfx = rdpgfx_server_context_new(ctx->vcm)) &&
            ctx->gfx->Initialize(ctx->gfx, TRUE))
        {
            ctx->gfx->rdpcontext = peer->context;
            ctx->gfx->custom = ctx;
            ctx->gfx->CapsAdvertise = gfx_caps;
            ctx->gfx->FrameAcknowledge = gfx_ack;
            enable_gfx = TRUE;
        }
        else
        {
            gfx_destroy(ctx);
            fprintf(stderr, "winerdp: RDPGFX setup failed, using classic bitmaps\n");
        }
    }
#endif
#if FREERDP_VERSION_MAJOR >= 3
    if (!(key = freerdp_key_new_from_file(t->key))) return FALSE;
    if (!freerdp_settings_set_pointer_len(settings, FreeRDP_RdpServerRsaKey, key, 1))
    {
        freerdp_key_free(key);
        return FALSE;
    }
    if (!(cert = freerdp_certificate_new_from_file(t->cert))) return FALSE;
    if (!freerdp_settings_set_pointer_len(settings, FreeRDP_RdpServerCertificate, cert, 1))
    {
        freerdp_certificate_free(cert);
        return FALSE;
    }
    if (!freerdp_settings_set_string(settings, FreeRDP_AuthenticationPackageList, "ntlm,!kerberos") ||
        !freerdp_settings_set_bool(settings, FreeRDP_RdstlsSecurity, FALSE) ||
        !freerdp_settings_set_bool(settings, FreeRDP_AadSecurity, FALSE)) return FALSE;
#else
    if (!freerdp_settings_set_string(settings, FreeRDP_CertificateFile, t->cert) ||
        !freerdp_settings_set_string(settings, FreeRDP_PrivateKeyFile, t->key) ||
        !freerdp_settings_set_string(settings, FreeRDP_RdpKeyFile, t->key)) return FALSE;
#endif
    /* NLA negotiates TLS internally. Disabling bare TLS prevents fallback
     * to a mode in which the client has not authenticated via CredSSP. */
    if (!freerdp_settings_set_string(settings, FreeRDP_NtlmSamFile, t->sam) ||
        !freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity, TRUE) ||
        !freerdp_settings_set_bool(settings, FreeRDP_TlsSecurity, FALSE) ||
        !freerdp_settings_set_bool(settings, FreeRDP_RdpSecurity, FALSE) ||
        !freerdp_settings_set_bool(settings, FreeRDP_ExtSecurity, FALSE) ||
        !freerdp_settings_set_bool(settings, FreeRDP_Authentication, TRUE) ||
        !freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, t->width) ||
        !freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, t->height) ||
        !freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32) ||
        !freerdp_settings_set_bool(settings, FreeRDP_FastPathOutput, TRUE) ||
        !freerdp_settings_set_bool(settings, FreeRDP_SupportGraphicsPipeline, enable_gfx) ||
        !freerdp_settings_set_bool(settings, FreeRDP_RemoteFxCodec, FALSE) ||
        !freerdp_settings_set_bool(settings, FreeRDP_NSCodec, FALSE) ||
        !freerdp_settings_set_bool(settings, FreeRDP_RefreshRect, TRUE) ||
        !freerdp_settings_set_bool(settings, FreeRDP_SuppressOutput, TRUE)) return FALSE;

#ifdef RDP_NTLM_IDENTITY_CALLBACK
    peer->SspiNtlmHashCallback = ntlm_hash;
#endif
    peer->Logon = logon;
    peer->PostConnect = post_connect;
    peer->Activate = activate;
    input->KeyboardEvent = keyboard;
    input->UnicodeKeyboardEvent = unicode_keyboard;
    input->MouseEvent = mouse;
    input->ExtendedMouseEvent = extended_mouse;
    input->SynchronizeEvent = synchronize;
    update->RefreshRect = refresh_rect;
    update->SuppressOutput = suppress_output;
    /* The optional channel manager handles only RDPGFX and RDPSND.
     * No clipboard, drive, printer or microphone forwarding. */
    return peer->Initialize(peer);
}

static BOOL submit_tiles(freerdp_peer *peer, struct rdp_framebuffer *snapshot,
                         struct rdp_framebuffer *sent, BITMAP_DATA *bitmaps, unsigned int count)
{
    struct peer_context *ctx = (struct peer_context *)peer->context;
    BITMAP_UPDATE update = {0};
    unsigned int i, row, x, y, w, h;
    size_t offset;

    update.number = count;
    update.rectangles = bitmaps;
    update.skipCompression = TRUE;
    if (!peer->context->update->BitmapUpdate(peer->context, &update))
    {
        fprintf(stderr, "winerdp: BitmapUpdate failed (%u rectangles)\n", count);
        return FALSE;
    }
    for (i = 0; i < count; ++i)
    {
        BITMAP_DATA *bitmap = &bitmaps[i];
        x = bitmap->destLeft;
        y = bitmap->destTop;
        w = bitmap->width;
        h = bitmap->height;
        ++ctx->stats_tiles;
        ctx->stats_bytes += bitmap->bitmapLength;
        if (ctx->refreshing && !ctx->refresh_tiles++)
            fprintf(stderr, "winerdp: first bitmap tile submitted (%u bytes)\n", bitmap->bitmapLength);
        for (row = 0; row < h; ++row)
        {
            offset = (size_t)(y + row) * snapshot->stride + x * 4;
            memcpy(sent->pixels + offset, snapshot->pixels + offset, w * 4);
        }
    }
    return TRUE;
}

static BOOL send_tiles(freerdp_peer *peer, struct rdp_framebuffer *snapshot,
                       struct rdp_framebuffer *sent)
{
    struct peer_context *ctx = (struct peer_context *)peer->context;
    struct rdp_transport *t = peer->ContextExtra;
    unsigned int x, y, w, h, count = 0, scanned = 0, index, batch = 0;
    unsigned int columns = (snapshot->width + RDP_TILE_WIDTH - 1) / RDP_TILE_WIDTH;
    unsigned int total = columns * ((snapshot->height + RDP_TILE_HEIGHT - 1) / RDP_TILE_HEIGHT);
    uint8_t tiles[TILE_BATCH][RDP_TILE_WIDTH * RDP_TILE_HEIGHT * 4];
    BITMAP_DATA bitmaps[TILE_BATCH] = {0}, *bitmap;
    unsigned int limit = freerdp_settings_get_uint32(peer->context->settings, FreeRDP_MultifragMaxRequestSize);
    unsigned int bytes = 4, tile_bytes;
    uint64_t start = monotonic_ns();

    /* Never rely on fragmentation for clients that did not advertise
     * adequate reassembly space. A single tile is always below 16 KiB. */
    if (!limit) limit = sizeof(tiles[0]) + 22;
    if (limit > BITMAP_PDU_LIMIT) limit = BITMAP_PDU_LIMIT;
    if (limit < sizeof(tiles[0]) + 22) limit = sizeof(tiles[0]) + 22;

    if (!ctx->active || ctx->suppress || !peer->authenticated) return TRUE;
    if (peer->IsWriteBlocked(peer))
    {
        if (!ctx->write_blocked) fprintf(stderr, "winerdp: bitmap transport write blocked\n");
        ctx->write_blocked = 1;
        ++ctx->stats_blocked;
        ctx->pending = 1;
        return peer->DrainOutputBuffer(peer) >= 0;
    }
    if (ctx->write_blocked) fprintf(stderr, "winerdp: bitmap transport writable again\n");
    ctx->write_blocked = 0;
    pthread_mutex_lock(&t->mutex);
    if (!ctx->have_snapshot || snapshot->serial != t->latest.serial)
    {
        memcpy(snapshot->pixels, t->latest.pixels, snapshot->size);
        snapshot->serial = t->latest.serial;
        ctx->have_snapshot = ctx->pending = 1;
    }
    pthread_mutex_unlock(&t->mutex);
    if (!ctx->pending && !ctx->refresh) return TRUE;
    if (ctx->refresh)
    {
        memset(sent->pixels, 0, sent->size);
        ctx->refresh = 0;
        ctx->refreshing = ctx->pending = 1;
        ctx->refresh_tiles = ctx->next_tile = 0;
        fprintf(stderr, "winerdp: starting bitmap refresh, framebuffer serial %llu, size %ux%u\n",
                (unsigned long long)snapshot->serial, snapshot->width, snapshot->height);
    }

    while (scanned++ < total)
    {
        index = ctx->next_tile;
        x = index % columns * RDP_TILE_WIDTH;
        y = index / columns * RDP_TILE_HEIGHT;
        w = snapshot->width - x < RDP_TILE_WIDTH ? snapshot->width - x : RDP_TILE_WIDTH;
        h = snapshot->height - y < RDP_TILE_HEIGHT ? snapshot->height - y : RDP_TILE_HEIGHT;
        if (!rdp_bitmap_tile_changed(snapshot, sent, x, y, w, h))
        {
            ctx->next_tile = (index + 1) % total;
            continue;
        }
        tile_bytes = w * h * 4 + 18;
        if (batch && (batch == TILE_BATCH || bytes + tile_bytes > limit))
        {
            if (!submit_tiles(peer, snapshot, sent, bitmaps, batch)) return FALSE;
            count += batch;
            batch = 0;
            bytes = 4;
        }
        if (!batch && (count >= TILE_LIMIT || peer->IsWriteBlocked(peer) ||
                       (count && monotonic_ns() - start >= SEND_BUDGET_NS))) return TRUE;
        if (is_stopping(t)) return FALSE;
        bitmap = &bitmaps[batch];
        memset(bitmap, 0, sizeof(*bitmap));
        bitmap->bitsPerPixel = 32;
        bitmap->bitmapDataStream = tiles[batch];
        bitmap->bitmapLength = rdp_bitmap_pack_tile(snapshot, x, y, w, h, tiles[batch], sizeof(tiles[batch]));
        if (!bitmap->bitmapLength) return FALSE;
        bitmap->destLeft = x;
        bitmap->destTop = y;
        bitmap->destRight = x + w - 1;
        bitmap->destBottom = y + h - 1;
        bitmap->width = w;
        bitmap->height = h;
        bytes += tile_bytes;
        ++batch;
        ctx->next_tile = (index + 1) % total;
    }
    if (batch && !submit_tiles(peer, snapshot, sent, bitmaps, batch)) return FALSE;
    ctx->pending = 0;
    if (ctx->refreshing)
    {
        fprintf(stderr, "winerdp: bitmap refresh complete, %u tiles submitted, framebuffer serial %llu\n",
                ctx->refresh_tiles, (unsigned long long)snapshot->serial);
        ctx->refreshing = 0;
    }
    return TRUE;
}

static void serve_peer(struct rdp_transport *t, int fd)
{
    freerdp_peer *peer = NULL;
    struct rdp_framebuffer snapshot = {0}, sent = {0};
    struct timeval timeout = {10, 0};
    HANDLE handles[37];
    DWORD count, result, network_count, wait_ms;
#ifdef HAVE_FREERDP_GFX
    int gfx_mode;
    HANDLE event;
#endif
    struct peer_context *ctx;
    BOOL context_created = FALSE;
    int interrupt_fd, one = 1;

    /* Low latency for small control/channel PDUs as well as video. */
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    if ((interrupt_fd = dup(fd)) == -1) { close(fd); return; }
    fcntl(interrupt_fd, F_SETFD, FD_CLOEXEC);
    pthread_mutex_lock(&t->mutex);
    if (t->resize_state == RESIZE_APPLYING)
    {
        pthread_mutex_unlock(&t->mutex);
        close(interrupt_fd);
        close(fd);
        return;
    }
    if (t->resize_state == RESIZE_OK || t->resize_state == RESIZE_FAILED) t->resize_state = RESIZE_IDLE;
    t->interrupt_fd = interrupt_fd;
    t->handshake_start = time(NULL);
    if (t->stopping) shutdown(interrupt_fd, SHUT_RDWR);
    pthread_mutex_unlock(&t->mutex);

    if (!(peer = freerdp_peer_new(fd))) { close(fd); goto done; }
    peer->ContextExtra = t;
    peer->ContextSize = sizeof(struct peer_context);
    if (!(context_created = freerdp_peer_context_new(peer))) goto done;
    ctx = (struct peer_context *)peer->context;
    ctx->snapshot = &snapshot;
    ctx->sent = &sent;
    if (!setup_peer(peer, t)) goto done;
    while (!is_stopping(t))
    {
        count = peer->GetEventHandles(peer, handles, 32);
        if (!count || count > 32) break;
        network_count = count;
        handles[count++] = t->frame_event;
#ifdef HAVE_FREERDP_GFX
        if (ctx->active && ctx->vcm)
        {
            if ((event = WTSVirtualChannelManagerGetEventHandle(ctx->vcm))) handles[count++] = event;
            if (ctx->gfx && !ctx->gfx_disabled &&
                (event = rdpgfx_server_get_event_handle(ctx->gfx))) handles[count++] = event;
#ifdef HAVE_FREERDP_AUDIO
            if (ctx->sound && (event = rdpsnd_server_get_event_handle(ctx->sound))) handles[count++] = event;
#endif
        }
#endif
        /* Pending bitmap work gets a short continuation rather than a
         * 50 ms delay. The manual-reset event coalesces publications. */
        wait_ms = ctx->pending && !ctx->suppress ? 1 :
#ifdef HAVE_FREERDP_AUDIO
                  t->audio_fd >= 0 ? 10 :
#endif
                  50;
#ifdef HAVE_FREERDP_GFX
        if (ctx->gfx_done) handles[count++] = ctx->gfx_done;
        wait_ms = gfx_wait_timeout(ctx, wait_ms);
#endif
        result = WaitForMultipleObjects(count, handles, FALSE, wait_ms);
        if (result == WAIT_FAILED) break;
        pthread_mutex_lock(&t->mutex);
        ResetEvent(t->frame_event);
        pthread_mutex_unlock(&t->mutex);
#ifdef HAVE_FREERDP_GFX
        if (ctx->gfx_done)
        {
            pthread_mutex_lock(&ctx->gfx_mutex);
            ResetEvent(ctx->gfx_done);
            pthread_mutex_unlock(&ctx->gfx_mutex);
        }
#endif
        if (result < WAIT_OBJECT_0 + network_count || peer->HasMoreToRead(peer))
            if (!peer->CheckFileDescriptor(peer))
            {
                fprintf(stderr, "winerdp: peer protocol processing ended (authenticated %d, active %d)\n",
                        peer->authenticated, ((struct peer_context *)peer->context)->active);
                break;
            }
        if (!ctx->active)
        {
            if (time(NULL) - t->handshake_start > 30) break;
            continue;
        }
#ifdef HAVE_FREERDP_GFX
        gfx_mode = gfx_prepare(peer);
        if (gfx_mode < 0) { fprintf(stderr, "winerdp: RDPGFX negotiation failed\n"); break; }
        if (gfx_mode)
        {
            if (!gfx_send(peer, &snapshot, &sent)) { fprintf(stderr, "winerdp: RDPGFX frame failed or ACK timed out\n"); break; }
        }
        else
        {
            if (ctx->gfx_disabled && ctx->gfx)
            {
                gfx_destroy(ctx);
            }
            if (!send_tiles(peer, &snapshot, &sent)) break;
        }
#else
        if (!send_tiles(peer, &snapshot, &sent)) break;
#endif
        send_pointer(peer);
#ifdef HAVE_FREERDP_AUDIO
        audio_tick(peer);
#endif
#ifdef HAVE_FREERDP_GFX
        if (ctx->active && ctx->vcm &&
            !WTSVirtualChannelManagerCheckFileDescriptorEx(ctx->vcm, FALSE)) break;
#endif
        if (t->stats_enabled) report_transport_stats((struct peer_context *)peer->context);
    }

done:
    pthread_mutex_lock(&t->mutex);
    t->interrupt_fd = -1;
    t->active = 0;
    t->handshake_start = 0;
    t->head = t->count = 0;
    t->reset = 1;
    pthread_cond_signal(&t->input_ready);
    pthread_mutex_unlock(&t->mutex);
    shutdown(interrupt_fd, SHUT_RDWR);
    if (peer)
    {
        if (context_created)
        {
#ifdef HAVE_FREERDP_GFX
            channels_destroy((struct peer_context *)peer->context);
#endif
            peer->Disconnect(peer);
            freerdp_peer_context_free(peer);
        }
#if FREERDP_VERSION_MAJOR < 3
        /* FreeRDP 2 does not close unattached peer descriptors on free.
         * On context creation failure transport may already have closed
         * fd; shutdown above ensures no connection remains open. */
        else
        {
            struct stat st, original;
            if (!fstat(fd, &st) && !fstat(interrupt_fd, &original) &&
                st.st_dev == original.st_dev && st.st_ino == original.st_ino) close(fd);
        }
#endif
        freerdp_peer_free(peer);
    }
    close(interrupt_fd);
    rdp_fb_destroy(&snapshot);
    rdp_fb_destroy(&sent);
}

static void *worker_main(void *arg)
{
    struct rdp_transport *t = arg;
    struct pollfd pfd = {t->listen_fd, POLLIN, 0};
    int fd, ret;

    while (!is_stopping(t))
    {
#ifdef HAVE_FREERDP_AUDIO
        audio_latest(t, NULL);
#endif
        ret = poll(&pfd, 1, 100);
        if (ret < 0 && errno == EINTR) continue;
        if (ret < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) break;
        if (!(pfd.revents & POLLIN)) continue;
        if ((fd = accept(t->listen_fd, NULL, NULL)) == -1) continue;
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) == -1) { close(fd); continue; }
        fprintf(stderr, "winerdp: accepted TCP peer\n");
        serve_peer(t, fd);
    }
    pthread_mutex_lock(&t->mutex);
    t->alive = 0;
    pthread_mutex_unlock(&t->mutex);
    return NULL;
}

static void free_transport(struct rdp_transport *t)
{
    if (t->listen_fd != -1) close(t->listen_fd);
    if (t->frame_event) CloseHandle(t->frame_event);
#ifdef HAVE_FREERDP_AUDIO
    if (t->audio_fd >= 0)
    {
        close(t->audio_fd);
        unlink(t->audio_path);
    }
#endif
    rdp_fb_destroy(&t->latest);
    free(t->cert);
    free(t->key);
    free(t->sam);
    free(t->user);
    pthread_cond_destroy(&t->input_ready);
    pthread_mutex_destroy(&t->mutex);
    free(t);
}

static uint32_t resize_limit(const char *name, uint32_t fallback)
{
    const char *value = getenv(name);
    char *end;
    unsigned long limit;

    if (!value) return fallback;
    errno = 0;
    limit = strtoul(value, &end, 10);
    if (!errno && end != value && !*end && limit && limit <= RDP_FB_MAX_DIMENSION)
        return limit;
    fprintf(stderr, "winerdp: invalid %s; using %u\n", name, fallback);
    return fallback;
}

struct rdp_transport *rdp_transport_start(uint32_t width, uint32_t height, const char *endpoint)
{
    const char *cert = getenv("WINE_RDP_CERT"), *key = getenv("WINE_RDP_KEY");
    const char *sam = getenv("WINE_RDP_SAM"), *user = getenv("WINE_RDP_USER");
    const char *port = getenv("WINE_RDP_PORT");
    struct sockaddr_in addr = {0};
    struct rdp_transport *t;
    unsigned long value = 3389;
    char *end;
    WSADATA wsa;
    int error;

    if (!geteuid())
    {
        fprintf(stderr, "winerdp: refusing to start the listener as root\n");
        return NULL;
    }
    if (!valid_file(cert, 0))
    {
        fprintf(stderr, "winerdp: WINE_RDP_CERT must name a nonempty absolute regular certificate file with safe ownership and permissions\n");
        return NULL;
    }
    if (!valid_file(key, 1))
    {
        fprintf(stderr, "winerdp: WINE_RDP_KEY must name a private absolute regular key file owned by this user\n");
        return NULL;
    }
    if (!valid_file(sam, 1))
    {
        fprintf(stderr, "winerdp: WINE_RDP_SAM must name a private absolute regular SAM file owned by this user\n");
        return NULL;
    }
    if (!user || !*user)
    {
        fprintf(stderr, "winerdp: WINE_RDP_USER is missing or empty\n");
        return NULL;
    }
    if (!valid_tls_credentials(cert, key))
    {
        fprintf(stderr, "winerdp: FreeRDP could not load the RSA certificate or private key\n");
        return NULL;
    }
    if (port)
    {
        errno = 0;
        value = strtoul(port, &end, 10);
        if (errno || end == port || *end || value < 1024 || value > 65535)
        {
            fprintf(stderr, "winerdp: WINE_RDP_PORT must be an integer from 1024 to 65535\n");
            return NULL;
        }
    }
    if (!(t = calloc(1, sizeof(*t))))
    {
        fprintf(stderr, "winerdp: transport allocation failed\n");
        return NULL;
    }
    if (strlen(endpoint) >= sizeof(t->endpoint)) { free(t); return NULL; }
    strcpy(t->endpoint, endpoint);
    t->listen_fd = t->interrupt_fd = -1;
#ifdef HAVE_FREERDP_AUDIO
    t->audio_fd = -1;
#endif
    t->width = width;
    t->height = height;
    {
        const char *policy = getenv("WINE_RDP_RESIZE");

        t->fixed_size = policy && !strcmp(policy, "fixed");
        if (policy && !t->fixed_size && strcmp(policy, "client"))
            fprintf(stderr, "winerdp: unsupported WINE_RDP_RESIZE policy; using client sizing\n");
        t->min_width = resize_limit("WINE_RDP_MIN_WIDTH", 640);
        t->min_height = resize_limit("WINE_RDP_MIN_HEIGHT", 480);
        t->max_width = resize_limit("WINE_RDP_MAX_WIDTH", 4096);
        t->max_height = resize_limit("WINE_RDP_MAX_HEIGHT", 2160);
        if (t->min_width > t->max_width || t->min_height > t->max_height)
        {
            fprintf(stderr, "winerdp: inconsistent resize bounds; using defaults\n");
            t->min_width = 640;
            t->min_height = 480;
            t->max_width = 4096;
            t->max_height = 2160;
        }
    }
    t->port = value;
#ifdef HAVE_FREERDP_GFX
    {
        struct rdp_stream_options options;
        const char *gfx, *bitrate, *inflight, *async, *content, *adaptive;
        const char *fps = getenv("WINE_RDP_FPS");
        const char *gfx_fps = getenv("WINE_RDP_GFX_FPS");
        const char *rate = getenv("WINE_RDP_GFX_MAX_MBPS");
        unsigned long parsed;

        rdp_stream_options_init(&options);
        gfx = options.gfx;
        bitrate = options.bitrate;
        inflight = options.inflight;
        async = options.async;
        content = options.content;
        adaptive = options.adaptive;

        t->gfx_requested = gfx && (!strcmp(gfx, "raw") || !strcmp(gfx, "avc420") || !strcmp(gfx, "hw") ||
                                   !strcmp(gfx, "avc444"));
        t->avc_requested = gfx && strcmp(gfx, "raw");
        t->avc444_requested = gfx && !strcmp(gfx, "avc444");
        t->hw_requested = gfx && !strcmp(gfx, "hw");
        t->video_content = content && !strcmp(content, "video");
        t->gfx_adaptive = adaptive && !strcmp(adaptive, "1");
        t->async_requested = async && !strcmp(async, "1");
        t->fps = 60;
        t->bitrate = 10000000;
        t->gfx_max_inflight = 1;
        if (inflight && (parsed = strtoul(inflight, &end, 10)) >= 1 && parsed <= 4 && !*end)
            t->gfx_max_inflight = parsed;
        if (fps && (parsed = strtoul(fps, &end, 10)) >= 15 && parsed <= 240 && !*end) t->fps = parsed;
        if (gfx_fps && (parsed = strtoul(gfx_fps, &end, 10)) >= 15 && parsed <= 240 && !*end) t->fps = parsed;
        if (rate && (parsed = strtoul(rate, &end, 10)) >= 1 && parsed <= 1000 && !*end)
            t->gfx_rate_limit = (uint64_t)parsed * 1000000;
        if (bitrate && (parsed = strtoul(bitrate, &end, 10)) >= 1000000 && parsed <= 100000000 && !*end)
            t->bitrate = parsed;
        if (options.gaming)
            fprintf(stderr, "winerdp: gaming profile: requested codec '%s', fps %u, bitrate %u, in-flight %u, async %d, adaptive %d\n",
                    gfx, t->fps, t->bitrate, t->gfx_max_inflight, t->async_requested, t->gfx_adaptive);
        if (t->gfx_requested && rdp_fb_size(width, height) > GFX_MAX_FRAME_BYTES)
        {
            fprintf(stderr, "winerdp: RDPGFX unavailable at this resolution or WTS setup failed; using classic bitmaps\n");
            t->gfx_requested = 0;
        }
    }
#else
    if (getenv("WINE_RDP_GFX") || rdp_stream_is_gaming(getenv("WINE_RDP_PROFILE")))
        fprintf(stderr, "winerdp: built without optional RDPGFX support; using classic bitmaps\n");
#endif
    t->stats_enabled = getenv("WINE_RDP_STATS") && !strcmp(getenv("WINE_RDP_STATS"), "1");
    if ((error = pthread_mutex_init(&t->mutex, NULL)))
    {
        fprintf(stderr, "winerdp: transport mutex initialization failed: %s\n", strerror(error));
        free(t);
        return NULL;
    }
    if ((error = pthread_cond_init(&t->input_ready, NULL)))
    {
        fprintf(stderr, "winerdp: input condition initialization failed: %s\n", strerror(error));
        pthread_mutex_destroy(&t->mutex);
        free(t);
        return NULL;
    }
    if (!(t->cert = strdup(cert)) || !(t->key = strdup(key)) ||
        !(t->sam = strdup(sam)) || !(t->user = strdup(user)))
    {
        fprintf(stderr, "winerdp: transport configuration allocation failed\n");
        goto failed;
    }
    if (!valid_account(t))
    {
        fprintf(stderr, "winerdp: configured RDP user or SAM entry is invalid\n");
        goto failed;
    }
    if (!rdp_fb_init(&t->latest, width, height))
    {
        fprintf(stderr, "winerdp: transport framebuffer allocation failed\n");
        goto failed;
    }
    rdp_fb_clear(&t->latest, 0, 0, 0);
    if ((error = WSAStartup(MAKEWORD(2, 2), &wsa)))
    {
        fprintf(stderr, "winerdp: WSAStartup failed: %d\n", error);
        goto failed;
    }
    if (!(t->frame_event = CreateEvent(NULL, TRUE, FALSE, NULL)))
    {
        fprintf(stderr, "winerdp: frame wake event creation failed\n");
        goto failed_wsa;
    }
    if ((t->listen_fd = socket(AF_INET, SOCK_STREAM, 0)) == -1 ||
        fcntl(t->listen_fd, F_SETFD, FD_CLOEXEC) == -1 ||
        fcntl(t->listen_fd, F_SETFL, O_NONBLOCK) == -1)
    {
        fprintf(stderr, "winerdp: listener socket setup failed: %s\n", strerror(errno));
        goto failed_wsa;
    }
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(value);
    {
        int reuse = 1;
        setsockopt(t->listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    }
    if (bind(t->listen_fd, (struct sockaddr *)&addr, sizeof(addr)))
    {
        fprintf(stderr, "winerdp: bind 127.0.0.1:%lu failed: %s\n", value, strerror(errno));
        goto failed_wsa;
    }
    if (listen(t->listen_fd, 1))
    {
        fprintf(stderr, "winerdp: listen failed: %s\n", strerror(errno));
        goto failed_wsa;
    }
#ifdef HAVE_FREERDP_GFX
    if (t->gfx_requested || getenv("WINE_RDP_AUDIO_SOCKET"))
    {
        if (!WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi()))
        {
            t->gfx_requested = 0;
            fprintf(stderr, "winerdp: optional channel registration failed\n");
        }
#ifdef HAVE_FREERDP_AUDIO
        else audio_open_source(t);
#endif
    }
#endif
#ifndef HAVE_FREERDP_AUDIO
    if (getenv("WINE_RDP_AUDIO_SOCKET"))
        fprintf(stderr, "winerdp: built without optional RDPSND support\n");
#endif
    t->alive = 1;
    if ((error = pthread_create(&t->worker, NULL, worker_main, t)))
    {
        fprintf(stderr, "winerdp: listener thread creation failed: %s\n", strerror(error));
        goto failed_wsa;
    }
    fprintf(stderr, "winerdp: NLA listener ready on 127.0.0.1:%lu, desktop %ux%u (%s sizing)\n",
            value, width, height, t->fixed_size ? "fixed" : "client");
    return t;

failed_wsa:
    WSACleanup();
failed:
    free_transport(t);
    return NULL;
}

void rdp_transport_stop(struct rdp_transport *t)
{
    if (!t) return;
    pthread_mutex_lock(&t->mutex);
    t->stopping = 1;
    pthread_cond_signal(&t->input_ready);
    SetEvent(t->frame_event);
    if (t->interrupt_fd != -1) shutdown(t->interrupt_fd, SHUT_RDWR);
    pthread_mutex_unlock(&t->mutex);
    pthread_join(t->worker, NULL);
    WSACleanup();
    free_transport(t);
}

void rdp_transport_disconnect(struct rdp_transport *t)
{
    if (!t) return;
    pthread_mutex_lock(&t->mutex);
    if (t->interrupt_fd != -1) shutdown(t->interrupt_fd, SHUT_RDWR);
    pthread_mutex_unlock(&t->mutex);
}

unsigned int rdp_transport_port(struct rdp_transport *t)
{
    unsigned int port;
    if (!t) return 0;
    pthread_mutex_lock(&t->mutex);
    port = t->alive ? t->port : 0;
    pthread_mutex_unlock(&t->mutex);
    return port;
}

void rdp_transport_publish(struct rdp_transport *t, const struct rdp_framebuffer *frame)
{
    if (!t || pthread_mutex_trylock(&t->mutex)) return;
    if (frame->width != t->width || frame->height != t->height)
    {
        pthread_mutex_unlock(&t->mutex);
        return;
    }
    if (!t->have_latest || t->latest.serial != frame->serial)
    {
        /* Accumulate all damage until the GFX consumer snapshots it.
         * A skipped producer serial requires a full copy, not just the
         * last damage rectangle. Classic bitmap comparison is unchanged. */
        if (!t->have_latest || frame->serial != t->latest.serial + 1 ||
            !rdp_fb_copy_rect(&t->latest, frame, frame->damage))
        {
            struct rdp_rect full = {0, 0, frame->width, frame->height};
            rdp_fb_copy_rect(&t->latest, frame, full);
        }
        t->latest.serial = frame->serial;
        t->have_latest = 1;
        SetEvent(t->frame_event);
    }
    if (t->interrupt_fd != -1 && !t->active && t->handshake_start &&
        time(NULL) - t->handshake_start > 30) shutdown(t->interrupt_fd, SHUT_RDWR);
    pthread_mutex_unlock(&t->mutex);
}

int rdp_transport_take_resize(struct rdp_transport *t, uint32_t *width, uint32_t *height)
{
    int ret = 0;
    if (!t) return 0;
    pthread_mutex_lock(&t->mutex);
    if (!t->stopping && t->resize_state == RESIZE_PENDING)
    {
        *width = t->resize_width;
        *height = t->resize_height;
        t->resize_state = RESIZE_APPLYING;
        ret = 1;
    }
    pthread_mutex_unlock(&t->mutex);
    return ret;
}

void rdp_transport_finish_resize(struct rdp_transport *t, struct rdp_framebuffer *latest)
{
    pthread_mutex_lock(&t->mutex);
    if (latest)
    {
        rdp_fb_destroy(&t->latest);
        t->latest = *latest;
        memset(latest, 0, sizeof(*latest));
        t->width = t->latest.width;
        t->height = t->latest.height;
        t->have_latest = 1;
        t->head = t->count = 0;
        t->reset = 1;
        pthread_cond_signal(&t->input_ready);
        SetEvent(t->frame_event);
    }
    t->resize_state = latest ? RESIZE_OK : RESIZE_FAILED;
    pthread_mutex_unlock(&t->mutex);
}

int rdp_transport_next_input(struct rdp_transport *t, struct rdp_input_event *event,
                             uint32_t *width, uint32_t *height)
{
    struct timespec deadline;
    int ret = 0;

    if (!t) return 0;
    pthread_mutex_lock(&t->mutex);
    /* Bounded wait also lets the PE input worker observe its stop event.
     * Producers signal under the same mutex, including disconnect/reset. */
    if (!t->reset && !t->count && !t->stopping && !clock_gettime(CLOCK_REALTIME, &deadline))
    {
        deadline.tv_nsec += 20000000;
        if (deadline.tv_nsec >= 1000000000)
        {
            ++deadline.tv_sec;
            deadline.tv_nsec -= 1000000000;
        }
        pthread_cond_timedwait(&t->input_ready, &t->mutex, &deadline);
    }
    *width = t->width;
    *height = t->height;
    if (t->reset)
    {
        memset(event, 0, sizeof(*event));
        event->kind = RDP_INPUT_RESET;
        t->reset = 0;
        ret = 1;
    }
    else if (t->count)
    {
        *event = t->events[t->head];
        t->head = (t->head + 1) % INPUT_LIMIT;
        --t->count;
        ret = 1;
    }
    pthread_mutex_unlock(&t->mutex);
    return ret;
}
