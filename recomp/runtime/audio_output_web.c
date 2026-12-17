// Sound output in a browser, through SDL3's audio stream (Emscripten's port turns it into
// WebAudio). SDL asks for more when its stream runs low, and audio_pull never waits.
#include <SDL3/SDL.h>
#include <stdio.h>

#include "audio.h"

static void wanted(void *unused, SDL_AudioStream *stream, int additional, int total)
{
    (void)unused;
    (void)total;
    static int16_t block[AUDIO_FRAME_SAMPLES * 4 * AUDIO_CHANNELS];
    while (additional > 0) {
        audio_pull(block, AUDIO_FRAME_SAMPLES * 4);
        SDL_PutAudioStreamData(stream, block, sizeof block);
        additional -= (int)sizeof block;
    }
}

int audio_output_open(void)
{
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        fprintf(stderr, "sound device: %s\n", SDL_GetError());
        return 0;
    }
    SDL_AudioSpec spec = {SDL_AUDIO_S16, AUDIO_CHANNELS, AUDIO_SAMPLE_RATE};
    SDL_AudioStream *stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, wanted, 0);
    if (!stream) {
        fprintf(stderr, "sound device: %s\n", SDL_GetError());
        return 0;
    }
    return SDL_ResumeAudioStreamDevice(stream);
}
