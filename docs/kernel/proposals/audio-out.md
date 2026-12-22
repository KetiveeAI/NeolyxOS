# [ABI] Proposal: kernel PCM output (`audio.*`)

Status: **proposal, needs owner sign-off. Nothing here is implemented, and
no syscall number or ABI flag in it is registered.** No kernel file was
changed to write it.
Stream: none yet (numbers 176-255 are unallocated; S10 allocates them).
Audited against `main` at 1381f85 (2026-12-22).

## Why

NeolyxOS cannot make a sound. The userspace side is now ready:

- `nxaudio/` decodes WAV, AIFF, FLAC and MP3, mixes and resamples, and has
  an output interface with `null` and `wavfile` backends. Its `neolyx`
  backend returns `NXAUDIO_ERROR_NOT_AVAILABLE`, because there is nothing to
  call (`nxaudio/src/out/output.c`).
- `nxvideo/` plays films against an audio sink and uses it as the clock.
  `nxaudio/src/sink/video_sink.c` is that sink. It is tested on the host
  only.

What is missing is a way for a user process to hand PCM to a sound device.
No syscall does that today. `SYS_NXGAME_AUDIO` (117) only records that a
game session holds "exclusive audio"; it moves no samples.

## What exists today (checked in the code)

Three sets of kernel audio code exist. None of them plays a sample.

| What | Where | State |
| --- | --- | --- |
| "kdrv" driver | `kernel/src/drivers/audio/nxaudio_kdrv.c` (585 lines), started from `kernel/src/drivers/drivers.c:277` | Finds devices and resets HDA controllers. No playback. Details below. |
| Boot-sound driver | `kernel/src/drivers/nxaudio.c` (500 lines), started from `kernel/src/core/boot.c:162` | Second driver for the same HDA controller. `nxaudio_play()` copies into a buffer and returns (`nxaudio.c:384-385`: "TODO ... For now, playback is simulated"). |
| Older drivers | `kernel/src/audio/` (`hda_driver.c`, `ac97_driver.c`, `audio.c`, `device.c`, 1433 lines) | Not in `kernel/Makefile`. Dead code. |
| Capability names | `NXCAP_AUDIO_PLAYBACK`, `NXCAP_AUDIO_RECORD` in `kernel/include/core/nxpt.h:37-38` | Only parsed and printed (`kernel/src/core/nxpt.c:88-89, 107-108`). No audio code checks them. |
| Spatial code | `kernel/src/drivers/audio/nxaudio_spatial.c` (450 lines) | DSP in the kernel with no caller that reaches hardware. |

What is wrong in `nxaudio_kdrv.c`, by line:

| Line | Problem |
| --- | --- |
| 224 | `TODO: Setup CORB/RIRB`. Without the command rings no codec can be found or configured, so no HDA output path can be enabled. |
| 222 | Turns on controller interrupts. No handler is registered: `idt_register_handler` is declared at line 40 and never called, so `nxaudio_irq_handler` (538) never runs. |
| 247-253 | Uses BAR0 as a pointer. The upper half of a 64-bit BAR is ignored and nothing maps the region; it works only if that physical range happens to be identity mapped. |
| 303-319 | AC97 is "found" by PCI id, but no I/O BAR is read and no register is touched. The device entry has `regs == NULL`. |
| 414-432 | Ring, DMA buffer and BDL come from `kmalloc`. |
| 443 | The BDL gets the kernel virtual address of the buffer. The controller needs a physical address, and the memory must be physically contiguous per entry. |
| 409-452 | The stream never gets a stream descriptor (`sd_regs`, `stream_index` stay 0); format, CBL, LVI and BDL address registers are never written. |
| 465, 482 | `stream_start` and `stream_stop` set a flag only (`TODO: Start HDA stream descriptor`). |
| 147-149 | `delay_us` is an uncalibrated loop. Reset timing depends on CPU speed. |
| 514 | The hardware position is `ring->read_pos`, which nothing advances. |
| 517-534 | `wait_period` spins in that delay loop instead of sleeping. |
| 550-552, 555 | The handler would flag an underrun on every period (read and write positions are always equal) and does not clear the interrupt status. |
| 71-79 of `nxaudio_kdrv.h` | The ring struct (64 KiB data plus positions) is described as shared with a server, but no syscall maps it and no user process can reach it. |

