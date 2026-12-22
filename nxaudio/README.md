# NXAudio

NXAudio is the NeolyxOS audio library: C11 code that reads an audio file,
decodes it to PCM, mixes and resamples any number of sounds, and hands the
result to an output backend. Apps, NXVideo and the Zepra browser are meant
to share it.

It runs in userspace, uses only the C library (nxlibc on NeolyxOS), has no
threads and no global state apart from the `nxaudio_init()` flag of the
handle API, and never allocates while rendering.

**Sound output on NeolyxOS does not exist yet.** The kernel has no call that
lets a process play PCM. `nxaudio_backend_neolyx()` therefore returns
`NXAUDIO_ERROR_NOT_AVAILABLE`, and everything below is tested on the host
only, into WAV files and a timed null device. What the kernel needs is
written down in `docs/kernel/proposals/audio-out.md`, which waits for the
project owner.

## Layers

Lowest first. Each header can be used without the ones above it.

| Header | What it does |
| :-- | :-- |
| `include/nxaudio/nxaudio_types.h` | Error codes, sample formats, stream description, the `NXAUDIO_MAX_*` limits, version |
| `include/nxaudio/nxaudio_io.h` | Reader: four callbacks (read, seek, size, close); file and memory readers are provided |
| `include/nxaudio/nxaudio_decode.h` | Decoder (open, read float or integer frames, seek, close), whole-file load, MP3 frame-level decoder |
| `include/nxaudio/nxaudio_mixer.h` | Mixer: voices from a decoder, from PCM in memory, or from a queue the app fills |
| `include/nxaudio/nxaudio_output.h` | Output device over a four-function backend: `null`, `wavfile`, `neolyx` |
| `include/nxaudio/nxaudio.h` | Umbrella header and the handle API (context, buffer, object, stream) |
| `include/nxaudio/nxaudio_video_sink.h` | Fills an `nxvideo_audio_sink_t` so the NXVideo player plays through a mixer. Needs NXVideo's headers; not included by `nxaudio.h` |

Sources: `src/core/` (reader, helpers, handle API), `src/codecs/` (format
probe, PCM containers, FLAC, MP3), `src/dsp/mixer.c`, `src/out/output.c`,
`src/sink/video_sink.c`.

## Formats

All decoders give interleaved 32-bit float. Lossless sources also give the
stored integers (`nxaudio_decoder_read_s32`). Numbers are from the host
tests named in "Testing".

| Format | State | What was measured |
| :-- | :-- | :-- |
| WAV (PCM 8/16/24/32 bit, float 32/64, `EXTENSIBLE`) | Decodes, seeks | 14 WAV / AIFF fixtures equal ffmpeg's output sample for sample |
| AIFF, AIFF-C (`NONE`, `sowt`, `fl32`, `fl64`) | Decodes, seeks | Same test |
| FLAC (RFC 9639: fixed and LPC predictors, all stereo modes, Rice partitions with escapes, 4 to 32 bit, 1 to 8 channels, variable block size) | Decodes, seeks exactly, checks every frame CRC and the stream MD5 | 13 fixtures (96657 samples) bit-exact with ffmpeg through file, memory and forward-only readers; 19 streams written by the test (8/12/16/20/24/32 bit) exact; 400 single-bit errors all reported. A wider run during development: 237 of 237 files that ffmpeg could decode were bit-exact |
| MP3 (MPEG-1, MPEG-2 and MPEG-2.5 Layer III: CBR, VBR, ABR, mono, stereo, MS and intensity stereo, short and mixed blocks) | Decodes, seeks to the sample, removes encoder delay and padding from Xing / Info / LAME tags, skips ID3v2 and ID3v1 | 108 encodings (9 sample rates) against ffmpeg's float decoder: equal length, RMS difference -122.0 to -132.8 dBFS, largest difference 7.9e-6 (`tests/host/data/nxaudio/mp3_matrix.sh`). 18 fixtures in the host test; against 24-bit references the difference is -134.5 dBFS RMS or lower |
| MPEG Layer I and II, free-format MP3 | Refused: `NXAUDIO_ERROR_UNSUPPORTED` | Tested with an MP2 file |
| Ogg (Vorbis, Opus, FLAC in Ogg) | Refused: `NXAUDIO_ERROR_UNSUPPORTED` | Tested with a Vorbis file |
| Anything else | `NXAUDIO_ERROR_FORMAT` | |

No decoder returns success with samples it did not decode. A format that
is recognised but has no decoder fails at open.

MP3 parts that are written from the standard but **not verified** against
another decoder, because no encoder at hand produces them:

- intensity stereo in MPEG-2 and MPEG-2.5 files (MPEG-1 intensity stereo is
  verified),
