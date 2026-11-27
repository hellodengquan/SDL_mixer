/*
  SDL_mixer:  An audio mixer library based on the SDL library
  Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org>

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any damages
  arising from the use of this software.

  Permission is granted to anyone to use this software for any purpose,
  including commercial applications, and to alter it and redistribute it
  freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.
*/

/*
 * Integration test for cutting a channel-synchronized dialogue clip out of a
 * WAV recording by sample-frame numbering.
 *
 * Two recordings are exercised, both stereo:
 *   - linear 16-bit PCM,
 *   - IMA ADPCM (block-wise predictive coding).
 *
 * For each recording the same clip is obtained two ways:
 *   - decode the whole recording from the start and index into it,
 *   - seek the track straight to the clip's first frame and decode.
 * The two must deliver identical samples. Every expected sample comes from an
 * independent source (the formulas in gen_wav_clip_fixtures.py for PCM, and a
 * separately written IMA ADPCM decoder in that same script), not from
 * SDL_mixer, so left and right channels can each be checked on their own. A
 * deliberate one-frame shift of the oracle is checked too: an off-by-one that
 * both reading paths share must still be detectable.
 *
 * Truncated recordings cover the end of the data area: the last frame a
 * caller can actually get depends on channel completeness (PCM) or on the
 * prediction data physically present in the compressed block (ADPCM). Extra
 * RIFF chunks and their pad bytes only move physical offsets, never frame
 * numbering.
 *
 * The mixer renders to a memory buffer (MIX_CreateMixer / MIX_Generate), so
 * the test needs no audio device.
 */

#include <SDL3/SDL.h>
#include "SDL3_mixer/SDL_mixer.h"

#include <math.h>

#include "wavclip/wavclip_expected.h"
#include "wavclip/wavclip_truncated_expected.h"

/* Frame range of the dialogue clip used throughout the test. */
#define CLIP_START 40
#define CLIP_END   280

/* ADPCM clip, chosen to cross a block boundary (block size is 249). */
#define ADPCM_CLIP_START 60
#define ADPCM_CLIP_END   300

/* Conversion through the float mixer must stay within one S16 step plus slack. */
#define FLOAT_EPSILON (2.0f / 32768.0f)

static int g_checks;
static int g_failures;

#define CHECK(condition, ...)                                       \
    do {                                                            \
        g_checks++;                                                 \
        if (!(condition)) {                                         \
            g_failures++;                                           \
            SDL_Log("FAIL %s:%d: ", __FILE__, __LINE__);            \
            SDL_Log(__VA_ARGS__);                                   \
        }                                                           \
    } while (0)

static float expected_float(Sint16 value)
{
    return (float) value / 32768.0f;
}

static void check_sample_pair(const char *label, const float *got, int frame,
                               Sint16 want_left, Sint16 want_right)
{
    const float want_l = expected_float(want_left);
    const float want_r = expected_float(want_right);
    char message[128];

    (void) SDL_snprintf(message, sizeof(message), "%s frame %d", label, frame);
    CHECK(fabsf(got[0] - want_l) <= FLOAT_EPSILON,
          "%s left channel: got %.6f want %.6f", message, got[0], want_l);
    CHECK(fabsf(got[1] - want_r) <= FLOAT_EPSILON,
          "%s right channel: got %.6f want %.6f", message, got[1], want_r);
}

/*
 * Render a recording from a given sample-frame position into interleaved
 * stereo float, decoding through the mixer without an audio device. Returns
 * the number of sample frames produced; -1 if playback could not start.
 * A rejected seek is an expected outcome in the boundary tests, so callers
 * probing for it pass log_errors=false to stay quiet.
 */
