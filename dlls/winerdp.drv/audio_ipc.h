/* Private local audio IPC, shared by the RDP transport and native MMDevAPI backend. */
#ifndef __WINE_RDP_AUDIO_IPC_H
#define __WINE_RDP_AUDIO_IPC_H
#include <stdint.h>

#define RDP_AUDIO_RATE 48000u
#define RDP_AUDIO_FRAMES 960u
#define RDP_AUDIO_SAMPLES (RDP_AUDIO_FRAMES * 2u)
#define RDP_AUDIO_PERIOD_NS 20000000ULL
/* Local, same-machine protocol. Samples are signed little-endian PCM.
 * Each stream emits at most one packet per monotonic 20 ms time slot. */
struct rdp_audio_packet
{
    uint64_t slot;
    int16_t samples[RDP_AUDIO_SAMPLES];
};
#endif
