# NXVideo

NXVideo is the NeolyxOS media engine: a C11 library that reads a media file,
splits it into compressed packets, decodes them into pictures and audio
samples, and converts pictures to the BGRA layout of a NeolyxOS window buffer.
The video player, the Zepra browser and editors are meant to share it.

It runs in userspace, uses only the C library (nxlibc on NeolyxOS), has no
threads and no global state, and decodes in software. NeolyxOS has no
hardware video decoding yet.

## Layers

Lowest first. Each header can be used without the ones above it.

| Header | What it does |
| :-- | :-- |
| `include/nxvideo/nxvideo_types.h` | Error codes, codec and pixel-format numbers, streams, packets, frames, frame pools, the `NXVIDEO_MAX_*` limits |
| `include/nxvideo/nxvideo_io.h` | Reader: four callbacks (read, seek, size, close); file and memory readers are provided |
| `include/nxvideo/nxvideo_media.h` | Demuxer (container to packets), codec registry, decoder (packets to frames or audio) |
| `include/nxvideo/nxvideo_convert.h` | Y'CbCr / RGB to BGRA, BGRA scaling, letterbox rectangle |
| `include/nxvideo/nxvideo.h` | Umbrella header, plus the timed player (open, play, pause, seek, callbacks, audio sink) |
| `include/nxvideo/nxvideo_cpp.hpp` | C++ wrapper around the player (RAII, `std::function` callbacks) |

Sources:

| Folder | Contents |
| :-- | :-- |
| `src/core/` | Reader, demuxer front end, decoder front end, frames and pools, the player (`player.c`), a steady clock for apps (`platform.c`), shared helpers (`util.c`), version and error strings (`init.c`) |
| `src/formats/` | Container parsers (AVI, MP4) |
| `src/codecs/` | Decoders (PCM, raw video, Motion JPEG) and the H.264 adapter (`h264.c`) |
| `src/codecs/h264/` | The H.264 decoder: a self-contained library with its own header `nxh264.h`, written for NeolyxOS from the ITU-T H.264 specification; `tests/` holds the host tool and the bit-exactness script |
| `src/convert/` | Colour conversion and scaling |
| `src/nxv_internal.h` | Internal interfaces shared by the files above |

## The player

No threads: the app calls `nxvideo_player_update(player, now_ms)` from its
loop (every 5 - 20 ms) with a steady clock such as `nxsys_time()`. Each call
does a bounded slice of work: it works out the media clock, feeds the audio
sink, decodes the pictures that are due (at most 8 packets per call), skips
packets that are already late, and presents the newest due picture once
through the frame callback and `nxvideo_player_current_frame()`.

- Clock: the system time scaled by the rate (0.25 - 4.0); or, while an
  audio sink plays (rate 1 only), what the sink has taken minus what it
  still holds; or the app's own clock (`nxvideo_player_set_audio_clock`).
- Seeks are exact: decoding restarts at the keyframe before the position and
  the pictures before it are not shown. Stopped or paused, `update` shows
  the picture at the position, so a seek while paused updates the screen.
- AVI gaps (empty chunks) keep the previous picture on screen.
- Callbacks may call play, pause, seek and the setters; open, close, destroy
  and update on the same player are refused there (`NXVIDEO_ERROR_STATE`).
- Statistics: pictures presented, dropped (late), decode errors, audio
  frames taken by the sink.

`tests/userland/nxvideodemo` plays a clip in a window on NeolyxOS
(`scripts/qemu_run.sh --run nxvideodemo`).

## Supported

- Containers: AVI, MP4 / MOV including
  fragmented MP4 (`moof` / `traf`).
- Video decoders: Motion JPEG (baseline JPEG only), uncompressed video
  (`RAWVIDEO`), H.264 (see below).
- Audio decoder: PCM in the sample layouts of `nxvideo_sample_format_t`,
  output as interleaved 32-bit float.
- Conversion (`src/convert/convert.c`):
  - Input: YUV420P, YUV422P, YUV444P, GRAY8, RGB24, BGR24, RGBA32, BGRA32.
  - Y'CbCr matrices BT.601 and BT.709, full range (luma 0..255) and limited
    range (luma 16..235, chroma 16..240). An unspecified matrix means BT.709
    for pictures 720 rows or taller, BT.601 below that.
  - Integer 16.16 fixed-point arithmetic; results are within 2 of an exact
    floating-point conversion. Chroma is repeated, not interpolated.
  - Output: BGRA bytes with alpha 255. Bytes past `width * 4` in each
    destination row are never written.
  - Scaling: nearest and bilinear (pixel-centre sampling, edges clamped).
    Bilinear reads four source pixels, so shrinking below half size skips
    pixels.
  - `nxvideo_fit_rect`: the largest centred rectangle with the picture's
    shape inside a box (letterbox / pillarbox).

