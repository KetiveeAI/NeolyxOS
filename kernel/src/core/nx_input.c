/*
 * NeolyxOS input syscalls: input.poll (123) and input.register (124)
 *
 * input.poll drains the kernel's global keyboard and mouse queues. The
 * desktop is the reader; it routes events to windows itself. Both calls are
 * for system processes only, checked before the queues are touched, so an app
 * can neither read what the user types nor make the desktop miss an event.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "core/desktop_supervisor.h"
#include "core/nx_display.h"
#include "core/process.h"
#include "core/syscall.h"

extern void serial_puts(const char *s);
extern void serial_putc(char c);
extern uint64_t pit_get_ticks(void);

static void input_dec(uint64_t v) {
    char buf[21];
    int i = 20;
    buf[i] = '\0';
    if (v == 0) { serial_putc('0'); return; }
    while (v > 0 && i > 0) { buf[--i] = (char)('0' + (v % 10)); v /= 10; }
    serial_puts(&buf[i]);
}

/* External input functions from keyboard/mouse drivers */
extern int keyboard_get_event(uint8_t *scancode, uint8_t *ascii, uint8_t *pressed);
extern int mouse_get_event(int16_t *dx, int16_t *dy, int8_t *dz, uint8_t *buttons);

int64_t sys_input_poll_impl(uint64_t events_ptr, uint64_t max_events, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    if (nx_display_require_system(SYS_INPUT_POLL) != 0) return -EPERM;
    desktop_supervisor_input_asked(process_current());

    if (max_events == 0) return 0;

    if (syscall_validate_ptr((void *)events_ptr, max_events * sizeof(input_event_t), 1) != 0) {
        return -EFAULT;
    }

    input_event_t *events = (input_event_t *)events_ptr;
    int count = 0;

    /* Poll keyboard events */
    uint8_t scancode, ascii, pressed;
    while (count < (int)max_events && keyboard_get_event(&scancode, &ascii, &pressed) == 0) {
        events[count].type = INPUT_TYPE_KEYBOARD;
        events[count].timestamp = (uint32_t)pit_get_ticks();
        events[count].keyboard.scancode = scancode;
        events[count].keyboard.ascii = ascii;
        events[count].keyboard.pressed = pressed;
        events[count].keyboard.modifiers = 0;  /* TODO: Get modifier state */
        count++;
    }

    /* NOTE: Debug tracing disabled - was causing timing issues
    static uint32_t poll_trace_counter = 0;
    poll_trace_counter++;
    if (poll_trace_counter % 100 == 1) {
        extern void mouse_debug_status(void);
        mouse_debug_status();
    }
    */

    /* Poll mouse events - EMIT UNCONDITIONALLY (never drop!) */
    /* This is critical: Apple/Linux always emit events from hardware */
    /* Userspace decides what "movement" means, not the kernel */
    int16_t dx, dy;
    int8_t dz;
    uint8_t buttons;
    while (count < (int)max_events && mouse_get_event(&dx, &dy, &dz, &buttons) == 0) {
        /* Always emit mouse event - even if dx=dy=0 */
        events[count].type = INPUT_TYPE_MOUSE_MOVE;
        events[count].timestamp = (uint32_t)pit_get_ticks();
        events[count].mouse.dx = dx;
        events[count].mouse.dy = dy;
        events[count].mouse.buttons = buttons;
        events[count].mouse.wheel = dz;
        events[count].mouse._pad[0] = 0;
        events[count].mouse._pad[1] = 0;
        count++;
    }

    return count;
}

int64_t sys_input_register_impl(uint64_t types, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (nx_display_require_system(SYS_INPUT_REGISTER) != 0) return -EPERM;

    /* TODO: Register process for specific input types */

    serial_puts("[SYSCALL] input_register: types=");
    input_dec(types);
    serial_puts("\n");

    return 0;
}