- VBRI headers (Xing / Info headers are verified),
- files with a "LAME" tag written by the LAME command-line program (tags
  written by ffmpeg's libmp3lame wrapper are verified).

Also for MP3: mixed blocks are verified on a few granules made by setting
the flag in real streams, and refused at 8 kHz
(`NXAUDIO_ERROR_UNSUPPORTED`); mixed blocks together with intensity stereo
are refused; the optional frame CRC is skipped, not checked. The Huffman
and scale factor band tables in `src/codecs/mp3_tables.h` were typed from
the tables of ISO/IEC 11172-3 and 13818-3; the decoder builds its Huffman
trees from them when it is created and refuses a table that is not a
prefix code, and the agreement with ffmpeg above
is the evidence that their values are right.

## Decoding

```c
nxaudio_decoder_t *dec;
nxaudio_error_t e = nxaudio_decoder_open_file(&dec, "/Users/me/song.flac");
if (e != NXAUDIO_OK) { /* nxaudio_error_string(e) */ }

nxaudio_stream_info_t info;
nxaudio_decoder_info(dec, &info);      /* rate, channels, frames, bits, codec */

float pcm[4096 * 2];
int64_t n;
while ((n = nxaudio_decoder_read(dec, pcm, 4096)) > 0) { /* n frames */ }
if (n < 0) { /* damaged file: nothing after the damage was returned as sound */ }

nxaudio_decoder_seek(dec, 44100 * 30); /* exact, in frames */
nxaudio_decoder_close(dec);
```

- `nxaudio_decoder_open(&dec, &reader)` takes any reader; the format is
  found from the first bytes, never from the file name. The decoder owns
  the reader from then on, also when open fails.
- A reader without `seek` works for playing from the start; seeking then
  returns `NXAUDIO_ERROR_UNSUPPORTED`.
- FLAC errors are final. After a damaged MP3 frame the read returns
  `NXAUDIO_ERROR_CORRUPT` once and the next read continues behind it.
- `nxaudio_load_file` / `nxaudio_load_memory` decode a whole file into one
  `nxaudio_pcm_t` (at most `NXAUDIO_MAX_LOAD_SAMPLES`).
- A demuxer that already has MP3 frames (NXVideo for MP4 or AVI sound) uses
  `nxaudio_mp3_create`, `nxaudio_mp3_parse_header` and
  `nxaudio_mp3_decode_frame`: one frame in, up to 1152 frames per channel
  out, 0 while the bit reservoir is still filling.

## Mixing

```c
nxaudio_mixer_t *mixer;
nxaudio_mixer_config_t mc = { 48000, 2, 32 };
nxaudio_mixer_create(&mixer, &mc);

nxaudio_voice_t music = nxaudio_mixer_add_decoder(mixer, dec, 1);  /* mixer closes dec */
nxaudio_voice_set_gain(mixer, music, 0.5f);
nxaudio_voice_play(mixer, music);

float out[480 * 2];
nxaudio_mixer_render(mixer, out, 480);   /* call from the app's loop */
```

- Pull model, one thread: `nxaudio_mixer_render` produces exactly the
  frames asked for. It does not allocate; all memory is taken when the
  mixer and its voices are created.
- Three kinds of voice: a decoder (streamed), PCM in memory (not copied),
  and a queue filled with `nxaudio_voice_queue_write` (what a film player
  or a browser uses). A queue starts after 10 ms plus one block is waiting
  and plays what it has when the writer has paused for 50 ms.
- Per voice: gain and pan (equal power; both ramped over a block so
  changes do not click), pitch (playback speed), loop, seek, pause.
- Resampling: windowed sinc (Kaiser window, 24 zero crossings to each
  side), any ratio up to 16 source frames per output frame. Measured: signal-to-noise 97 dB or better for tones between
  the usual rates, level error at most 0.0001 dB, alias rejection 103 dB
  when halving the rate.
- Channels: mono and stereo out. Sources with 3 to 8 channels are folded
  down with fixed weights (centre and surrounds at -3 dB).
- Master gain and mute (ramped) and a peak limiter that keeps the output
  within -1.0 .. 1.0.

## Output

```c
nxaudio_output_t *dev;
nxaudio_output_config_t oc = { 48000, 2, 100, "out.wav" };
nxaudio_output_open(&dev, nxaudio_backend_wavfile(), &oc, now_ms);

/* every 5 - 20 ms: renders what the device has room for and queues it */
nxaudio_output_pump(dev, mixer, now_ms);

nxaudio_output_close(dev);
```

| Backend | What it does |
| :-- | :-- |
| `nxaudio_backend_null()` | Takes sound and discards it at the real rate, by the clock the app passes in. For tests and for apps that want the timing without a device |
| `nxaudio_backend_wavfile()` | The same timing, and writes 16-bit PCM to a WAV file |
| `nxaudio_backend_neolyx()` | Always `NXAUDIO_ERROR_NOT_AVAILABLE`. See the proposal |

The library reads no clock. Every timed call takes `now_ms` from the app
(`nxsys_time()` on NeolyxOS), which also makes the tests exact.

## Handle API (`nxaudio.h`)

The older API with integer handles is kept for existing callers and is now
implemented on the layers above: `nxaudio_init`, contexts, buffers (decoded
from a file or from memory), objects (a buffer playing in a context, with
position, distance gain, pan and Doppler from the listener) and streams
(PCM pushed by the app). A context renders with
`nxaudio_context_render(ctx, out, frames)` or, with an output opened by
`nxaudio_context_open_output`, with `nxaudio_context_update(ctx, now_ms)`.
`nxaudio_device_count()` is 0 on NeolyxOS until the kernel work is done.

HRTF, reverb and the other effects of the old header are removed: the old
code for them was never called by a renderer and had no tests.

## With NXVideo

```c
nxaudio_video_sink_t *vs;
nxaudio_video_sink_create(&vs, mixer, dev, 0);
nxvideo_audio_sink_t sink;
nxaudio_video_sink_get(vs, &sink);
nxvideo_player_set_audio_sink(player, &sink);

/* loop: */
nxvideo_player_update(player, now_ms);
nxaudio_output_pump(dev, mixer, now_ms);
```

The film's sound becomes one queue voice in the mixer, next to any other
sound the app plays. The player uses the sink's `queued_ms` as its clock;
the adapter counts the sound still in the voice and in the device, so the
picture follows what is heard. Pause, seek (flush) and a change of sample
rate are handled. `src/sink/video_sink.c` is compiled only when
`nxvideo/include` exists, and uses NXVideo's types only.

## Limits

Audio files are treated as hostile input. Every size read from a file is
checked before anything is allocated.

| Limit | Default |
| :-- | :-- |
| `NXAUDIO_MAX_CHANNELS` | 8 |
| `NXAUDIO_MAX_SAMPLE_RATE` | 768000 |
| `NXAUDIO_MAX_LOAD_SAMPLES` (whole-file load) | 64 Mi samples (256 MiB of float) |
| `NXAUDIO_MAX_TAG_BYTES` (ID3v2 and metadata skipped in one step) | 64 MiB |
| `NXAUDIO_MAX_SYNC_SCAN` (bytes searched for the first MP3 frame) | 256 KiB |
| Mixer voices | 1 to 256 per mixer |
| Output queue | 2000 ms at most |

Not there: encoding, recording, time stretching without pitch change, more
than two output channels, gapless joining of separate files, tags (title,
artist, cover art are skipped, not returned), network sources, threads.

## Building

From the repository root:

```sh
make -C nxaudio            # = make -C nxaudio neolyx
make -C nxaudio neolyx     # build/neolyx/libnxaudio.a for NeolyxOS (builds nxlibc first)
make -C nxaudio host       # build/host/libnxaudio.a with the host gcc, for tests
make -C nxaudio check      # fails if the NeolyxOS archive needs a symbol nxlibc lacks
make -C nxaudio clean
```

Both builds use `-std=c11 -O2 -Wall -Wextra -Werror`. `build/` is ignored by
git. Product code includes only `<stdint.h>`, `<stddef.h>`, `<string.h>`,
`<stdlib.h>` and `<math.h>`, plus `<stdio.h>` in the file reader
(`src/core/io.c`) and the WAV backend (`src/out/output.c`); define
`NXAUDIO_NO_STDIO` to build without those two.

A NeolyxOS app links `build/neolyx/libnxaudio.a` before nxlibc:

```make
$(LD) $(NXLIBC_LDFLAGS) -o app $(NXLIBC_CRT0) app.o nxaudio/build/neolyx/libnxaudio.a $(NXLIBC_LIB)
```

## Testing

Host tests are in `tests/host/`; each file's header has its build command
(AddressSanitizer and UndefinedBehaviorSanitizer). Fixtures and the
expected checksums are in `tests/host/data/nxaudio/` (285 KB), so the tests
need no ffmpeg. `make_fixtures.sh` there regenerates them with ffmpeg, which
is used only to make files and as the reference decoder.

| Test | Checks | What it covers |
| :-- | :-- | :-- |
| `nxaudio_flac_test` | 754 | FLAC and PCM fixtures against ffmpeg's samples and MD5, three reader kinds, seeks, streams written by the test, bit errors, truncation |
| `nxaudio_mp3_test` | 527 | 18 MP3 fixtures against ffmpeg, delay and padding, seeks, frame-level API, recovery after a damaged frame, refused formats |
| `nxaudio_mixer_test` | 4482 | Resampler quality, gain, pan law, ramps, queue voices, limiter, loop, pitch, Doppler, output backends and the handle API |
| `nxaudio_video_sink_test` | 1958 | NXVideo's player plays `tests/host/data/nxvideo/avi_mjpeg_pcm.avi` through the sink into a WAV file on a simulated clock: samples, A/V offset (within 5 ms), pause, seek, end |
| `nxaudio_hostile_test` | 10027 | Every truncation of 9 files and thousands of random changes, 30000 damaged MP3 frames: no crash, no leak, no hang, no value outside float range, allocations at most 8.5 MiB. About 15 s, 1 min with sanitizers |