### H.264

`src/codecs/h264/` decodes progressive 8-bit 4:2:0 H.264 / AVC, in software,
one thread, plain C. It is built by default (`make H264=0` leaves it out;
`nxvideo_has_h264()` tells an app which build it has).

- Profiles: Constrained Baseline, Main, High (progressive streams only).
- Entropy coding: CAVLC and CABAC.
- Slices: I, P, B; several slices per picture; multiple reference frames,
  reference list modification, long-term references and memory management
  commands; all three picture order count types; frame number gaps.
- Prediction: intra 4x4, 8x8, 16x16 and chroma, I_PCM, constrained intra
  prediction; quarter-sample motion compensation for all partition sizes;
  P and B skip, spatial and temporal direct; explicit and implicit weighted
  prediction.
- Transforms: 4x4 and 8x8, flat and custom scaling lists (SPS and PPS, with
  the fall-back rules), both chroma QP offsets.
- In-loop deblocking, including the per-slice offsets and modes 1 and 2.
- Input: Annex B (start codes, as in AVI) or length-prefixed NAL units with
  an `avcC` record (MP4). Output: YUV420P at the cropped size, in display
  order, with the range and matrix of the VUI. Presentation times: in MP4
  each picture keeps the time of its packet; in AVI (which stores no
  presentation times) pictures get the packet times in rising order.
- Damaged data: a picture with a broken slice is filled in from the previous
  picture, `nxvideo_decoder_send` reports `NXVIDEO_ERROR_DECODE` for that
  packet and decoding goes on. Dimensions and picture memory are checked
  against `NXVIDEO_MAX_WIDTH`, `NXVIDEO_MAX_HEIGHT`, `NXVIDEO_MAX_PIXELS` and
  `NXVIDEO_H264_MAX_DPB_BYTES` (256 MiB by default) before anything is
  allocated.

Checked against ffmpeg as a black box: `src/codecs/h264/tests/oracle.sh`
encodes 100+ short streams with x264, one feature at a time and at several
sizes, and compares every decoded frame byte for byte. See the script's
output for the current table; every supported case is bit-exact.

Speed on the development host (x86_64 desktop, one core, gcc 15 `-O2`, no
SIMD; x264 High profile, `-preset medium -crf 23`, `testsrc2`, 300 frames,
decode only, measured with `tests/h264dec -bench 3`):

| Picture size | Bit rate | Frames per second | Peak memory of the test tool |
| :-- | :-- | :-- | :-- |
| 640x360 | 0.8 Mbit/s at 30 fps | about 570 | 5 MiB (1 MiB of it is the stream) |
| 1280x720 | 3.0 Mbit/s at 30 fps | about 125 | 15 MiB (4 MiB of it is the stream) |

Memory: the decoder keeps the pictures the stream's level and
`max_num_ref_frames` require, plus the one being decoded and those waiting
for output. A picture takes 528 bytes per macroblock (384 of samples, 144 of
motion data): 0.5 MiB at 640x360, 1.9 MiB at 1280x720. Pictures are
allocated when first needed. The engine adapter adds a pool of output
frames (1.5 bytes per pixel each).

H.264 is covered by patents in some countries; whether and how NeolyxOS
ships this decoder (licensing) is the project owner's decision.

## Not supported

- H.264: interlaced, field and MBAFF pictures; flexible macroblock ordering,
  arbitrary slice order (slice groups); data partitioning; SP / SI slices;
  High 10, 4:2:2, 4:4:4 and monochrome streams; lossless transform bypass;
  the scalable and multiview extensions (only the base layer / base view is
  decoded). These are refused with `NXVIDEO_ERROR_UNSUPPORTED`
  (`nxh264_unsupported_reason()` gives the reason as text). One case inside
  High profile is refused too: P / B slices with `cabac_init_idc` 1 in a
  stream that enables the 8x8 transform, because ten context initialisation
  values for that case are not verified yet (see `h264_tables.c`). x264 and
  ffmpeg write `cabac_init_idc` 0 unless told otherwise.
- H.265, VP8, VP9, AV1, MPEG-2/4 and compressed audio (AAC, MP3, ...) have
  no decoders.
