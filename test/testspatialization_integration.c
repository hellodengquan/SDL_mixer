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
 * Automated integration tests for 3D positional audio (MIX_SetTrack3DPosition).
 *
 * Unlike testspatialization.c, which is an interactive visual demo, this
 * program renders audio entirely in memory (MIX_CreateMixer + MIX_Generate),
 * without touching any audio hardware, and inspects the actual per-speaker
 * output through a postmix callback.
 *
 * Coordinate system (see MIX_Point3D): right-handed, like OpenAL. The
 * listener sits at (0, 0, 0), looking down the negative Z axis; negative X
 * is left, positive X is right.
 *
 * SDL's interleaved channel order (see SDL_audio.h "Channel layouts"):
 *   stereo (2):  FL, FR
 *   4.1    (5):  FL, FR, LFE, BL, BR
 *   5.1    (6):  FL, FR, FC, LFE, BL, BR
 */

#include <SDL3/SDL.h>
#include "SDL3_mixer/SDL_mixer.h"

/* Indices into SDL's interleaved channel layouts. */
#define IDX_FL 0
#define IDX_FR 1
#define IDX_FC_51 2
#define IDX_LFE_41 2
#define IDX_LFE_51 3
#define IDX_BL_41 3
#define IDX_BR_41 4
#define IDX_BL_51 4
#define IDX_BR_51 5

#define TEST_SAMPLE_RATE 48000
#define TEST_FREQ_HZ 440
#define TEST_AMPLITUDE 0.5f
#define TEST_FRAMES 4096
#define TEST_GENERATE_CHUNKS 8

/* A level below this (RMS of the float output) is treated as silence. */
#define SILENCE_LEVEL 0.005f
/* Relative tolerance for gains that the mixer computes analytically. */
#define GAIN_TOLERANCE 0.08f
/* Looser tolerance for VBAP speaker pairs, which are quantized to 10-degree buckets. */
#define VBAP_TOLERANCE 0.12f

/*
 * The test tone is a sine wave with peak amplitude TEST_AMPLITUDE, so its
 * RMS is TEST_AMPLITUDE / sqrt(2). All expected speaker levels are expressed
 * against this source RMS multiplied by the spatialization gains.
 */
#define SOURCE_RMS (TEST_AMPLITUDE * 0.70710678f)

static int checks_run = 0;
static int checks_failed = 0;

static void Check(bool condition, const char *format, ...)
{
    char message[512];
    va_list args;
    va_start(args, format);
    (void) SDL_vsnprintf(message, sizeof (message), format, args);
    va_end(args);

    checks_run++;
    if (condition) {
        SDL_Log("        [PASS] %s", message);
    } else {
        checks_failed++;
        SDL_Log("        [FAIL] %s", message);
    }
}

/* Accumulated per-channel energy captured from the final mixer output. */
typedef struct CaptureState
{
    int channels;
    Uint64 frames;
    double sum_sq[8];
} CaptureState;

static void SDLCALL CapturePostMix(void *userdata, MIX_Mixer *mixer, const SDL_AudioSpec *spec, float *pcm, int samples)
{
    CaptureState *state = (CaptureState *) userdata;
    const int channels = spec->channels;
    SDL_assert(channels == state->channels);
    SDL_assert(channels <= 8);

    const int frames = samples / channels;
    for (int frame = 0; frame < frames; frame++) {
        for (int ch = 0; ch < channels; ch++) {
            const float v = pcm[(frame * channels) + ch];
            state->sum_sq[ch] += (double) v * (double) v;
        }
    }
    state->frames += (Uint64) frames;
}

static float ChannelRMS(const CaptureState *state, int channel)
{
    if (state->frames == 0) {
        return 0.0f;
    }
    return (float) SDL_sqrt(state->sum_sq[channel] / (double) state->frames);
}

static void ResetCapture(CaptureState *state, int channels)
{
    SDL_zerop(state);
    state->channels = channels;
}

