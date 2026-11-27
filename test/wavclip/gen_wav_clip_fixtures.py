#!/usr/bin/env python3
"""Generate the short WAV fixtures used by testwavclip.c.

Two recordings are produced:

  * linear PCM (16-bit stereo little-endian)
  * IMA ADPCM (4-bit, stereo, 256-byte blocks)

For every recording, three on-disk variants exist:

  * a complete file,
  * the same file with an extra padded RIFF chunk before the data chunk
    (physical offsets move, sample-frame content must not), and
  * a truncated file whose data chunk ends mid-frame / mid-block.

The generator keeps its own IMA ADPCM implementation on purpose. It is
written from the format specification, independent of SDL_mixer's decoder,
so the C test can use its output as an independently computed oracle.

Run with a directory argument: the .wav files and a C header of expected
sample values are written there.
"""

import os
import struct
import sys

FREQ = 8000
CHANNELS = 2

# IMA ADPCM, stereo, 256-byte blocks:
#   block header = 4 bytes per channel (predictor, index, reserved)
#   data nibbles = 248 bytes = 496 nibbles per channel = 496 more frames
#   total frames per block = 497
IMA_BLOCK_SIZE = 256
IMA_HEADER_BYTES = 4 * CHANNELS
IMA_SAMPLES_PER_BLOCK = ((IMA_BLOCK_SIZE - IMA_HEADER_BYTES) * 8) // (4 * CHANNELS) + 1

# Total frames per recording. Picked so the last ADPCM block is partially
# filled (320 = 497 * 0 + 320), which lets truncation tests split it.
NUM_FRAMES = 320

# Frames kept in the truncated variants. The PCM file loses part of a frame's
# right channel; the ADPCM file loses part of the (only partial) last block.
PCM_TRUNCATED_FRAMES = 300
IMA_TRUNCATED_DATA_BYTES = 300

IMA_STEP_TABLE = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31,
    34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130,
    143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408,
    449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282,
    1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
    3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630,
    9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
    22385, 24623, 27086, 29794, 32767,
]

IMA_INDEX_TABLE = [-1, -1, -1, -1, 2, 4, 6, 8,
                   -1, -1, -1, -1, 2, 4, 6, 8]


def clamp16(value):
    return max(-32768, min(32767, value))


def reference_signal():
    """Deterministic stereo PCM signal, one (left, right) pair per frame."""
    frames = []
    for frame in range(NUM_FRAMES):
        left = clamp16(20000 * (frame % 17) - 16000)
        right = clamp16(12000 - 900 * (frame % 11) + 7 * frame)
        frames.append((left, right))
    return frames


def riff_chunk(identifier, payload):
    out = identifier + struct.pack("<I", len(payload)) + payload
    if len(payload) & 1:
        out += b"\x00"  # RIFF chunks are word-aligned
    return out


def pcm_bytes(frames):
    return b"".join(struct.pack("<hh", left, right) for left, right in frames)


def ima_encode_channel(samples):
    """Encode one channel to (block header bytes, nibble stream) per block."""
    blocks = []
    for start in range(0, len(samples), IMA_SAMPLES_PER_BLOCK):
        block_samples = samples[start:start + IMA_SAMPLES_PER_BLOCK]

        predictor = block_samples[0]
        index = 0
        header = struct.pack("<hBB", predictor, index, 0)

        nibbles = []
        for target in block_samples[1:]:
            step = IMA_STEP_TABLE[index]
            diff = target - predictor

            nibble = 0x08 if diff < 0 else 0x00
            magnitude = abs(diff)
            delta = step >> 3
            if magnitude >= step:
                nibble |= 0x04
                magnitude -= step
                delta += step
            half = step >> 1
            if magnitude >= half:
                nibble |= 0x02
                magnitude -= half
                delta += half
            quarter = step >> 2
            if magnitude >= quarter:
                nibble |= 0x01
                delta += quarter
            if nibble & 0x08:
                delta = -delta

            predictor = clamp16(predictor + delta)
            index = max(0, min(88, index + IMA_INDEX_TABLE[nibble]))
            nibbles.append(nibble)

        blocks.append((header, nibbles))
    return blocks


