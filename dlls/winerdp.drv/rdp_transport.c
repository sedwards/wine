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
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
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
#include "bitmap.h"

#define INPUT_LIMIT 512
#define TILE_LIMIT 128
#define TILE_BATCH 3
#define BITMAP_PDU_LIMIT 24576
#define SEND_BUDGET_NS 4000000

struct rdp_transport
{
    pthread_mutex_t mutex;
    pthread_t worker;
    HANDLE frame_event;
    int have_latest;
    int listen_fd, interrupt_fd, stopping, alive, reset;
    unsigned int port, head, count;
    uint32_t width, height;
    time_t handshake_start;
    int active, stats_enabled;
    char *cert, *key, *sam, *user;
    struct rdp_framebuffer latest;
    struct rdp_input_event events[INPUT_LIMIT];
};

struct peer_context
{
    rdpContext context;
    int active, suppress, refresh, refreshing, write_blocked, pending, have_snapshot;
    unsigned int next_tile;
    unsigned int refresh_tiles;
    uint64_t stats_since, stats_tiles, stats_bytes, stats_blocked;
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
    fprintf(stderr, "winerdp: transport stats tiles/s %.1f payload_mbps %.3f blocked_iterations %llu\n",
            ctx->stats_tiles / seconds, ctx->stats_bytes * 8 / (seconds * 1e6),
            (unsigned long long)ctx->stats_blocked);
    ctx->stats_since = now;
    ctx->stats_tiles = ctx->stats_bytes = ctx->stats_blocked = 0;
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

static BOOL post_connect(freerdp_peer *peer)
{
    struct rdp_transport *t = peer->ContextExtra;
    rdpSettings *settings = peer->context->settings;

    /* Fixed-size first implementation; the client must request this mode.
     * No implicit resize or color-depth conversion during activation. */
    UINT32 width = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
    UINT32 height = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
    UINT32 depth = freerdp_settings_get_uint32(settings, FreeRDP_ColorDepth);
    BOOL fastpath = freerdp_settings_get_bool(settings, FreeRDP_FastPathOutput);

    if (!peer->authenticated || width != t->width || height != t->height || depth != 32 || !fastpath)
    {
        fprintf(stderr, "winerdp: rejected peer capabilities: authenticated %d size %ux%u depth %u fastpath %d\n",
                peer->authenticated, width, height, depth, fastpath);
        return FALSE;
    }
    return TRUE;
}

static BOOL activate(freerdp_peer *peer)
{
    struct rdp_transport *t = peer->ContextExtra;
    struct peer_context *ctx = (struct peer_context *)peer->context;

    if (!post_connect(peer)) return FALSE;
    ctx->active = ctx->refresh = 1;
    fprintf(stderr, "winerdp: authenticated peer activated (%ux%u)\n", t->width, t->height);
    pthread_mutex_lock(&t->mutex);
    t->active = 1;
    pthread_mutex_unlock(&t->mutex);
    return TRUE;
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
    if (allow) ctx->refresh = 1;
    return TRUE;
}

static BOOL setup_peer(freerdp_peer *peer, struct rdp_transport *t)
{
    rdpSettings *settings = peer->context->settings;
    rdpInput *input = peer->context->input;
    rdpUpdate *update = peer->context->update;
#if FREERDP_VERSION_MAJOR >= 3
    rdpPrivateKey *key;
    rdpCertificate *cert;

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
        !freerdp_settings_set_bool(settings, FreeRDP_SupportGraphicsPipeline, FALSE) ||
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
    /* No channel callbacks or channel managers: no device, clipboard,
     * audio, drive, printer or dynamic virtual-channel forwarding. */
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
    HANDLE handles[33];
    DWORD count, result;
    struct peer_context *ctx;
    BOOL context_created = FALSE;
    int interrupt_fd;

    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    if ((interrupt_fd = dup(fd)) == -1) { close(fd); return; }
    fcntl(interrupt_fd, F_SETFD, FD_CLOEXEC);
    pthread_mutex_lock(&t->mutex);
    t->interrupt_fd = interrupt_fd;
    t->handshake_start = time(NULL);
    if (t->stopping) shutdown(interrupt_fd, SHUT_RDWR);
    pthread_mutex_unlock(&t->mutex);

    if (!(peer = freerdp_peer_new(fd))) { close(fd); goto done; }
    peer->ContextExtra = t;
    peer->ContextSize = sizeof(struct peer_context);
    if (!(context_created = freerdp_peer_context_new(peer))) goto done;
    if (!setup_peer(peer, t) ||
        !rdp_fb_init(&snapshot, t->width, t->height) ||
        !rdp_fb_init(&sent, t->width, t->height)) goto done;
    ctx = (struct peer_context *)peer->context;
    while (!is_stopping(t))
    {
        count = peer->GetEventHandles(peer, handles, 32);
        if (!count || count > 32) break;
        handles[count] = t->frame_event;
        /* Pending bitmap work gets a short continuation rather than a
         * 50 ms delay. The auto-reset event coalesces frame publications. */
        result = WaitForMultipleObjects(count + 1, handles, FALSE,
                                       ctx->pending && !ctx->suppress ? 1 : 50);
        if (result == WAIT_FAILED) break;
        if (result < WAIT_OBJECT_0 + count || peer->HasMoreToRead(peer))
            if (!peer->CheckFileDescriptor(peer))
            {
                fprintf(stderr, "winerdp: peer protocol processing ended (authenticated %d, active %d)\n",
                        peer->authenticated, ((struct peer_context *)peer->context)->active);
                break;
            }
        if (!((struct peer_context *)peer->context)->active && time(NULL) - t->handshake_start > 30)
            break;
        if (!send_tiles(peer, &snapshot, &sent)) break;
        if (t->stats_enabled) report_transport_stats((struct peer_context *)peer->context);
    }

done:
    pthread_mutex_lock(&t->mutex);
    t->interrupt_fd = -1;
    t->active = 0;
    t->handshake_start = 0;
    t->head = t->count = 0;
    t->reset = 1;
    pthread_mutex_unlock(&t->mutex);
    shutdown(interrupt_fd, SHUT_RDWR);
    if (peer)
    {
        if (context_created)
        {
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
    rdp_fb_destroy(&t->latest);
    free(t->cert);
    free(t->key);
    free(t->sam);
    free(t->user);
    pthread_mutex_destroy(&t->mutex);
    free(t);
}

struct rdp_transport *rdp_transport_start(uint32_t width, uint32_t height)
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
    t->listen_fd = t->interrupt_fd = -1;
    t->width = width;
    t->height = height;
    t->port = value;
    t->stats_enabled = getenv("WINE_RDP_STATS") && !strcmp(getenv("WINE_RDP_STATS"), "1");
    if ((error = pthread_mutex_init(&t->mutex, NULL)))
    {
        fprintf(stderr, "winerdp: transport mutex initialization failed: %s\n", strerror(error));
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
    if (!(t->frame_event = CreateEvent(NULL, FALSE, FALSE, NULL)))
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
    t->alive = 1;
    if ((error = pthread_create(&t->worker, NULL, worker_main, t)))
    {
        fprintf(stderr, "winerdp: listener thread creation failed: %s\n", strerror(error));
        goto failed_wsa;
    }
    fprintf(stderr, "winerdp: NLA listener ready on 127.0.0.1:%lu\n", value);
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
    if (!t || frame->width != t->width || frame->height != t->height) return;
    if (pthread_mutex_trylock(&t->mutex)) return;
    if (!t->have_latest || t->latest.serial != frame->serial)
    {
        /* A damage rectangle describes only the immediately preceding
         * committed frame. If publication skipped a serial, copy all. */
        const struct rdp_rect *r = &frame->damage;
        int y;

        if (t->have_latest && frame->serial == t->latest.serial + 1 &&
            r->left >= 0 && r->top >= 0 && r->right <= frame->width && r->bottom <= frame->height &&
            r->left < r->right && r->top < r->bottom)
        {
            for (y = r->top; y < r->bottom; ++y)
            {
                size_t offset = (size_t)y * frame->stride + r->left * 4;
                memcpy(t->latest.pixels + offset, frame->pixels + offset, (r->right - r->left) * 4);
            }
        }
        else memcpy(t->latest.pixels, frame->pixels, frame->size);
        t->latest.serial = frame->serial;
        t->have_latest = 1;
        SetEvent(t->frame_event);
    }
    if (t->interrupt_fd != -1 && !t->active && t->handshake_start &&
        time(NULL) - t->handshake_start > 30) shutdown(t->interrupt_fd, SHUT_RDWR);
    pthread_mutex_unlock(&t->mutex);
}

int rdp_transport_next_input(struct rdp_transport *t, struct rdp_input_event *event)
{
    int ret = 0;
    if (!t) return 0;
    pthread_mutex_lock(&t->mutex);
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