/* Build an in-memory mixer with the requested channel count and wire up capture. */
static MIX_Mixer *CreateCapturingMixer(int channels, CaptureState *state)
{
    SDL_AudioSpec spec;
    spec.format = SDL_AUDIO_F32;
    spec.channels = channels;
    spec.freq = TEST_SAMPLE_RATE;

    MIX_Mixer *mixer = MIX_CreateMixer(&spec);
    Check(mixer != NULL, "MIX_CreateMixer(%d channels) should succeed", channels);
    if (!mixer) {
        return NULL;
    }

    ResetCapture(state, channels);
    Check(MIX_SetPostMixCallback(mixer, CapturePostMix, state),
          "MIX_SetPostMixCallback should succeed: %s", SDL_GetError());
    return mixer;
}

static MIX_Track *CreatePositionedTrack(MIX_Mixer *mixer, const MIX_Point3D *position)
{
    MIX_Audio *audio = MIX_CreateSineWaveAudio(mixer, TEST_FREQ_HZ, TEST_AMPLITUDE, -1);
    Check(audio != NULL, "MIX_CreateSineWaveAudio should succeed: %s", SDL_GetError());
    if (!audio) {
        return NULL;
    }

    MIX_Track *track = MIX_CreateTrack(mixer);
    Check(track != NULL, "MIX_CreateTrack should succeed: %s", SDL_GetError());
    if (!track) {
        MIX_DestroyAudio(audio);
        return NULL;
    }

    Check(MIX_SetTrackAudio(track, audio), "MIX_SetTrackAudio should succeed: %s", SDL_GetError());
    MIX_DestroyAudio(audio);  /* the track holds its own reference. */

    Check(MIX_SetTrack3DPosition(track, position),
          "MIX_SetTrack3DPosition should succeed: %s", SDL_GetError());

    Check(MIX_PlayTrack(track, 0), "MIX_PlayTrack should succeed: %s", SDL_GetError());
    return track;
}

/* Render enough audio for the postmix callback to accumulate a stable signal. */
static void RenderAudio(MIX_Mixer *mixer)
{
    SDL_AudioSpec spec;
    Check(MIX_GetMixerFormat(mixer, &spec), "MIX_GetMixerFormat should succeed");

    const int buflen = TEST_FRAMES * spec.channels * (int) sizeof (float);
    float *buffer = (float *) SDL_malloc((size_t) buflen);
    Check(buffer != NULL, "output buffer allocation should succeed");
    if (buffer) {
        const int chunk = buflen / TEST_GENERATE_CHUNKS;
        for (int i = 0; i < TEST_GENERATE_CHUNKS; i++) {
            const int generated = MIX_Generate(mixer, buffer, chunk);
            Check(generated > 0, "MIX_Generate should produce audio");
        }
        SDL_free(buffer);
    }
}

static MIX_Track *RenderPositionedSource(int channels, const MIX_Point3D *position, CaptureState *state, MIX_Mixer **out_mixer)
{
    MIX_Mixer *mixer = CreateCapturingMixer(channels, state);
    if (!mixer) {
        *out_mixer = NULL;
        return NULL;
    }

    MIX_Track *track = CreatePositionedTrack(mixer, position);
    if (track) {
        RenderAudio(mixer);
    }

    *out_mixer = mixer;
    return track;
}

static void FinishRender(MIX_Mixer *mixer)
{
    if (mixer) {
        MIX_DestroyMixer(mixer);
    }
}

static bool LevelNear(float actual, float expected)
{
    return SDL_fabsf(actual - expected) <= (GAIN_TOLERANCE * SOURCE_RMS);
}

static bool LevelNearVBAP(float actual, float expected)
{
    return SDL_fabsf(actual - expected) <= (VBAP_TOLERANCE * SOURCE_RMS);
}

static bool LevelIsSilent(float actual)
{
    return actual < SILENCE_LEVEL;
}