Two more things to fix when this area is touched:

- Both `nxaudio_init` (`boot.c:162`) and `nxaudio_kdrv_init`
  (`drivers.c:277`) reset the same controller. One driver must own a device.
- `nxaudio_play_boot_sound` prints "Boot chime played" (`nxaudio.c:473`,
  called from `boot.c:316`) although nothing was played. A log line that
  says something happened when it did not is a defect on its own.

`services/nxaudio-server/` is a skeleton with a CMake build and a systemd
unit file. Its device, ring and IPC parts are TODO comments
(`nxaudio_server.c:114-116, 264, 282`: "Connect to kernel driver via
/dev/nxaudio"), nothing builds it, and it is not part of this proposal.

## Design in one paragraph

The kernel owns the device and exposes **one PCM playback stream per
device** in one fixed format. A process opens it, writes interleaved 16-bit
frames with `audio.write`, and waits for room with the existing `obj.wait`.
The period interrupt copies from a kernel ring into the DMA buffer and
plays silence when the ring is empty. The kernel does not mix, resample or
convert. A userspace server, `nx.audio`, holds the stream and mixes all
clients with `libnxaudio`; apps reach it through a kernel port and shared
memory, both of which exist (syscalls 141-152).

## Mixing model: userspace server (recommended)

| | Kernel mixes | Userspace `nx.audio` server mixes (recommended) |
| --- | --- | --- |
| Code in the kernel | Resampler, mixer, limiter, per-client volume | A ring copy and a driver |
| Floating point in the kernel | Needed, or a fixed-point rewrite | None |
| A bug in the mixer | Kernel fault | One process restarts; sound stops, the system runs on |
| Per-app volume, mute, policy | New syscalls for each | Server protocol, no ABI change |
| Tested code that exists | None | `nxaudio/src/dsp/mixer.c` (host tests) |
| Latency | One period | One period plus one server block (about 10 ms more) |
| Works before the server exists | Yes | Yes: a single program can open the device directly |

Recommendation: the server. It keeps the kernel part small enough to
review, matches the project rule that policy and DSP live in userspace, and
uses the mixer that is already tested. The cost is about 10 ms of latency
and a context switch per period, which film and music playback do not
notice. The server needs no threads: it is one loop around `obj.wait` on
the stream handle, its port and its client channels.

The server and its client protocol are a separate, userspace-only proposal
(port name `nx.audio`, one shared-memory ring per client, NXBus for volume
and "now playing" events). They need no kernel change beyond this document.

## Proposed ABI

Numbers below are placeholders: `A` is the first number of a block of 8
that S10 would allocate from 176-255. Flag: **`NX_ABI_FLAG_AUDIO`**, one of
the free bits (0x1000 suggested; the threads proposal asks for 0x0800).

```c
/* kernel/include/core/syscall_table.def, inside the new audio block */
NX_SYSCALL(A+0, "audio.info",      sys_audio_info_impl,      3, PRIV_USER,   0)
NX_SYSCALL(A+1, "audio.open",      sys_audio_open_impl,      2, PRIV_USER,   NX_FLAG_AUDIT)
NX_SYSCALL(A+2, "audio.write",     sys_audio_write_impl,     4, PRIV_USER,   0)
NX_SYSCALL(A+3, "audio.ctl",       sys_audio_ctl_impl,       3, PRIV_USER,   0)
NX_SYSCALL(A+4, "audio.set_level", sys_audio_set_level_impl, 3, PRIV_SYSTEM, NX_FLAG_AUDIT)
/* A+5 .. A+7: reserved for capture and a mapped ring, not proposed here */
```

New code goes in a new file `kernel/src/core/nx_audio.c` (registry rule 4)
and a public header `kernel/include/core/nx_audio.h`.

### Types (`nx_audio.h`)

```c
#define NX_ABI_FLAG_AUDIO      0x1000u  /* audio.* is available */

#define NX_AUDIO_DEV_MAX       4        /* devices the kernel lists */
#define NX_AUDIO_NAME_MAX      32
#define NX_AUDIO_FMT_S16LE     1        /* the only format in version 1 */
#define NX_AUDIO_WRITE_MAX     16384u   /* frames per audio.write call */
#define NX_AUDIO_BUFFER_MS_MIN 20u
#define NX_AUDIO_BUFFER_MS_MAX 500u

#define NX_AUDIO_DEV_OUTPUT    0x1u     /* can play */
#define NX_AUDIO_DEV_DEFAULT   0x2u
#define NX_AUDIO_DEV_BUSY      0x4u     /* a process has it open */

typedef struct {
    uint32_t size;           /* sizeof(nx_audio_dev_info_t), set by caller */
    uint32_t index;
    uint32_t flags;          /* NX_AUDIO_DEV_* */
    uint32_t format;         /* NX_AUDIO_FMT_S16LE */
    uint32_t rate;           /* frames per second, 48000 in version 1 */
    uint32_t channels;       /* 2 in version 1 */
    uint32_t period_frames;  /* frames per interrupt, 480 (10 ms) */
    uint32_t level;          /* 0 .. 65535 */
    uint32_t muted;          /* 0 or 1 */
    uint32_t hw_type;        /* 1 AC97, 2 HDA, 3 virtio-snd */
    char     name[NX_AUDIO_NAME_MAX];   /* NUL terminated */
} nx_audio_dev_info_t;       /* 72 bytes */

typedef struct {
    uint32_t size;           /* sizeof(nx_audio_open_t) */
    uint32_t device;         /* index, or 0xFFFFFFFF for the default */
    uint32_t format;         /* must equal the device's format */
    uint32_t rate;           /* must equal the device's rate */
    uint32_t channels;       /* must equal the device's channels */
    uint32_t buffer_ms;      /* 20 .. 500: size of the kernel ring */
    uint32_t flags;          /* 0; any other bit is -EINVAL */
    uint32_t reserved;       /* 0 */
} nx_audio_open_t;           /* 32 bytes */

typedef struct {
    uint64_t frames_written; /* accepted by audio.write since open */
    uint64_t frames_played;  /* handed to the device since open */
    uint64_t time_ns;        /* monotonic time of the last period interrupt */
    uint32_t queued_frames;  /* in the kernel ring now */
    uint32_t free_frames;    /* room in the kernel ring now */
    uint32_t underruns;      /* periods that played silence while started */
    uint32_t state;          /* 0 stopped, 1 started, 2 draining */
} nx_audio_pos_t;            /* 40 bytes */

#define NX_AUDIO_CTL_START     1   /* arg unused */
#define NX_AUDIO_CTL_STOP      2   /* stop now, drop queued frames */
#define NX_AUDIO_CTL_DRAIN     3   /* play what is queued, then stop */
#define NX_AUDIO_CTL_GET_POS   4   /* arg: nx_audio_pos_t * */

#define NX_AUDIO_NONBLOCK      0x1u  /* audio.write: do not wait for room */
```

Every struct has a size assert in the header. All fields are fixed width
and there is no padding.

### Calls

```c
int64_t audio.info(uint32_t index, nx_audio_dev_info_t *out, uint64_t out_size);
int64_t audio.open(const nx_audio_open_t *req, uint32_t *handle_out);
int64_t audio.write(uint32_t handle, const void *frames, uint32_t count, uint32_t flags);
int64_t audio.ctl(uint32_t handle, uint32_t op, void *arg);
int64_t audio.set_level(uint32_t device, uint32_t level, uint32_t mute);
```

- **`audio.info`** fills `out` for device `index` and returns the number of
  devices. `index` equal to the device count (or `out == NULL`) only
  returns the count.
- **`audio.open`** gives the caller the device's playback stream and writes
  a handle (the handle table of syscalls 140-149; closed with
  `handle.close`). The format, rate and channels must match what
  `audio.info` reported: the kernel does not convert. The stream starts
  stopped.
- **`audio.write`** copies `count` frames into the kernel ring and returns
  the number accepted. Without `NX_AUDIO_NONBLOCK` it sleeps until all of
  them fit or the stream is closed. With it, it returns what fits now, or
  `-EAGAIN` if nothing fits. The kernel copies with the user-pointer checks
  every other syscall uses (`syscall_validate_ptr`), outside the interrupt
  handler.
- **`audio.ctl`** starts, stops, drains or reads the position. The position
  is what NXVideo needs for its clock: `frames_played` and `time_ns` are
  written by the period interrupt and read back in one consistent copy.
- **Waiting.** The stream handle works with `obj.wait` (147):
  `NX_SIGNAL_WRITABLE` is set while `free_frames >= period_frames`. A
  single-threaded player waits on the stream and its window channel
  together. No new wait call is needed.
- **`audio.set_level`** sets the device level (0 to 65535, mapped to the
  codec's range) and mute. System processes only: Settings and the
  `nx.audio` server. Per-app volume is done by the server in software.

### Errors (existing codes only)

| Code | When |
| --- | --- |
| `-EINVAL` | Bad struct size, unknown flag or op, `count` of 0 or above `NX_AUDIO_WRITE_MAX`, `buffer_ms` out of range, a format, rate or channel count the device does not use, `level` above 65535 |
| `-EFAULT` | A pointer is not valid user memory for its length. Nothing is written or played from it |
| `-ENODEV` | No such device, or no working output device |
| `-EBUSY` | The device is already open |
| `-EPERM` | The process may not play audio (see "Privilege"), or `audio.set_level` from a non-system process |
| `-EAGAIN` | `NX_AUDIO_NONBLOCK` and the ring is full |
| `-ENOMEM` | No memory for the ring |
| `-EBADF` (or the handle code `nx_ipc` already returns) | `handle` is not an audio stream of this process |

### Privilege and limits

- One open stream per device, system wide. With the server running, the
  server holds it and apps never call `audio.open`.
- At most `NX_AUDIO_DEV_MAX` streams per process, which follows from the
  rule above.
- The kernel ring is at most 500 ms: 96000 bytes at 48 kHz stereo 16 bit.
  It is kernel memory charged to nobody else; a process cannot make the
  kernel hold more than that per device.
- `audio.open` is audited. `audio.write` is not: it runs 100 times a second.
- Who may open: see owner decision 3. The proposal is to require the
  existing capability name `audio.playback` once the capability work in
  `docs/desktop/proposals/sys-capabilities.md` is enforced, and until then
  to allow system processes and the foreground session only.
- When the owning process exits or closes the handle, the kernel stops the
  stream, clears the ring and the DMA buffer, and frees the device. A
  crashed player cannot leave a buffer looping.
- An empty ring while started plays silence and counts an underrun. It is
  not an error and the stream keeps running.

### What the kernel does not do

No mixing, no resampling, no format conversion, no floating point, no file
formats, no spatial processing. `nxaudio_spatial.c` and the boot-chime
generator should leave the kernel when this lands; the boot sound becomes a
file played by the server.

## Kernel changes (outline, for review)

1. One driver interface inside the kernel (`audio_hw_ops`: probe, start,
   stop, set_level, position) with one implementation per device type.
   Remove the duplicate driver so a device has one owner.
2. DMA memory from the physical page allocator (contiguous, below 4 GiB for
   AC97), mapped once, with the physical address written to the BDL.
3. MMIO BARs mapped through the kernel's mapping call, 64-bit BARs read in
   full. AC97 uses its two I/O port BARs.
4. The period interrupt: acknowledge the device, copy one period from the
   ring to the next DMA period (or zero it), advance `frames_played`, stamp
   `time_ns`, wake writers and `obj.wait` waiters. No allocation and no
   logging in the handler.
5. A stream object type in the handle table so `handle.close`, `obj.wait`
   and process-exit cleanup work as they do for channels.
6. Serial log lines with the `[AUDIO]` prefix for probe, open, close,
   level changes and device errors.

## Device order for QEMU bring-up

| Order | Device | QEMU flags | Why in this position |
| --- | --- | --- | --- |
| 1 | AC97 (Intel 82801AA, PCI 8086:2415) | `-audiodev wav,id=snd0,path=audio.wav -device AC97,audiodev=snd0` | Smallest driver: two I/O port BARs, a 32-entry buffer list, fixed 48 kHz 16-bit stereo, no codec graph to walk. It proves the syscalls, the ring, the interrupt path and the server. Not found in current PCs. |
| 2 | Intel HDA | `-audiodev wav,id=snd0,path=audio.wav -device intel-hda -device hda-output,audiodev=snd0` | What real hardware has. Needs CORB/RIRB, codec enumeration and a pin/DAC path. Larger, and real codecs differ, so it comes after the generic part is proven. |
| 3 | virtio-snd | `-audiodev wav,id=snd0,path=audio.wav -device virtio-sound-pci,audiodev=snd0` | Clean paravirtual device and the kernel already has virtio PCI transport code for virtio-gpu. Needs QEMU 8.2 or newer and helps only in VMs, so it is last. |

The `wav` audiodev writes what the guest played to a file on the host. That
makes the test deterministic and needs no sound hardware on the build
machine.

`scripts/qemu_run.sh` has no audio device today (its device lines are
e1000, virtio-gpu and AHCI). Proposed, for the script's owner: an option
`--audio[=ac97|hda|virtio]` that adds the flags above with the WAV path in
the run's work directory and prints the path in the summary. Without the
option nothing changes.

## Test plan

1. **Host** (`tests/host/`): the ring and position arithmetic of
   `nx_audio.c`, built as plain C with a fake device: wrap, underrun count,
   drain, close while a writer waits, every argument error.
2. **Userland** `tests/userland/audiotest`: checks `abi.query` for the
   flag; `audio.info`; every error in the table above; opens the device and
   plays a 1 kHz tone for one second, then a tone from `libnxaudio`'s mixer
   through its `neolyx` backend; reads the position each period and checks
   that `frames_played` advances by `period_frames` and `time_ns` by 10 ms
   within a tolerance.
3. **QEMU, WAV capture**: a host script checks the captured file: 48 kHz
   stereo, the tone's frequency and level, no gap or repeat longer than one
   sample period inside the tone, silence after `DRAIN`.
4. **Underrun**: write half a second, then stop writing. The capture must
   show the sound followed by silence, `underruns` must rise, and the
   kernel must stay responsive.
5. **Exit while playing**: kill the player. The capture goes silent within
   one buffer, the device is free again (`audio.open` from a second program
   succeeds), and no memory is lost (`mem.stats` before and after).
6. **Two openers**: the second gets `-EBUSY`.
7. **Film**: `nxvideo`'s player with the NXAudio sink plays the AVI fixture
   in QEMU; the captured sound matches the host test's output and the
   picture times stay within one period of the sound.
8. **Real hardware** (HDA step only): one laptop and one desktop, listed by
   codec id in the test notes.

## Compatibility

New calls and a new flag only. No existing syscall, struct, boot step or
memory layout changes. Programs test `NX_ABI_FLAG_AUDIO`; on an older
kernel `libnxaudio`'s `neolyx` backend keeps returning
`NXAUDIO_ERROR_NOT_AVAILABLE`. `SYS_NXGAME_AUDIO` (117) is left as it is.

## Not in this proposal

Capture (microphone), more than one hardware stream per device, other
sample formats or rates, jack detection, HDMI and USB audio, Bluetooth
audio, power management of the codec, and the `nx.audio` server protocol.

## What I am asking the owner to decide

1. **Mixing model.** Userspace `nx.audio` server with one kernel stream per
   device, as recommended, or mixing in the kernel?
2. **Numbers and flag.** A block of 8 syscall numbers from 176-255 and flag
   0x1000 for `NX_ABI_FLAG_AUDIO`, allocated by S10?
3. **Who may open the device.** Until capabilities are enforced: system
   processes and the foreground session only, or any process (first one
   wins)?
4. **Copy call or mapped ring.** Version 1 uses `audio.write` (one copy per
   period, nothing shared with the kernel that a process could corrupt).
   A ring mapped into the process saves that copy and a syscall per period
   but puts a user-writable index in front of the interrupt path. Accept
   the copy for version 1 and keep A+5 to A+7 for a ring later?
5. **Fixed format.** 48 kHz, stereo, signed 16-bit for version 1, with all
   conversion in `libnxaudio`?
6. **Device order.** AC97, then HDA, then virtio-snd?
7. **Cleanup.** Remove `kernel/src/audio/` (not built), the duplicate
   boot-sound driver, `nxaudio_spatial.c` and the "Boot chime played" log
   line when the first driver lands? And remove `services/nxaudio-server/`
   (a skeleton nothing builds) now?
