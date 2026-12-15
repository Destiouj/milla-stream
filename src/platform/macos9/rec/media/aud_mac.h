/* Native Mac OS 9 Sound Manager 4-buffer PCM audio driver & master A/V clock.
 *
 * Uses InterfaceLib SndNewChannel / SndDoCommand (bufferCmd + callBackCmd)
 * directly with ZERO QuickTime 6 dependency. */
#ifndef RECORDILLA_AUD_MAC_H
#define RECORDILLA_AUD_MAC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Classic Mac OS Sound Manager ABI structs (2-byte aligned, verified by static assert). */
#pragma pack(push, 2)
typedef struct RecSndCommand {
    uint16_t cmd;
    int16_t param1;
    int32_t param2;
} RecSndCommand;

typedef struct RecExtSoundHeader {
    uint32_t samplePtr; /* Classic Mac OS 32-bit Ptr */
    uint32_t numChannels;
    uint32_t sampleRate; /* UnsignedFixed 16.16 */
    uint32_t loopStart;
    uint32_t loopEnd;
    uint8_t encode;        /* 0xFF = extSH */
    uint8_t baseFrequency; /* 60 = kMiddleC */
    uint32_t numFrames;
    uint8_t AIFFSampleRate[10];
    uint32_t markerChunk;
    uint32_t instrumentChunks;
    uint32_t AESRecording;
    uint16_t sampleSize; /* 16 */
    uint16_t futureUse1;
    uint32_t futureUse2;
    uint32_t futureUse3;
    uint32_t futureUse4;
} RecExtSoundHeader;
#pragma pack(pop)

typedef struct AudMac AudMac;

AudMac *aud_mac_open(uint32_t sample_rate);
void aud_mac_close(AudMac *am);

/* Pushes interleaved 16-bit stereo PCM frames into the software ring buffer.
 * Returns number of frames accepted. */
int aud_mac_push_pcm(AudMac *am, const int16_t *stereo_pcm, int frames);

/* Pumps queued PCM into Sound Manager hardware buffers (call once per event-loop turn). */
void aud_mac_idle(AudMac *am);

/* Number of stereo frames currently free in the software ring buffer. */
int aud_mac_free_frames(const AudMac *am);

/* True when all queued hardware & software PCM buffers have finished playing. */
bool aud_mac_is_drained(const AudMac *am);

/* Instant flush + reset clock to new_base_ms (for seeking / stopping). */
void aud_mac_flush(AudMac *am, uint32_t new_base_ms);

void aud_mac_set_paused(AudMac *am, bool paused);
bool aud_mac_is_paused(const AudMac *am);

/* Volume 0..256 (256 = 100% unity gain). */
void aud_mac_set_volume(AudMac *am, uint16_t vol);

/* Master playback clock in milliseconds (derived from Sound Manager hardware). */
uint32_t aud_mac_clock_ms(AudMac *am);

#endif