- Progressive or arithmetic-coded JPEG in Motion JPEG.
- NV12 and P010 pixel formats: named only; conversion returns
  `NXVIDEO_ERROR_UNSUPPORTED`.
- Audio output: NeolyxOS has no audio output path for apps yet. The player
  feeds any `nxvideo_audio_sink_t`; nothing on NeolyxOS implements one until
  the kernel offers an audio call to apps (an owner decision: a new syscall).
- Time stretching: at rates other than 1.0 the sound is not played.
- Network sources (`BUFFERING` is never used).
- Hardware decoding, threads.

## Limits

Media files are treated as hostile input. Every size read from a file is
checked before anything is allocated, and a file that needs more than a limit
is refused with `NXVIDEO_ERROR_LIMIT`. Defaults (from `nxvideo_types.h`; most
can be overridden with `-D` at build time):

| Limit | Default |
| :-- | :-- |
| `NXVIDEO_MAX_WIDTH`, `NXVIDEO_MAX_HEIGHT` | 8192 |
| `NXVIDEO_MAX_PIXELS` (width * height) | 4096 * 4096 |
| `NXVIDEO_MAX_STREAMS` | 8 (further tracks are ignored) |
| `NXVIDEO_MAX_INDEX_ENTRIES` | 2^20 samples per track |
| `NXVIDEO_MAX_PACKET_SIZE` | 16 MiB |
| `NXVIDEO_MAX_HEADER_SIZE` | 32 MiB (MP4 `moov` / `moof`, AVI `hdrl` / `idx1`) |
| `NXVIDEO_MAX_EXTRADATA` | 1 MiB |
| `NXVIDEO_MAX_CHANNELS` | 8 |
| `NXVIDEO_MAX_SAMPLE_RATE` | 768000 |
| `NXVIDEO_H264_MAX_DPB_BYTES` (`src/codecs/h264.c`) | 256 MiB of H.264 reference pictures per decoder |

## Building

From the repository root:

```sh
make -C nxvideo            # = make -C nxvideo neolyx
make -C nxvideo neolyx     # build/neolyx/libnxvideo.a for NeolyxOS (builds nxlibc first)
make -C nxvideo host       # build/host/libnxvideo.a with the host gcc, for tests
make -C nxvideo check      # fails if the NeolyxOS archive needs a symbol nxlibc lacks
make -C nxvideo clean
```

The NeolyxOS build uses `NXLIBC_CFLAGS` from `sdk/libc/nxlibc.mk`
(freestanding x86_64, nxlibc headers only). nxlibc provides the `FILE`
functions the file reader uses, so `NXVIDEO_NO_STDIO` is not set; define it
to build without the file reader. Both builds use
`-std=c11 -O2 -Wall -Wextra -Werror`.

A NeolyxOS app links `build/neolyx/libnxvideo.a` before nxlibc:

```make
$(LD) $(NXLIBC_LDFLAGS) -o app $(NXLIBC_CRT0) app.o nxvideo/build/neolyx/libnxvideo.a $(NXLIBC_LIB)
```

## Testing

Host tests live in `tests/host/` and are built with AddressSanitizer and
UndefinedBehaviorSanitizer. The conversion test, from the repository root:

```sh
gcc -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Inxvideo/include -Inxvideo/src tests/host/nxvideo_convert_test.c \
    nxvideo/src/convert/convert.c nxvideo/src/core/util.c nxvideo/src/core/init.c -lm \
    -o /tmp/nxvideo_convert_test && /tmp/nxvideo_convert_test
```

Other parts of the engine have their own `tests/host/nxvideo_*_test.c`
files (avi, mp4, codec, convert, player, h264) and fixtures under
`tests/host/data/nxvideo/`. The player test runs on a simulated clock, so its
timing checks are exact.
`scripts/run_host_tests.sh` runs the registered host tests.

The H.264 test (`tests/host/nxvideo_h264_test.c`) needs no ffmpeg: it
decodes small committed streams and compares each frame with the checksum
ffmpeg produced when `tests/host/data/nxvideo/make_h264_fixtures.sh` made
them, through the library, the engine (MP4, fragmented MP4, AVI) and the
player, and it feeds the decoder every truncation of two streams and several
thousand damaged copies. The full comparison against ffmpeg, which needs
ffmpeg with libx264 on the host:

```sh
nxvideo/src/codecs/h264/tests/oracle.sh -j 8      # all cases; add a word to filter by name
```
