[← Specifications](README.md) · [Container](container.md#track-tables) · [Sound when decoding](../guides/decoding/sound.md)

# Bink Audio

This page describes the sound chunks in a Bink file. The code is in `src/audio/audio.cpp` for decoding,
`src/audio/audio_encoder.cpp` for encoding, and `src/audio/fft.cpp` for the transforms.

## Versions

| Version | Transform | Stereo | Signs |
|---|---|---|---|
| 1.0 | Real Fourier transform (RDFT) | One transform over the alternating samples of both channels | After each value |
| 1.1 | Cosine transform (DCT) | One transform per channel | After each value |
| 2 | Cosine transform (DCT) | One transform per channel | After all values of a run |

The [track tables](container.md#track-tables) tell which version a track has. A track has one or two
channels.

## Chunk

Each frame has one chunk per track. It may be empty. Otherwise it contains:

| Size | Contents |
|---|---|
| 4 | Bytes of decoded 16-bit samples in this chunk. A decoder ignores the lowest 4 bits |
| … | Blocks of sound, one after the other, each padded to a multiple of 4 bytes |

The decoder reads blocks until it has the stated number of bytes or the chunk ends. A block usually gives
more sound than one video frame lasts, so the number of blocks changes from frame to frame.

The encoder puts the sound 0.75 seconds ahead of the pictures. The first chunks are therefore larger.

## Blocks

| Samples per second | Samples per block and channel | Overlap |
|---|---|---|
| Below 22,050 | 512 | 32 |
| 22,050 to 44,099 | 1024 | 64 |
| 44,100 and more | 2048 | 128 |

Two blocks overlap by a sixteenth of their length. The decoder blends the end of the last block with the
start of the new one in a straight line. The first block has nothing to blend with. Each block gives
fifteen sixteenths of its length as output, for example 1920 samples.

## Bits

A block of version 1.1 or 2 starts with 2 unused bits. After that, each transform has:

1. **Two values**, 29 bits each: 5 bits of exponent, 23 bits of mantissa, 1 bit for the sign. The number
   is the mantissa times two to the power of the exponent minus 23.
2. **One quantizer per band.** 8 bits in version 1, 7 bits in version 2. The factor is 10 to the power of
   0.0664 times the number, and numbers above 95 count as 95.
3. **The other values**, in runs until the block is full.

A run is stored like this:

| Bits | Contents |
|---|---|
| 1 | 0: the run has 8 values. 1: the next 4 bits choose the length |
| 0 or 4 | Index into 2, 3, 4, 5, 6, 8, 9, 10, 11, 12, 13, 14, 15, 16, 32, 64. The length is 8 times this |
| 4 | Bits per value. 0 means that all values of the run are 0 |
| … | The values. Each value except 0 has a sign bit, right after it or at the end of the run |

The value times the factor of its band gives the coefficient. The result of the inverse transform is
scaled with 2 divided by the square root of its length.

## Bands

The bands start at these frequencies in Hz:

```text
0 100 200 300 400 510 630 770 920 1080 1270 1480 1720 2000 2320
2700 3150 3700 4400 5300 6400 7700 9500 12000 15500
```

Only bands that start below half the sample rate exist, and the last one goes up to there. For stereo in
version 1.0, the sample rate counts twice, because the samples of both channels are in one transform.
