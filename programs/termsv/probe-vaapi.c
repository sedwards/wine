/*
 * Experimental Wine RDP GPU support.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <libavutil/error.h>

#include "encoder_vaapi.h"

static double seconds(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return 0;
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int drain(struct rdp_vaapi_encoder *e, FILE *file, unsigned int *packets,
                 unsigned int *keyframes, size_t *bytes)
{
    struct rdp_vaapi_packet p;
    int ret;

    while ((ret = rdp_vaapi_receive(e, &p)) == 1)
    {
        if (!p.size || fwrite(p.data, 1, p.size, file) != p.size) return AVERROR(EIO);
        ++*packets;
        *keyframes += p.keyframe;
        *bytes += p.size;
    }
    return ret;
}

static unsigned int number(const char *text, unsigned int limit)
{
    char *end;
    unsigned long value;

    errno = 0;
    value = strtoul(text, &end, 10);
    return !errno && end != text && !*end && value <= limit ? (unsigned int)value : 0;
}

int main(int argc, char **argv)
{
    struct rdp_vaapi_config c = {0};
    struct rdp_vaapi_encoder *e = NULL;
    unsigned int count, i, row, x, packets = 0, keyframes = 0;
    uint8_t *pixels = NULL, *uv;
    size_t bytes = 0, luma;
    FILE *file = NULL;
    int ret, dmabuf, result = 1, roundtrip = 0;
    double start, elapsed;
    char error[128];

    if (argc < 3 || argc > 7 || (argc == 7 && strcmp(argv[6], "--dmabuf") && strcmp(argv[6], "--dmabuf-encode")))
    {
        fprintf(stderr, "Usage: %s RENDER_NODE OUTPUT.h264 [WIDTH HEIGHT FRAMES [--dmabuf|--dmabuf-encode]]\n", argv[0]);
        return 2;
    }
    if (argc != 3 && argc != 6 && argc != 7) return 2;
    c.render_node = argv[1];
    c.width = argc >= 6 ? number(argv[3], 4096) : 1280;
    c.height = argc >= 6 ? number(argv[4], 2160) : 720;
    count = argc >= 6 ? number(argv[5], 7200) : 300;
    c.fps = 60;
    c.bitrate = 10000000;
    dmabuf = argc == 7;
    c.import_dmabuf = dmabuf && !strcmp(argv[6], "--dmabuf-encode");
    if (!count) return 2;
    if ((ret = rdp_vaapi_create(&c, &e)) < 0) goto failed;
    if (dmabuf)
    {
        roundtrip = rdp_vaapi_test_dmabuf(e);
        if (roundtrip < 0)
        {
            if (c.import_dmabuf) { ret = roundtrip; goto failed; }
            fprintf(stderr, "DMA-BUF test failed; continuing independent VAAPI encode test: %s\n",
                    rdp_vaapi_error(roundtrip, error, sizeof(error)));
        }
    }
    luma = (size_t)c.width * c.height;
    ret = AVERROR(ENOMEM);
    if (!(pixels = malloc(luma + luma / 2))) goto failed;
    uv = pixels + luma;
    ret = AVERROR(EIO);
    /* Never replace an existing output file. */
    if (!(file = fopen(argv[2], "wbx"))) { perror(argv[2]); goto failed; }
    start = seconds();
    for (i = 0; i < count; ++i)
    {
        for (row = 0; row < c.height; ++row)
            for (x = 0; x < c.width; ++x)
                pixels[(size_t)row * c.width + x] = 16 + ((x / 8 + row / 8 + i * 3) % 220);
        for (row = 0; row < c.height / 2; ++row)
            for (x = 0; x < c.width; x += 2)
            {
                uv[(size_t)row * c.width + x] = 48 + (i % 144);
                uv[(size_t)row * c.width + x + 1] = 192 - (i % 144);
            }
        /* Drain after every submission. EAGAIN requires retry, not a
         * dropped reference frame. */
        ret = rdp_vaapi_submit_nv12(e, pixels, c.width, uv, c.width, i);
        if (ret == AVERROR(EAGAIN))
        {
            if ((ret = drain(e, file, &packets, &keyframes, &bytes)) != 0) goto failed;
            ret = rdp_vaapi_submit_nv12(e, pixels, c.width, uv, c.width, i);
        }
        if (ret < 0 || (ret = drain(e, file, &packets, &keyframes, &bytes)) != 0) goto failed;
    }
    ret = rdp_vaapi_flush(e);
    if (ret == AVERROR(EAGAIN))
    {
        if ((ret = drain(e, file, &packets, &keyframes, &bytes)) != 0) goto failed;
        ret = rdp_vaapi_flush(e);
    }
    if (ret < 0 || (ret = drain(e, file, &packets, &keyframes, &bytes)) != 2) goto failed;
    elapsed = seconds() - start;
    ret = AVERROR(EIO);
    if (fclose(file)) { file = NULL; goto failed; }
    file = NULL;
    if (packets != count || !keyframes || !bytes) goto failed;
    printf("VAAPI H.264: %u input frames, %u packets, %u keyframes, %zu bytes\n",
           count, packets, keyframes, bytes);
    if (elapsed > 0)
        printf("Synthetic generation + upload%s + encode + file output: %.3f s, %.2f frames/s\n",
               c.import_dmabuf ? " + DMA-BUF re-import" : "", elapsed, count / elapsed);
    puts("Decode the output independently with ffmpeg; this is not an RDP or zero-copy benchmark.");
    result = roundtrip < 0 ? 3 : 0;
    goto done;
failed:
    fprintf(stderr, "VAAPI probe failed: %s (any output is incomplete)\n",
            rdp_vaapi_error(ret < 0 ? ret : AVERROR(EIO), error, sizeof(error)));
done:
    if (file) fclose(file);
    free(pixels);
    rdp_vaapi_destroy(e);
    return result;
}