/*
 * The test tone is a mono sine wave with peak amplitude TEST_AMPLITUDE, hence
 * RMS SOURCE_RMS. With spatialization panning gain g on a speaker, it renders
 * at SOURCE_RMS * g on that speaker. Reference levels below are derived from
 * the mixer's documented algorithms:
 *
 *  - distance attenuation: OpenAL AL_INVERSE_DISTANCE_CLAMPED with reference
 *    distance and rolloff 1.0, i.e. gain = 1 / max(distance, 1.0);
 *  - stereo/2.1: constant-power panning, gain 1/sqrt(2) per side at center;
 *  - surround: VBAP with normalized (unit-length) pair gains, unit gain on a
 *    speaker when the source points exactly at it, and the LFE channel never
 *    receives positional audio.
 */

/*
 * Test 1: a source traveling in an arc around the listener must land on the
 * physical speakers that match its direction, on both headphone (stereo) and
 * surround-monitor layouts. This covers the source passing straight across
 * the front, with the per-channel signal expected at each point.
 */
static void TestStereoFrontArc(void)
{
    /* distance 1.0 everywhere, so distance attenuation is exactly 1.0. */
    static const struct { const char *name; MIX_Point3D pos; float expect_left; float expect_right; } points[] = {
        /* front-left, 45 degrees: hard left edge of the panning window. */
        { "front-left 45deg",  { -0.70710678f, 0.0f, -0.70710678f }, SOURCE_RMS,        0.0f },
        /* dead ahead: constant-power panning splits equally, each side at 1/sqrt(2). */
        { "dead ahead",        {  0.0f,        0.0f, -1.0f        }, SOURCE_RMS * 0.70710678f,
                                                                     SOURCE_RMS * 0.70710678f },
        /* front-right, 45 degrees: hard right edge of the panning window. */
        { "front-right 45deg", {  0.70710678f, 0.0f, -0.70710678f }, 0.0f,              SOURCE_RMS },
    };

    SDL_Log("Test 1a: stereo output, source crossing in front of the listener");

    for (int i = 0; i < (int) SDL_arraysize(points); i++) {
        CaptureState state;
        MIX_Mixer *mixer = NULL;
        MIX_Track *track = RenderPositionedSource(2, &points[i].pos, &state, &mixer);
        Check(track != NULL, "setup for '%s' should succeed", points[i].name);
        if (track) {
            const float left = ChannelRMS(&state, IDX_FL);
            const float right = ChannelRMS(&state, IDX_FR);

            if (points[i].expect_left == 0.0f) {
                Check(LevelIsSilent(left),
                      "'%s': FL should be silent, got RMS %.5f", points[i].name, left);
            } else {
                Check(LevelNear(left, points[i].expect_left),
                      "'%s': FL RMS %.5f should be near %.5f",
                      points[i].name, left, points[i].expect_left);
            }

            if (points[i].expect_right == 0.0f) {
                Check(LevelIsSilent(right),
                      "'%s': FR should be silent, got RMS %.5f", points[i].name, right);
            } else {
                Check(LevelNear(right, points[i].expect_right),
                      "'%s': FR RMS %.5f should be near %.5f",
                      points[i].name, right, points[i].expect_right);
            }
        }
        FinishRender(mixer);
    }
}

/* Constant-power property: anywhere in the front panning window the summed
 * power of the two stereo speakers must stay constant as the image moves. */