static int render_clip(MIX_Mixer *mixer, MIX_Audio *audio, Sint64 start_frame,
                       bool log_errors, float **out_buffer)
{
    MIX_Track *track = MIX_CreateTrack(mixer);
    if (!track) {
        if (log_errors) SDL_Log("MIX_CreateTrack failed: %s", SDL_GetError());
        return -1;
    }

    if (!MIX_SetTrackAudio(track, audio)) {
        if (log_errors) SDL_Log("MIX_SetTrackAudio failed: %s", SDL_GetError());
        MIX_DestroyTrack(track);
        return -1;
    }

    SDL_PropertiesID options = SDL_CreateProperties();
    if (start_frame > 0) {
        SDL_SetNumberProperty(options, MIX_PROP_PLAY_START_FRAME_NUMBER,
                              (double) start_frame);
    }
    const bool played = MIX_PlayTrack(track, options);
    SDL_DestroyProperties(options);
    if (!played) {
        if (log_errors) {
            SDL_Log("MIX_PlayTrack(frame %lld) failed: %s",
                    (long long) start_frame, SDL_GetError());
        }
        MIX_DestroyTrack(track);
        return -1;
    }

    const int capacity = 2048;
    float *buffer = (float *) SDL_malloc((size_t) capacity * 2 * sizeof(float));
    int frames = 0;
    while (MIX_TrackPlaying(track)) {
        const int buflen = (capacity - frames) * 2 * (int) sizeof(float);
        const int br = MIX_Generate(mixer, &buffer[frames * 2], buflen);
        if (br < 0) {
            if (log_errors) SDL_Log("MIX_Generate failed: %s", SDL_GetError());
            SDL_free(buffer);
            MIX_DestroyTrack(track);
            return -1;
        }
        frames += br / (2 * (int) sizeof(float));
        if (frames >= capacity) {
            if (log_errors) SDL_Log("render buffer exhausted");
            break;
        }
    }

    MIX_DestroyTrack(track);
    *out_buffer = buffer;
    return frames;
}

/* True if seeking to start_frame is rejected instead of starting playback. */
static bool seek_is_rejected(MIX_Mixer *mixer, MIX_Audio *audio, Sint64 start_frame)
{
    float *buffer = NULL;
    const int frames = render_clip(mixer, audio, start_frame, false, &buffer);
    SDL_free(buffer);
    return frames < 0;
}

static MIX_Audio *load_recording(const char *directory, const char *filename)
{
    char path[1024];
    (void) SDL_snprintf(path, sizeof(path), "%s/%s", directory, filename);
    MIX_Audio *audio = MIX_LoadAudio(NULL, path, false);
    CHECK(audio != NULL, "could not load %s: %s", path,
          audio ? "" : SDL_GetError());
    return audio;
}

/*
 * The core seek contract: a clip taken by seeking directly to its first frame
 * must match the same frames of a from-the-start decode, sample for sample,
 * and both must match the independently computed oracle.
 */
static void test_seek_matches_linear_decode(MIX_Mixer *mixer, const char *directory,
                                            const char *filename,
                                            const WavClipFrame *oracle,
                                            int clip_start, int clip_end)
{
    MIX_Audio *audio = load_recording(directory, filename);
    if (!audio) {
        return;
    }

    float *linear = NULL;
    float *seeked = NULL;
    const int linear_frames = render_clip(mixer, audio, 0, true, &linear);
    const int seeked_frames = render_clip(mixer, audio, clip_start, true, &seeked);

    CHECK(linear_frames >= clip_end,
          "%s: linear decode produced %d frames, need %d",
          filename, linear_frames, clip_end);
    CHECK(seeked_frames == linear_frames - clip_start,
          "%s: seeked render produced %d frames, want %d",
          filename, seeked_frames, linear_frames - clip_start);

    for (int frame = clip_start; frame < clip_end; frame++) {
        const int seeked_index = frame - clip_start;
        const float *linear_pair = &linear[frame * 2];
        const float *seeked_pair = &seeked[seeked_index * 2];

        /* Both reading paths must deliver the identical dialogue. */
        CHECK(linear_pair[0] == seeked_pair[0] &&
              linear_pair[1] == seeked_pair[1],
              "%s frame %d: seeked output differs from linear decode",
              filename, frame);

        /* Each channel is checked against its own independently computed value. */
        check_sample_pair(filename, seeked_pair, frame,
                          oracle[frame].left, oracle[frame].right);
    }

    /*
     * A misalignment shared by both reading paths cannot be caught by
     * comparing them to each other. Compare against the oracle shifted by one
     * frame instead: real output must not line up with the shifted values.
     */
    int shifted_matches = 0;
    for (int frame = clip_start; frame < clip_end - 1; frame++) {
        const float *seeked_pair = &seeked[(frame - clip_start) * 2];
        if (fabsf(seeked_pair[0] - expected_float(oracle[frame + 1].left)) <= FLOAT_EPSILON &&
            fabsf(seeked_pair[1] - expected_float(oracle[frame + 1].right)) <= FLOAT_EPSILON) {
            shifted_matches++;
        }
    }
    CHECK(shifted_matches == 0,
          "%s: %d frames match a one-frame-shifted oracle; frame alignment is wrong",
          filename, shifted_matches);

    SDL_free(linear);
    SDL_free(seeked);
    MIX_DestroyAudio(audio);
}

