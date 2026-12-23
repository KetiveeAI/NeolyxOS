/*
 * NeolyxOS virtio-gpu driver (NXGPU phase G3)
 *
 * On by default since G3.4; off when the loader reports
 * \EFI\BOOT\novirtiogpu.flg (boot flag NEOLYX_BOOT_FLAG_NO_VIRTIO_GPU).
 * When on, the probe finds the virtio-gpu PCI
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
#define VIRTIO_GPU_PROBE_DISABLED   1   /* novirtiogpu.flg: nothing touched */
#define VIRTIO_GPU_PROBE_NO_DEVICE  2   /* on, but no virtio-gpu device */
/* negative: probe or setup failed (logged); the device was reset, GOP stays */

/**
 * virtio_gpu_set_enabled - Record whether virtio-gpu may be used (default
 * 1; 0 when the loader reports novirtiogpu.flg). Called from
 * boot_apply_loader_flags, before the drivers start.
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

/* ============ Hardware cursor (G3.3) ============ */

/** virtio_gpu_cursor_active - 1 while a cursor picture is defined on the
 * active virtio display (0 after a fallback). */
int virtio_gpu_cursor_active(void);

/**
 * virtio_gpu_cursor_define - Make @img the hardware cursor.
 * @img:    CURSOR_HW_DIM x CURSOR_HW_DIM straight-alpha 0xAARRGGBB words
 *          (core/cursor_image.h); copied, so it may be reused at once
 * @hot_x, @hot_y: hot spot inside the picture (below CURSOR_HW_DIM)
 * @x, @y:  pointer position (clamped to the screen)
 * @visible: show it now (1) or keep it hidden (0)
 *
 * Needs the display to be active (the first call creates the 64 x 64 cursor
 * resource and its backing). Copies the picture, TRANSFER_TO_HOST_2D on the
 * control queue, then UPDATE_CURSOR on the cursor queue, each awaited with
 * the 100 ms bound. Returns VIRTIO_OK, VIRTIO_E_INVAL (not active, bad
 * argument; nothing sent), VIRTIO_E_NOMEM (no pages for the cursor: the
 * display stays and every later call answers the same), or another
 * negative code after a device failure: then the display has fallen back
 * to the GOP framebuffer, as for a failed flush.
 */
int virtio_gpu_cursor_define(const uint32_t *img, uint32_t hot_x, uint32_t hot_y,
                             int32_t x, int32_t y, int visible);

/**
 * virtio_gpu_cursor_move - Move, show or hide the defined cursor.
 * Sends UPDATE_CURSOR when @visible changed, MOVE_CURSOR when only the
 * (clamped) position changed, and nothing when neither did. Returns
 * VIRTIO_OK, VIRTIO_E_INVAL when no cursor is defined, or a negative code
 * after a device failure (fallen back, as above).
 */
int virtio_gpu_cursor_move(int32_t x, int32_t y, int visible);

#endif /* NEOLYX_VIRTIO_GPU_H */