static void TestStereoConstantPower(void)
{
    /* All positions are normalized to unit distance, so any level difference
     * is panning, not distance attenuation. */
    static const MIX_Point3D positions[] = {
        { -0.44721360f, 0.0f, -0.89442719f },  /* off-center left  */
        {  0.0f,        0.0f, -1.0f        },  /* dead ahead       */
        {  0.44721360f, 0.0f, -0.89442719f },  /* off-center right */
    };

    SDL_Log("Test 1b: stereo output, total power stays constant while the image pans");

    float reference_power = -1.0f;
    for (int i = 0; i < (int) SDL_arraysize(positions); i++) {
        CaptureState state;
        MIX_Mixer *mixer = NULL;
        MIX_Track *track = RenderPositionedSource(2, &positions[i], &state, &mixer);
        Check(track != NULL, "setup %d should succeed", i);
        if (track) {
            const float left = ChannelRMS(&state, IDX_FL);
            const float right = ChannelRMS(&state, IDX_FR);
            const float power = (left * left) + (right * right);
            if (reference_power < 0.0f) {
                reference_power = power;
                Check(power > 0.0f, "panned source should produce output");
            } else {
                Check(SDL_fabsf(power - reference_power) <= GAIN_TOLERANCE * reference_power,
                      "position %d: summed power %.6f should stay near reference %.6f",
                      i, power, reference_power);
            }
        }
        FinishRender(mixer);
    }
}

/*
 * Test 2a: with the bearing held fixed (dead ahead), moving the same source
 * farther away must reduce the level through distance attenuation alone. The
 * stereo image (the FL/FR balance) must remain centered and identical at
 * every distance, so the volume change is distinguishable from panning.
 */
static void TestDistanceAttenuationVersusPanning(void)
{
    static const struct { float distance; float expected_gain; } steps[] = {
        { 1.0f, 1.0f },                /* at/below the reference distance: no attenuation */
        { 3.0f, 1.0f / 3.0f },
        { 9.0f, 1.0f / 9.0f },
    };

    SDL_Log("Test 2a: fixed bearing (dead ahead), distance attenuation with unchanged panning");

    for (int i = 0; i < (int) SDL_arraysize(steps); i++) {
        const MIX_Point3D pos = { 0.0f, 0.0f, -steps[i].distance };
        CaptureState state;
        MIX_Mixer *mixer = NULL;
        MIX_Track *track = RenderPositionedSource(2, &pos, &state, &mixer);
        Check(track != NULL, "setup at distance %.1f should succeed", steps[i].distance);
        if (track) {
            const float left = ChannelRMS(&state, IDX_FL);
            const float right = ChannelRMS(&state, IDX_FR);
            const float expected = SOURCE_RMS * 0.70710678f * steps[i].expected_gain;

            Check(LevelNear(left, expected),
                  "distance %.1f: FL RMS %.5f should be near attenuated level %.5f",
                  steps[i].distance, left, expected);
            Check(LevelNear(right, expected),
                  "distance %.1f: FR RMS %.5f should be near attenuated level %.5f",
                  steps[i].distance, right, expected);

            /* The image stays centered: both speakers must match regardless of distance. */
            const float balance = (left + right) > 0.0f ? SDL_fabsf(left - right) / (left + right) : 1.0f;
            Check(balance < GAIN_TOLERANCE,
                  "distance %.1f: FL/FR balance %.5f should remain centered",
                  steps[i].distance, balance);
        }
        FinishRender(mixer);
    }

    /* Explicitly contrast the two effects: the near and far sources share a
     * bearing (equal panning), but the far source's level must be markedly lower. */
    CaptureState near_state, far_state;
    MIX_Mixer *near_mixer = NULL, *far_mixer = NULL;
    const MIX_Point3D near_pos = { 0.0f, 0.0f, -1.0f };
    const MIX_Point3D far_pos = { 0.0f, 0.0f, -9.0f };
    MIX_Track *near_track = RenderPositionedSource(2, &near_pos, &near_state, &near_mixer);
    MIX_Track *far_track = RenderPositionedSource(2, &far_pos, &far_state, &far_mixer);
    Check(near_track && far_track, "near/far comparison setup should succeed");
    if (near_track && far_track) {
        const float near_level = ChannelRMS(&near_state, IDX_FL);
        const float far_level = ChannelRMS(&far_state, IDX_FL);
        Check(far_level < near_level * 0.5f,
              "far source RMS %.5f must be less than half the near source RMS %.5f",
              far_level, near_level);

        const float near_balance = SDL_fabsf(ChannelRMS(&near_state, IDX_FL) - ChannelRMS(&near_state, IDX_FR));
        const float far_balance = SDL_fabsf(ChannelRMS(&far_state, IDX_FL) - ChannelRMS(&far_state, IDX_FR));
        Check(near_balance < SILENCE_LEVEL && far_balance < SILENCE_LEVEL,
              "both distances must keep the centered image (balance %.5f / %.5f)",
              near_balance, far_balance);
    }
    FinishRender(near_mixer);
    FinishRender(far_mixer);
}