/*
 * RIFF chunks other than data, and their alignment padding, move the data
 * chunk's physical offset but must not change any decoded sample. A padded
 * JUNK chunk (odd payload length) is inserted before fmt / data.
 */
static void test_foreign_chunks_do_not_move_frames(MIX_Mixer *mixer,
                                                   const char *directory,
                                                   const char *plain_file,
                                                   const char *junk_file)
{
    MIX_Audio *plain = load_recording(directory, plain_file);
    MIX_Audio *junk = load_recording(directory, junk_file);
    if (!plain || !junk) {
        MIX_DestroyAudio(plain);
        MIX_DestroyAudio(junk);
        return;
    }

    CHECK(MIX_GetAudioDuration(plain) == MIX_GetAudioDuration(junk),
          "%s vs %s: duration changed from %lld to %lld because of a JUNK chunk",
          plain_file, junk_file,
          (long long) MIX_GetAudioDuration(plain),
          (long long) MIX_GetAudioDuration(junk));

    float *plain_buffer = NULL;
    float *junk_buffer = NULL;
    const int plain_frames = render_clip(mixer, plain, CLIP_START, true, &plain_buffer);
    const int junk_frames = render_clip(mixer, junk, CLIP_START, true, &junk_buffer);

    CHECK(plain_frames == junk_frames,
          "%s vs %s: frame counts %d and %d differ",
          plain_file, junk_file, plain_frames, junk_frames);

    int differing_samples = 0;
    for (int i = 0; i < plain_frames * 2 && i < junk_frames * 2; i++) {
        if (plain_buffer[i] != junk_buffer[i]) {
            differing_samples++;
        }
    }
    CHECK(differing_samples == 0,
          "%s vs %s: %d decoded samples differ despite identical frame content",
          plain_file, junk_file, differing_samples);

    SDL_free(plain_buffer);
    SDL_free(junk_buffer);
    MIX_DestroyAudio(plain);
    MIX_DestroyAudio(junk);
}

/*
 * A clip may extend to the very end of the data area. The last frame that can
 * be delivered is asserted here, including the two ways a recording can end:
 * a complete fragment and a recording cut off mid-frame.
 */
