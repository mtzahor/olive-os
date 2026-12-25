#pragma once

#include <olive/types.h>

/* Audio capability & status flags */
#define OLIVE_AUDIO_FLAG_PRESENT    (1U << 0)
#define OLIVE_AUDIO_FLAG_PLAYING    (1U << 1)
#define OLIVE_AUDIO_FLAG_MUTED      (1U << 2)
#define OLIVE_AUDIO_FLAG_DSP_BYPASS (1U << 3)
#define OLIVE_AUDIO_FLAG_EAPD       (1U << 4)

/* SYS_AUDIO_CTL operations */
#define OLIVE_AUDIO_OP_SET_VOLUME   1U  /* arg1 = pct (0..100) */
#define OLIVE_AUDIO_OP_SET_MUTE     2U  /* arg1 = 0|1 */
#define OLIVE_AUDIO_OP_PLAY_TONE    3U  /* arg1 = freq_hz, arg2 = duration_ms */
#define OLIVE_AUDIO_OP_PLAY_CHIME   4U  /* plays Olive harmonic triad chime */
#define OLIVE_AUDIO_OP_STOP         5U  /* stops active tones & clears PCM FIFO */
#define OLIVE_AUDIO_OP_WRITE_PCM    6U  /* arg1 = user buf (s16le stereo 48kHz), arg2 = len bytes */

typedef struct {
    u32 flags;
    u32 volume_pct;
    u32 sample_rate;
    u32 channels;
    u32 bits;
    u16 vendor_id;
    u16 device_id;
    u16 codec_vid;
    u16 codec_pid;
    u8  codec_addr;
    u8  dac_nid;
    u8  pin_nid;
    u8  out_pins;
    u32 lpib;
    u32 frames_played;
    u32 verb_ok;
    u32 verb_fail;
    char controller[48];
    char codec[48];
} OliveAudioInfo;