/*
 * Test 2b: switching to layouts that contain a low-frequency (LFE) channel,
 * the positional sound must be rendered onto the physical full-range speaker
 * corresponding to its direction, and must never be routed to the LFE.
 */
static void TestSurround41Layout(void)
{
    /* 4.1 layout: FL, FR, LFE, BL, BR. VBAP treats the four full-range
     * speakers as quad, with the LFE collapsed out of positioning.
     *
     * The VBAP table is quantized to 10-degree buckets (MIX_VBAP2D_RESOLUTION
     * is 36), so a cardinal direction that is not itself a speaker position
     * is rendered across the two speakers bracketing that sector rather than
     * at an exact 50/50 split. The robust assertions are therefore:
     *   - the LFE never carries the source;
     *   - only the speakers of the correct sector carry it;
     *   - the two gains of a pair are the same order of magnitude;
     *   - the summed (normalized) power of the pair is preserved. */
    SDL_Log("Test 2b: 4.1 output, positional audio maps to full-range speakers and the LFE stays silent");

    const struct {
        const char *name;
        MIX_Point3D pos;
        int first_speaker;
        int second_speaker;
        int quiet_a;
        int quiet_b;
    } cases[] = {
        /* north (dead ahead) falls in the FL/FR sector, rear speakers idle. */
        { "dead ahead",     { 0.0f, 0.0f, -1.0f }, IDX_FL,    IDX_FR,    IDX_BL_41, IDX_BR_41 },
        /* east (straight right) falls in the FR/BR sector, the other two idle. */
        { "straight right", { 1.0f, 0.0f,  0.0f }, IDX_FR,    IDX_BR_41, IDX_FL,    IDX_BL_41 },
        /* south (straight back) falls in the BL/BR sector, front speakers idle. */
        { "straight back",  { 0.0f, 0.0f,  1.0f }, IDX_BL_41, IDX_BR_41, IDX_FL,    IDX_FR    },
    };

    for (int i = 0; i < (int) SDL_arraysize(cases); i++) {
        CaptureState state;
        MIX_Mixer *mixer = NULL;
        MIX_Track *track = RenderPositionedSource(5, &cases[i].pos, &state, &mixer);
        Check(track != NULL, "4.1 setup for '%s' should succeed", cases[i].name);
        if (track) {
            const float lfe = ChannelRMS(&state, IDX_LFE_41);
            Check(LevelIsSilent(lfe),
                  "4.1 '%s': LFE must be silent, got RMS %.5f", cases[i].name, lfe);

            const float first = ChannelRMS(&state, cases[i].first_speaker);
            const float second = ChannelRMS(&state, cases[i].second_speaker);
            const float quiet_a = ChannelRMS(&state, cases[i].quiet_a);
            const float quiet_b = ChannelRMS(&state, cases[i].quiet_b);

            Check(first > SILENCE_LEVEL && second > SILENCE_LEVEL,
                  "4.1 '%s': both sector speakers should carry the source (%.5f / %.5f)",
                  cases[i].name, first, second);
            Check(LevelIsSilent(quiet_a) && LevelIsSilent(quiet_b),
                  "4.1 '%s': the other sector's speakers must be silent (%.5f / %.5f)",
                  cases[i].name, quiet_a, quiet_b);

            /* Quantized VBAP splits a sector unequally but never collapses it
             * to one speaker: the smaller gain stays a substantial fraction. */
            const float smaller = SDL_min(first, second);
            const float larger = SDL_max(first, second);
            Check(smaller >= 0.5f * larger,
                  "4.1 '%s': sector pair should be the same order of magnitude (%.5f vs %.5f)",
                  cases[i].name, smaller, larger);

            /* Normalized gains are unit-length, so the pair's total RMS power
             * must equal the source power regardless of where it sits in the sector. */
            const float pair_power_rms = SDL_sqrtf((first * first) + (second * second));
            Check(LevelNearVBAP(pair_power_rms, SOURCE_RMS),
                  "4.1 '%s': pair power RMS %.5f should be preserved near source RMS %.5f",
                  cases[i].name, pair_power_rms, SOURCE_RMS);
        }
        FinishRender(mixer);
    }
}