static void test_clip_extends_to_data_end(MIX_Mixer *mixer, const char *directory)
{
    /* Complete PCM recording: every frame has both channels. */
    MIX_Audio *pcm = load_recording(directory, "dialogue_pcm.wav");
    if (pcm) {
        CHECK(MIX_GetAudioDuration(pcm) == WAVCLIP_NUM_FRAMES,
              "PCM duration %lld, want %d complete frames",
              (long long) MIX_GetAudioDuration(pcm), WAVCLIP_NUM_FRAMES);

        float *buffer = NULL;
        const int frames = render_clip(mixer, pcm, WAVCLIP_NUM_FRAMES - 1, true, &buffer);
        CHECK(frames == 1, "seeking to the last PCM frame must yield exactly one frame, got %d", frames);
        check_sample_pair("PCM last frame", buffer, WAVCLIP_NUM_FRAMES - 1,
                          wavclip_pcm_frames[WAVCLIP_NUM_FRAMES - 1].left,
                          wavclip_pcm_frames[WAVCLIP_NUM_FRAMES - 1].right);

        /* Frames at or past the end are not valid clip boundaries. */
        CHECK(seek_is_rejected(mixer, pcm, WAVCLIP_NUM_FRAMES),
              "seek to PCM frame %d (one past end) must fail", WAVCLIP_NUM_FRAMES);
        CHECK(seek_is_rejected(mixer, pcm, WAVCLIP_NUM_FRAMES + 5),
              "seek past PCM end must fail");
        SDL_free(buffer);
        MIX_DestroyAudio(pcm);
    }

    /*
     * Truncated PCM: the data area ends one byte into the last frame, so its
     * right channel is missing. That frame is not a complete sample frame and
     * is dropped; the caller can only get the preceding frame, with both
     * channels intact.
     */
    MIX_Audio *pcm_truncated = load_recording(directory,
                                              "dialogue_pcm_truncated.wav");
    if (pcm_truncated) {
        const Sint64 duration = MIX_GetAudioDuration(pcm_truncated);
        CHECK(duration == WAVCLIP_PCM_TRUNCATED_FRAMES - 1,
              "truncated PCM duration %lld, want %d (last full frame; the "
              "frame missing its right channel is dropped)",
              (long long) duration, WAVCLIP_PCM_TRUNCATED_FRAMES - 1);

        float *buffer = NULL;
        const int frames = render_clip(mixer, pcm_truncated, duration - 1, true, &buffer);
        CHECK(frames == 1, "truncated PCM last-frame seek must yield one frame, got %d", frames);
        check_sample_pair("truncated PCM last frame", buffer, (int) (duration - 1),
                          wavclip_pcm_frames[duration - 1].left,
                          wavclip_pcm_frames[duration - 1].right);
        CHECK(seek_is_rejected(mixer, pcm_truncated, duration),
              "truncated PCM: seek to the channel-incomplete frame must fail");
        SDL_free(buffer);
        MIX_DestroyAudio(pcm_truncated);
    }

    /*
     * Complete ADPCM recording: block 2 is partially filled but whole, so all
     * of its prediction data decodes and its last frame is deliverable.
     */
    MIX_Audio *ima = load_recording(directory, "dialogue_ima_adpcm.wav");
    if (ima) {
        const Sint64 duration = MIX_GetAudioDuration(ima);
        CHECK(duration == WAVCLIP_ADPCM_FRAME_COUNT,
              "ADPCM duration %lld, want %d",
              (long long) duration, WAVCLIP_ADPCM_FRAME_COUNT);

        float *buffer = NULL;
        const int frames = render_clip(mixer, ima, duration - 1, true, &buffer);
        CHECK(frames == 1, "seeking to the last ADPCM frame must yield one frame, got %d", frames);
        check_sample_pair("ADPCM last frame", buffer, (int) (duration - 1),
                          wavclip_adpcm_frames[duration - 1].left,
                          wavclip_adpcm_frames[duration - 1].right);

        /* Seeking must work both at a block start and inside a block. */
        float *block_start = NULL;
        const int block_start_frames = render_clip(mixer, ima,
                                                   WAVCLIP_IMA_SAMPLES_PER_BLOCK,
                                                   true, &block_start);
        CHECK(block_start_frames == duration - WAVCLIP_IMA_SAMPLES_PER_BLOCK,
              "ADPCM block-boundary seek gave %d frames, want %lld",
              block_start_frames,
              (long long) (duration - WAVCLIP_IMA_SAMPLES_PER_BLOCK));
        check_sample_pair("ADPCM block-boundary seek", block_start,
                          WAVCLIP_IMA_SAMPLES_PER_BLOCK,
                          wavclip_adpcm_frames[WAVCLIP_IMA_SAMPLES_PER_BLOCK].left,
                          wavclip_adpcm_frames[WAVCLIP_IMA_SAMPLES_PER_BLOCK].right);
        SDL_free(block_start);
        SDL_free(buffer);
        MIX_DestroyAudio(ima);
    }

    /*
     * Truncated ADPCM: block 2 is cut after its header and part of its nibble
     * stream. The raw bytes still contain prediction data for more frames, but
     * a block that does not fully decode aborts the stream, so the caller only
     * receives the preceding, fully decodable block. The independent oracle
     * decodes 282 frames from the raw bytes (WAVCLIP_TRUNCATED_ADPCM_FRAME_COUNT);
     * the mixer reports and delivers only the first complete block.
     */
    MIX_Audio *ima_truncated = load_recording(directory,
                                              "dialogue_ima_adpcm_truncated.wav");
    if (ima_truncated) {
        const Sint64 duration = MIX_GetAudioDuration(ima_truncated);
        CHECK(duration == WAVCLIP_IMA_SAMPLES_PER_BLOCK,
              "truncated ADPCM duration %lld, want one complete block of %d frames",
              (long long) duration, WAVCLIP_IMA_SAMPLES_PER_BLOCK);
        CHECK(WAVCLIP_TRUNCATED_ADPCM_FRAME_COUNT > duration,
              "oracle sees %d frames of raw prediction data but the aborted "
              "second block must not be delivered",
              WAVCLIP_TRUNCATED_ADPCM_FRAME_COUNT);

        float *buffer = NULL;
        const int frames = render_clip(mixer, ima_truncated, 0, true, &buffer);
        CHECK(frames == duration,
              "truncated ADPCM delivered %d frames, want %lld",
              frames, (long long) duration);

        /* Everything delivered still matches the independent decode. */
        for (int frame = 0; frame < frames; frame++) {
            check_sample_pair("truncated ADPCM", &buffer[frame * 2], frame,
                              wavclip_truncated_adpcm_frames[frame].left,
                              wavclip_truncated_adpcm_frames[frame].right);
        }

        /* The partial block's frames are out of reach, not seekable. */
        CHECK(seek_is_rejected(mixer, ima_truncated, duration),
              "truncated ADPCM: seek into the aborted block must fail");
        SDL_free(buffer);
        MIX_DestroyAudio(ima_truncated);
    }
}

