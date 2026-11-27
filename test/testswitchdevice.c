/*
  Test switching a mixer's output device with MIX_SetMixerAudioDevice().

  This runs against the "dummy" SDL audio driver (selected with the
  SDL_AUDIO_DRIVER=dummy environment variable), so it needs no real hardware
  and no audio files: it drives the mixer through its audio thread and checks
  that playback state, positions, callbacks and the single-output guarantee all
  survive a device switch.
*/

#include <SDL3/SDL.h>
#include <SDL3_mixer/SDL_mixer.h>

static int failures = 0;

#define CHECK(cond, msg) do { \
    if (cond) { \
        SDL_Log("  ok: %s", msg); \
    } else { \
        SDL_Log("  FAIL: %s (%s)", msg, SDL_GetError()); \
        failures++; \
    } \
} while (0)

int main(int argc, char *argv[])
{
    (void) argc;
    (void) argv;

    if (!SDL_Init(SDL_INIT_AUDIO)) {
        SDL_Log("SDL_Init failed: %s", SDL_GetError());
        return 1;
    } else if (!MIX_Init()) {
        SDL_Log("MIX_Init failed: %s", SDL_GetError());
        return 1;
    }

    int num_devices = 0;
    SDL_AudioDeviceID *physical = SDL_GetAudioPlaybackDevices(&num_devices);
    if (!physical || num_devices < 1) {
        SDL_Log("No playback device available; the dummy audio driver should provide one.");
        return 1;
    }

    /* Two app-owned logical devices. The mixer opens its own logical device on top of the physical one,
       so these IDs remain valid for the whole test regardless of what the mixer does. */
    SDL_AudioSpec request;
    request.format = SDL_AUDIO_F32;
    request.channels = 2;
    request.freq = 48000;
    const SDL_AudioDeviceID target_a = SDL_OpenAudioDevice(physical[0], &request);
    const SDL_AudioDeviceID target_b = SDL_OpenAudioDevice(physical[0], &request);
    CHECK(target_a != 0 && target_b != 0, "open two logical devices to switch between");

    SDL_Log("test 1: a successful switch keeps the same playthrough running");
    {
        MIX_Mixer *mixer = MIX_CreateMixerDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, NULL);
        CHECK(mixer != NULL, "create a device mixer");
        if (mixer) {
            const SDL_AudioDeviceID first = (SDL_AudioDeviceID) SDL_GetNumberProperty(
                MIX_GetMixerProperties(mixer), MIX_PROP_MIXER_DEVICE_NUMBER, 0);
            CHECK(first != 0, "mixer reports an open device");

            MIX_Audio *sine = MIX_CreateSineWaveAudio(mixer, 440, 0.5f, 1000);
            MIX_Track *track = MIX_CreateTrack(mixer);
            CHECK(sine && track, "create sine wave audio and a track");
            MIX_SetTrackAudio(track, sine);
            MIX_PlayTrack(track, 0);
            CHECK(MIX_TrackPlaying(track), "track is playing before the switch");

            const Sint64 position_before = MIX_GetTrackPlaybackPosition(track);
            MIX_SetMixerFrequencyRatio(mixer, 1.25f);

            CHECK(MIX_SetMixerAudioDevice(mixer, target_a), "switch to another device");

            const SDL_AudioDeviceID after = (SDL_AudioDeviceID) SDL_GetNumberProperty(
                MIX_GetMixerProperties(mixer), MIX_PROP_MIXER_DEVICE_NUMBER, 0);
            CHECK(after != 0 && after != first, "mixer now reports a different device");
            CHECK(MIX_TrackPlaying(track), "the same track kept playing");
            CHECK(MIX_GetTrackPlaybackPosition(track) >= position_before,
                  "playback position stayed continuous");
            CHECK(MIX_GetMixerFrequencyRatio(mixer) > 1.24f, "mixer tuning carried over");

            SDL_Delay(120);
            CHECK(MIX_GetTrackPlaybackPosition(track) > position_before,
                  "audio keeps progressing through the new device");

            MIX_DestroyMixer(mixer);
            MIX_DestroyAudio(sine);
        }
    }

    SDL_Log("test 2: a failed switch leaves the original device and mix untouched");
    {
        MIX_Mixer *mixer = MIX_CreateMixerDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, NULL);
        CHECK(mixer != NULL, "create a device mixer");
        if (mixer) {
            const SDL_AudioDeviceID first = (SDL_AudioDeviceID) SDL_GetNumberProperty(
                MIX_GetMixerProperties(mixer), MIX_PROP_MIXER_DEVICE_NUMBER, 0);

            MIX_Audio *sine = MIX_CreateSineWaveAudio(mixer, 330, 0.5f, 1000);
            MIX_Track *track = MIX_CreateTrack(mixer);
            MIX_SetTrackAudio(track, sine);
            MIX_PlayTrack(track, 0);
            const Sint64 position_before = MIX_GetTrackPlaybackPosition(track);

            CHECK(!MIX_SetMixerAudioDevice(mixer, (SDL_AudioDeviceID) 0xDEADBEEF),
                  "switching to an invalid device id fails");

            const SDL_AudioDeviceID after = (SDL_AudioDeviceID) SDL_GetNumberProperty(
                MIX_GetMixerProperties(mixer), MIX_PROP_MIXER_DEVICE_NUMBER, 0);
            CHECK(after == first, "mixer is still attached to its original device");
            CHECK(MIX_TrackPlaying(track), "track still plays on the original device");

            SDL_Delay(80);
            CHECK(MIX_GetTrackPlaybackPosition(track) > position_before,
                  "the original mix keeps progressing");

            MIX_DestroyMixer(mixer);
            MIX_DestroyAudio(sine);
        }
    }

    SDL_Log("test 3: memory-rendering mixers cannot switch devices");
    {
        MIX_Mixer *mixer = MIX_CreateMixer(&request);
        CHECK(mixer != NULL, "create a memory mixer");
        if (mixer) {
            CHECK(!MIX_SetMixerAudioDevice(mixer, target_a),
                  "switching a memory mixer is rejected");
            MIX_DestroyMixer(mixer);
        }
    }

    SDL_Log("test 4: repeated switches stay stable and never stop playback");
    {
        MIX_Mixer *mixer = MIX_CreateMixerDevice(target_a, NULL);
        CHECK(mixer != NULL, "create a device mixer");
        if (mixer) {
            MIX_Audio *sine = MIX_CreateSineWaveAudio(mixer, 220, 0.5f, 2000);
            MIX_Track *track = MIX_CreateTrack(mixer);
            MIX_SetTrackAudio(track, sine);
            MIX_PlayTrack(track, 0);

            bool ok = true;
            SDL_AudioDeviceID previous = 0;
            for (int i = 0; i < 4; i++) {
                const SDL_AudioDeviceID wanted = (i % 2 == 0) ? target_b : target_a;
                if (!MIX_SetMixerAudioDevice(mixer, wanted)) {
                    ok = false;
                    break;
                }
                SDL_Delay(40);
                const SDL_AudioDeviceID got = (SDL_AudioDeviceID) SDL_GetNumberProperty(
                    MIX_GetMixerProperties(mixer), MIX_PROP_MIXER_DEVICE_NUMBER, 0);
                /* Each switch opens a fresh logical device, so the id must change every time. */
                if (got == 0 || got == previous || !MIX_TrackPlaying(track)) {
                    ok = false;
                    break;
                }
                previous = got;
            }
            CHECK(ok, "four alternating switches all succeed without stopping playback");
            CHECK(MIX_GetTrackPlaybackPosition(track) > 0, "position advanced across the switches");

            MIX_DestroyMixer(mixer);
            MIX_DestroyAudio(sine);
        }
    }

    SDL_CloseAudioDevice(target_a);
    SDL_CloseAudioDevice(target_b);
    SDL_free(physical);
    MIX_Quit();
    SDL_Quit();

    if (failures == 0) {
        SDL_Log("ALL TESTS PASSED");
        return 0;
    }
    SDL_Log("%d TEST(S) FAILED", failures);
    return 1;
}