static void TestSurround51Layout(void)
{
    /* 5.1 layout: FL, FR, FC, LFE, BL, BR. With a dedicated front-center
     * speaker, a dead-ahead source lands on FC alone. */
    SDL_Log("Test 2c: 5.1 output, dead-ahead source lands on the center speaker and the LFE stays silent");

    const MIX_Point3D ahead = { 0.0f, 0.0f, -1.0f };
    CaptureState state;
    MIX_Mixer *mixer = NULL;
    MIX_Track *track = RenderPositionedSource(6, &ahead, &state, &mixer);
    Check(track != NULL, "5.1 setup should succeed");
    if (track) {
        const float fl = ChannelRMS(&state, IDX_FL);
        const float fr = ChannelRMS(&state, IDX_FR);
        const float fc = ChannelRMS(&state, IDX_FC_51);
        const float lfe = ChannelRMS(&state, IDX_LFE_51);
        const float bl = ChannelRMS(&state, IDX_BL_51);
        const float br = ChannelRMS(&state, IDX_BR_51);

        Check(LevelNear(fc, SOURCE_RMS),
              "5.1 dead-ahead: FC RMS %.5f should be near source RMS %.5f",
              fc, SOURCE_RMS);
        Check(LevelIsSilent(fl) && LevelIsSilent(fr),
              "5.1 dead-ahead: FL/FR should be silent (%.5f / %.5f)", fl, fr);
        Check(LevelIsSilent(bl) && LevelIsSilent(br),
              "5.1 dead-ahead: BL/BR should be silent (%.5f / %.5f)", bl, br);
        Check(LevelIsSilent(lfe),
              "5.1 dead-ahead: LFE must be silent, got RMS %.5f", lfe);
    }
    FinishRender(mixer);

    /* A unit-distance source at 45 degrees to the front-right. In the 5.1
     * VBAP table the sector wrapping across the zero-degree line is the
     * BR/FR pair, so the source is rendered onto those two full-range
     * speakers (FR dominant, at gains 0.966 / 0.259), while FL, FC, BL and
     * the LFE stay silent. The two gains form a unit-length vector, so the
     * pair's total power is preserved. */
    const MIX_Point3D front_right = { 0.70710678f, 0.0f, -0.70710678f };
    CaptureState state2;
    MIX_Mixer *mixer2 = NULL;
    MIX_Track *track2 = RenderPositionedSource(6, &front_right, &state2, &mixer2);
    Check(track2 != NULL, "5.1 front-right setup should succeed");
    if (track2) {
        const float fl = ChannelRMS(&state2, IDX_FL);
        const float fr = ChannelRMS(&state2, IDX_FR);
        const float fc = ChannelRMS(&state2, IDX_FC_51);
        const float lfe = ChannelRMS(&state2, IDX_LFE_51);
        const float bl = ChannelRMS(&state2, IDX_BL_51);
        const float br = ChannelRMS(&state2, IDX_BR_51);

        Check(fr > SILENCE_LEVEL && br > SILENCE_LEVEL,
              "5.1 front-right: FR (%.5f) and BR (%.5f) should both carry the source", fr, br);
        Check(fr > br,
              "5.1 front-right: nearer FR (%.5f) should dominate BR (%.5f)", fr, br);
        Check(LevelNear(fr, SOURCE_RMS * 0.9659f),
              "5.1 front-right: FR RMS %.5f should match VBAP gain 0.966 (%.5f)",
              fr, SOURCE_RMS * 0.9659f);
        Check(LevelNear(br, SOURCE_RMS * 0.2588f),
              "5.1 front-right: BR RMS %.5f should match VBAP gain 0.259 (%.5f)",
              br, SOURCE_RMS * 0.2588f);
        Check(LevelIsSilent(fl) && LevelIsSilent(fc) && LevelIsSilent(bl),
              "5.1 front-right: FL/FC/BL must be silent (%.5f / %.5f / %.5f)", fl, fc, bl);
        Check(LevelIsSilent(lfe),
              "5.1 front-right: LFE must be silent, got RMS %.5f", lfe);

        const float pair_power_rms = SDL_sqrtf((fr * fr) + (br * br));
        Check(LevelNearVBAP(pair_power_rms, SOURCE_RMS),
              "5.1 front-right: FR/BR pair power RMS %.5f should be preserved near source RMS %.5f",
              pair_power_rms, SOURCE_RMS);
    }
    FinishRender(mixer2);
}