int main(int argc, char *argv[])
{
    const char *directory = (argc > 1) ? argv[1] : "test/wavclip";

    if (!SDL_Init(SDL_INIT_AUDIO)) {
        SDL_Log("SDL_Init failed: %s", SDL_GetError());
        return 1;
    }
    if (!MIX_Init()) {
        SDL_Log("MIX_Init failed: %s", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    /* format, channels, freq: see SDL_AudioSpec. */
    SDL_AudioSpec mixer_spec = { SDL_AUDIO_F32, WAVCLIP_CHANNELS, WAVCLIP_FREQ };
    MIX_Mixer *mixer = MIX_CreateMixer(&mixer_spec);
    if (!mixer) {
        SDL_Log("MIX_CreateMixer failed: %s", SDL_GetError());
        MIX_Quit();
        SDL_Quit();
        return 1;
    }

    SDL_Log("PCM: seeked clip vs linear decode vs independent PCM formula");
    test_seek_matches_linear_decode(mixer, directory, "dialogue_pcm.wav",
                                    wavclip_pcm_frames, CLIP_START, CLIP_END);

    SDL_Log("IMA ADPCM: seeked clip (crossing a block boundary) vs linear vs independent decoder");
    test_seek_matches_linear_decode(mixer, directory, "dialogue_ima_adpcm.wav",
                                    wavclip_adpcm_frames,
                                    ADPCM_CLIP_START, ADPCM_CLIP_END);

    SDL_Log("Foreign RIFF chunks and padding only affect physical position");
    test_foreign_chunks_do_not_move_frames(mixer, directory,
                                           "dialogue_pcm.wav",
                                           "dialogue_pcm_junk.wav");
    test_foreign_chunks_do_not_move_frames(mixer, directory,
                                           "dialogue_ima_adpcm.wav",
                                           "dialogue_ima_adpcm_junk.wav");

    SDL_Log("Clip to the end of the data area: complete fragment vs truncation");
    test_clip_extends_to_data_end(mixer, directory);

    MIX_DestroyMixer(mixer);
    MIX_Quit();
    SDL_Quit();

    SDL_Log("wav clip test: %d checks, %d failures", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