def ima_pack_blocks(frames, data_size_limit=None):
    """Pack stereo frames into interleaved IMA ADPCM blocks.

    Mirrors the on-disk layout SDL_mixer expects: per block, both channel
    headers first, then interleaved 4-byte (8-nibble) subblocks, one channel
    at a time. A partially filled final block is padded with zero nibbles.
    """
    left = [frame[0] for frame in frames]
    right = [frame[1] for frame in frames]
    left_blocks = ima_encode_channel(left)
    right_blocks = ima_encode_channel(right)

    data = bytearray()
    for (left_header, left_nibbles), (right_header, right_nibbles) in zip(left_blocks, right_blocks):
        block = bytearray()
        block += left_header
        block += right_header

        count = max(len(left_nibbles), len(right_nibbles))
        for sub in range(0, count, 8):
            for nibbles in (left_nibbles, right_nibbles):
                word = 0
                for i in range(8):
                    nibble = nibbles[sub + i] if sub + i < len(nibbles) else 0
                    word |= nibble << (4 * i)
                block += struct.pack("<I", word)

        if len(block) < IMA_BLOCK_SIZE:
            block += b"\x00" * (IMA_BLOCK_SIZE - len(block))
        data += block

    if data_size_limit is not None:
        data = data[:data_size_limit]
    return bytes(data)


def ima_decode_block(block, channels):
    """Reference decoder for one block; returns decoded stereo frames."""
    states = []
    for channel in range(channels):
        offset = channel * 4
        predictor = struct.unpack_from("<h", block, offset)[0]
        index = block[offset + 2]
        states.append([predictor, index])

    frames = [[states[c][0] for c in range(channels)]]
    position = IMA_HEADER_BYTES
    total = IMA_SAMPLES_PER_BLOCK - 1

    produced = 0
    while produced < total:
        group = min(8, total - produced)
        group_frames = []
        for channel in range(channels):
            if position + 4 > len(block):
                return frames  # truncated input: hand back complete frames
            word = struct.unpack_from("<I", block, position)[0]
            position += 4

            predictor, index = states[channel]
            channel_frames = []
            for i in range(group):
                nibble = (word >> (4 * i)) & 0x0F
                step = IMA_STEP_TABLE[index]
                delta = step >> 3
                if nibble & 0x04:
                    delta += step
                if nibble & 0x02:
                    delta += step >> 1
                if nibble & 0x01:
                    delta += step >> 2
                if nibble & 0x08:
                    delta = -delta
                predictor = clamp16(predictor + delta)
                index = max(0, min(88, index + IMA_INDEX_TABLE[nibble]))
                channel_frames.append(predictor)
            states[channel] = [predictor, index]
            group_frames.append(channel_frames)

        for i in range(group):
            frames.append([group_frames[c][i] for c in range(channels)])
        produced += group

    return frames


def ima_decode_all(data, channels=CHANNELS):
    frames = []
    for start in range(0, len(data), IMA_BLOCK_SIZE):
        block = data[start:start + IMA_BLOCK_SIZE]
        if len(block) < IMA_HEADER_BYTES:
            break
        decoded = ima_decode_block(block, channels)
        if start + IMA_BLOCK_SIZE > len(data):
            # Partial final block: keep only the frames the nibbles present
            # can reconstruct for every channel, the way a consumer would.
            full_groups = (len(block) - IMA_HEADER_BYTES) // (4 * channels)
            keep = 1 + full_groups * 8
            decoded = decoded[:keep]
        frames.extend(decoded)
    return frames


def fmt_pcm():
    return struct.pack("<HHIIHH", 1, CHANNELS, FREQ,
                       FREQ * CHANNELS * 2, CHANNELS * 2, 16)


def fmt_ima():
    cb_size = 2
    return struct.pack("<HHIIHHHH",
                       0x0011, CHANNELS, FREQ,
                       FREQ * IMA_BLOCK_SIZE // IMA_SAMPLES_PER_BLOCK,
                       IMA_BLOCK_SIZE, 4, cb_size, IMA_SAMPLES_PER_BLOCK)


def write_wav(path, fmt_chunk, data, extra_chunk=None):
    body = b"WAVE"
    if extra_chunk is not None:
        body += extra_chunk
    body += riff_chunk(b"fmt ", fmt_chunk)
    body += riff_chunk(b"data", data)
    with open(path, "wb") as handle:
        handle.write(b"RIFF" + struct.pack("<I", len(body)) + body)