/* Distance attenuation must survive the layout change: on 5.1, a farther
 * dead-ahead source stays locked to FC but gets quieter. */
static void TestSurroundDistanceAttenuation(void)
{
    SDL_Log("Test 2d: 5.1 output, distance attenuation applies on the center speaker too");

    CaptureState near_state, far_state;
    MIX_Mixer *near_mixer = NULL, *far_mixer = NULL;
    const MIX_Point3D near_pos = { 0.0f, 0.0f, -1.0f };
    const MIX_Point3D far_pos = { 0.0f, 0.0f, -4.0f };
    MIX_Track *near_track = RenderPositionedSource(6, &near_pos, &near_state, &near_mixer);
    MIX_Track *far_track = RenderPositionedSource(6, &far_pos, &far_state, &far_mixer);
    Check(near_track && far_track, "5.1 near/far setup should succeed");
    if (near_track && far_track) {
        const float near_fc = ChannelRMS(&near_state, IDX_FC_51);
        const float far_fc = ChannelRMS(&far_state, IDX_FC_51);
        Check(LevelNear(far_fc, SOURCE_RMS * 0.25f),
              "5.1 far: FC RMS %.5f should be near 1/4 source RMS %.5f",
              far_fc, SOURCE_RMS * 0.25f);
        Check(far_fc < near_fc * 0.5f,
              "5.1 far FC (%.5f) must be markedly quieter than near FC (%.5f)",
              far_fc, near_fc);
        Check(LevelIsSilent(ChannelRMS(&far_state, IDX_LFE_51)),
              "5.1 far: LFE must remain silent");
    }
    FinishRender(near_mixer);
    FinishRender(far_mixer);
}

int main(int argc, char *argv[])
{
    (void) argc;
    (void) argv;

    SDL_SetLogPriorities(SDL_LOG_PRIORITY_VERBOSE);

    if (!SDL_Init(0)) {
        SDL_Log("SDL_Init failed: %s", SDL_GetError());
        return 1;
    }
    if (!MIX_Init()) {
        SDL_Log("MIX_Init failed: %s", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    SDL_Log("== 3D positional audio integration tests ==");

    TestStereoFrontArc();
    TestStereoConstantPower();
    TestDistanceAttenuationVersusPanning();
    TestSurround41Layout();
    TestSurround51Layout();
    TestSurroundDistanceAttenuation();

    SDL_Log("== %d checks run, %d failed ==", checks_run, checks_failed);

    MIX_Quit();
    SDL_Quit();
    return (checks_failed == 0) ? 0 : 1;
}
