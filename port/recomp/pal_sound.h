// The PAL's audio sink (pal_dsound.cpp): the DirectSound mixer writes 48 kHz stereo float frames into a ring in
// shared memory, and the platform's audio output (Switch: audout) reads them. Counters are free-running frame
// counts; the ring index is counter % frames. The mixer keeps write - read at about `target` frames, so production
// follows consumption and the latency stays near target / 48 kHz.
#pragma once
#include <stdint.h>

static const uint32_t PAL_AUDIO_RATE = 48000;

struct PalAudioRing
{
    uint32_t data, frames;             // float[frames][2]
    volatile uint32_t write, read;     // frames produced / consumed
    uint32_t rate, target, enabled;
};
PalAudioRing* pal_sound_ring();
void pal_sound_enable(uint32_t frames, uint32_t target);
// music from pal_dshow.cpp on native hosts (decoded with mpg123 when FNV_HAVE_MPG123): 1 play from pos, 2 pause,
// 3 stop, 4 volume (1/100 dB), 5 seek
void pal_music_cmd(uintptr_t id, int cmd, const char* file, int32_t volume, double pos);
void pal_music_duration(uintptr_t id, double seconds);   // pal_dshow.cpp: the player reports a track's length
// pal_media.cpp: adds a playing WMV video's sound to n stereo frames
void pal_media_mix(float* out, uint32_t n);
bool pal_media_video_playing();          // pal_media.cpp: a video frame was asked for in the last 0.5 s