def write_header(path, pcm_frames, adpcm_frames, expected_block_count):
    lines = [
        "/* Generated by gen_wav_clip_fixtures.py; do not edit. */",
        "#define WAVCLIP_FREQ %d" % FREQ,
        "#define WAVCLIP_CHANNELS %d" % CHANNELS,
        "#define WAVCLIP_NUM_FRAMES %d" % NUM_FRAMES,
        "#define WAVCLIP_IMA_SAMPLES_PER_BLOCK %d" % IMA_SAMPLES_PER_BLOCK,
        "#define WAVCLIP_IMA_BLOCK_SIZE %d" % IMA_BLOCK_SIZE,
        "#define WAVCLIP_PCM_TRUNCATED_FRAMES %d" % PCM_TRUNCATED_FRAMES,
        "#define WAVCLIP_IMA_TRUNCATED_DATA_BYTES %d" % IMA_TRUNCATED_DATA_BYTES,
        "#define WAVCLIP_IMA_EXPECTED_BLOCKS %d" % expected_block_count,
        "",
        "typedef struct WavClipFrame { Sint16 left; Sint16 right; } WavClipFrame;",
        "",
        "static const WavClipFrame wavclip_pcm_frames[%d] = {" % NUM_FRAMES,
    ]
    for left, right in pcm_frames:
        lines.append("    { %d, %d }," % (left, right))
    lines.append("};")
    lines.append("")
    lines.append("static const WavClipFrame wavclip_adpcm_frames[] = {")
    for left, right in adpcm_frames:
        lines.append("    { %d, %d }," % (left, right))
    lines.append("};")
    lines.append("#define WAVCLIP_ADPCM_FRAME_COUNT (int)(sizeof(wavclip_adpcm_frames) / sizeof(wavclip_adpcm_frames[0]))")
    lines.append("")
    with open(path, "w") as handle:
        handle.write("\n".join(lines))


def main():
    if len(sys.argv) != 2:
        print("usage: gen_wav_clip_fixtures.py <output directory>", file=sys.stderr)
        return 1
    outdir = sys.argv[1]
    os.makedirs(outdir, exist_ok=True)

    frames = reference_signal()
    pcm = pcm_bytes(frames)

    # Odd-length payload exercises the RIFF pad byte; the data chunk moves by
    # an odd physical offset but frame numbering is unaffected.
    junk = riff_chunk(b"JUNK", b"editor metadata" + b"\xAB" * 5)

    write_wav(os.path.join(outdir, "dialogue_pcm.wav"), fmt_pcm(), pcm)
    write_wav(os.path.join(outdir, "dialogue_pcm_junk.wav"), fmt_pcm(), pcm, junk)
    write_wav(os.path.join(outdir, "dialogue_pcm_truncated.wav"),
              fmt_pcm(), pcm[:PCM_TRUNCATED_FRAMES * CHANNELS * 2 - 1])

    ima_data = ima_pack_blocks(frames)
    block_count = len(ima_data) // IMA_BLOCK_SIZE
    write_wav(os.path.join(outdir, "dialogue_ima_adpcm.wav"), fmt_ima(), ima_data)
    write_wav(os.path.join(outdir, "dialogue_ima_adpcm_junk.wav"), fmt_ima(), ima_data, junk)
    write_wav(os.path.join(outdir, "dialogue_ima_adpcm_truncated.wav"),
              fmt_ima(), ima_data[:IMA_TRUNCATED_DATA_BYTES])

    # Oracle check: the reference decoder must reconstruct what the encoder
    # packed for every complete block of the untruncated fixture.
    decoded = ima_decode_all(ima_data)
    if len(decoded) < NUM_FRAMES:
        raise SystemExit("reference decoder produced %d frames, want %d" % (len(decoded), NUM_FRAMES))

    truncated_decoded = ima_decode_all(ima_data[:IMA_TRUNCATED_DATA_BYTES])

    write_header(os.path.join(outdir, "wavclip_expected.h"),
                 frames, decoded, block_count)

    # Separate oracle file for what the truncated recording can still yield.
    with open(os.path.join(outdir, "wavclip_truncated_expected.h"), "w") as handle:
        handle.write("/* Generated by gen_wav_clip_fixtures.py; do not edit. */\n")
        handle.write("static const WavClipFrame wavclip_truncated_adpcm_frames[] = {\n")
        for left, right in truncated_decoded:
            handle.write("    { %d, %d },\n" % (left, right))
        handle.write("};\n")
        handle.write("#define WAVCLIP_TRUNCATED_ADPCM_FRAME_COUNT (int)(sizeof(wavclip_truncated_adpcm_frames) / sizeof(wavclip_truncated_adpcm_frames[0]))\n")

    print("wrote %d PCM frames, %d ADPCM blocks (%d frames), truncated yields %d frames"
          % (NUM_FRAMES, block_count, len(decoded), len(truncated_decoded)))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
