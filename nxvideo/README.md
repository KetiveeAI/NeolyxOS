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
| `src/codecs/` | Decoders (PCM, raw video, Motion JPEG) |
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
  (`RAWVIDEO`).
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

## Not supported

- H.264 decoding (`NXVIDEO_CODEC_H264` is recognised in containers but has
  no decoder). H.265, VP8, VP9, AV1, MPEG-2/4 and compressed audio (AAC,
  MP3, ...) also have no decoders.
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
files (avi, mp4, codec, convert, player) and fixtures under
`tests/host/data/nxvideo/`. The player test runs on a simulated clock, so its
timing checks are exact.
`scripts/run_host_tests.sh` runs the registered host tests.
