/*
 * NeolyxOS virtio-gpu driver (NXGPU phase G3)
 *
 * Off unless the loader reports \EFI\BOOT\virtiogpu.flg (boot flag
 * NEOLYX_BOOT_FLAG_VIRTIO_GPU). When on, the probe finds the virtio-gpu PCI
 * device (1AF4:1050), negotiates VIRTIO_F_VERSION_1, sets up the control
 * and cursor queues and sends GET_DISPLAY_INFO (G3.1).
 *
 * G3.2: on the first fb.flip / fb.flip_rects (when the GOP framebuffer
 * globals and the kernel page tables are final) it creates one 2D resource
 * the size of the GOP framebuffer,
 * attaches a contiguous backing store, copies the current screen into it
 * and sets it as scanout 0. From then on fb.flip and fb.flip_rects copy into
 * the backing store (virtio_gpu_display_target) and push the changed area
 * to the host (virtio_gpu_display_flush). Any failure, at setup or on a
 * later flush, resets the device and the GOP framebuffer is the screen
 * again; after a failed flush the driver first copies the last frame from
 * the backing store to it.
 * See docs/desktop/proposals/virtio-gpu-display.md.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef NEOLYX_VIRTIO_GPU_H
#define NEOLYX_VIRTIO_GPU_H

#include <stdint.h>
#include "drivers/virtio_proto.h"

/* virtio_gpu_probe results */
#define VIRTIO_GPU_PROBE_OK         0   /* device ready; scanout set up on the first frame */
#define VIRTIO_GPU_PROBE_DISABLED   1   /* flag file absent: nothing touched */
#define VIRTIO_GPU_PROBE_NO_DEVICE  2   /* enabled, no virtio-gpu device */
/* negative: probe or setup failed (logged); the device was reset, GOP stays */

/**
 * virtio_gpu_set_enabled - Record whether the loader enabled virtio-gpu.
 * Called once from boot_apply_loader_flags, before the drivers start.
 */
void virtio_gpu_set_enabled(int on);

/**
 * virtio_gpu_probe - Probe the device and leave it ready (after the PCI
 * scan, with interrupts enabled); the scanout is set up on the first
 * fb.flip / fb.flip_rects.
 *
 * Does nothing at all, not even a PCI lookup, unless enabled. Refuses the
 * device when the wait clock cannot be calibrated. Any failure is logged
 * and the device reset; its pages are freed, or, if the reset itself fails,
 * kept allocated with bus mastering off. The boot continues on the GOP
 * framebuffer either way.
 */
int virtio_gpu_probe(void);

/** virtio_gpu_display_active - 1 while the virtio scanout is the screen. */
int virtio_gpu_display_active(void);

/**
 * virtio_gpu_display_target - Where frames go while the virtio display is
 * active: the backing store, the same width and height as the GOP
 * framebuffer, pitch width * 4. The first call after a successful probe
 * sets up the scanout (a failure there is logged, the device reset, and
 * NULL returned). Returns NULL (pitch untouched) when not active or
 * @pitch_out is NULL.
 */
uint8_t *virtio_gpu_display_target(uint32_t *pitch_out);

/**
 * virtio_gpu_display_flush - Push the changed area to the host
 * (TRANSFER_TO_HOST_2D then RESOURCE_FLUSH, each awaited, 100 ms bound).
 * @damage: area written into the target since the last flush; it must lie
 *          inside the screen (it is checked again before encoding)
 *
 * Returns VIRTIO_OK (also for an empty @damage), VIRTIO_E_INVAL when not
 * active, or a negative code after a failure: @damage outside the screen,
 * an error answer or a timeout. Then the driver has already copied the
 * last frame (the backing store) to the GOP framebuffer and reset the
 * device; the virtio display is off for the rest of the boot and the
 * caller has nothing left to do.
 */
int virtio_gpu_display_flush(const virtio_gpu_bbox_t *damage);

#endif /* NEOLYX_VIRTIO_GPU_H */
