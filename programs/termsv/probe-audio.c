/*
 * Native RDP playback smoke test using WinMM waveOut.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>

int main(void)
{
    WAVEFORMATEX fmt = {WAVE_FORMAT_PCM, 1, 44100, 88200, 2, 16, 0};
    WAVEHDR hdr = {0};
    HWAVEOUT out;
    HANDLE event;
    MMRESULT err, close_err;
    SHORT *samples;
    unsigned int i, count = 44100 * 2;
    int ret = 1;

    printf("waveOut devices: %u\n", waveOutGetNumDevs());
    if (!(event = CreateEventW(NULL, FALSE, FALSE, NULL))) return 1;
    err = waveOutOpen(&out, WAVE_MAPPER, &fmt, (DWORD_PTR)event, 0, CALLBACK_EVENT);
    if (err)
    {
        fprintf(stderr, "waveOutOpen failed: %u\n", err);
        CloseHandle(event);
        return 1;
    }
    if (!(samples = HeapAlloc(GetProcessHeap(), 0, count * sizeof(*samples)))) goto close;
    /* Quiet triangle tones, one second at 440 Hz and one at 660 Hz.
     * Exercise mono 44.1 kHz conversion without external audio files. */
    for (i = 0; i < count; ++i)
    {
        unsigned int phase = ((i * (i < 44100 ? 440u : 660u)) % 44100) * 4000 / 44100;
        samples[i] = phase < 2000 ? (int)phase * 2 - 2000 : 6000 - (int)phase * 2;
    }
    hdr.lpData = (char *)samples;
    hdr.dwBufferLength = count * sizeof(*samples);
    if ((err = waveOutPrepareHeader(out, &hdr, sizeof(hdr)))) goto free_samples;
    if (!(err = waveOutWrite(out, &hdr, sizeof(hdr))))
    {
        DWORD start = GetTickCount();
        while (!(hdr.dwFlags & WHDR_DONE) && GetTickCount() - start < 8000)
            WaitForSingleObject(event, 100);
        if (hdr.dwFlags & WHDR_DONE) ret = 0;
        else fprintf(stderr, "waveOut completion timed out\n");
    }
    waveOutReset(out);
    close_err = waveOutUnprepareHeader(out, &hdr, sizeof(hdr));
    if (close_err) ret = 1;
free_samples:
    if (err) fprintf(stderr, "waveOut playback failed: %u\n", err);
    HeapFree(GetProcessHeap(), 0, samples);
close:
    if (waveOutClose(out)) ret = 1;
    CloseHandle(event);
    printf("WinMM playback status: %d (verify the two tones on the RDP client)\n", ret);
    return ret;
}
