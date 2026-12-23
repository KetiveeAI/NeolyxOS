/*
 * NeolyxOS Desktop - Userspace Entry Point
 * 
 * This is the main entry point for the desktop environment.
 * Runs in userspace, communicates with kernel via syscalls.
 * 
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdint.h>
#include "../include/nxsyscall.h"
#include "../include/desktop_shell.h"
#include "../include/rescue.h"

/* Main entry point - called from _start
 * The kernel enters here via iretq with a 16-byte aligned RSP and no return
 * address pushed, so the SysV ABI entry alignment (RSP % 16 == 8) does not hold.
 * force_align_arg_pointer realigns the stack so SSE spills (movaps) are safe. */
__attribute__((force_align_arg_pointer))
void _start(long argc, char **argv) {
    nx_debug_print("[DESKTOP_MAIN] Starting...\n");
    rescue_set_args(argc, argv);        /* "--rescue": NeolyxOS Rescue */
    
    /* Framebuffer initialization verified - get FB info for desktop_init */
    fb_info_t fb;
    if (nx_fb_info(&fb) != 0 || fb.base_addr == 0) {
        nx_debug_print("[DESKTOP_MAIN] Failed to get FB info\n");
        while (1) { __asm__ volatile("pause"); }
    }
    
    /* Initialize desktop with 0 params = use syscall to get FB */
    nx_debug_print("[DESKTOP_MAIN] Calling desktop_init...\n");
    if (desktop_init(0, 0, 0, 0) < 0) {
        nx_debug_print("[DESKTOP_MAIN] desktop_init FAILED\n");
        /* Failed - halt */
        while (1) {
            __asm__ volatile("pause");  /* Ring 3 safe */
        }
    }
    nx_debug_print("[DESKTOP_MAIN] desktop_init returned OK\n");
    nx_debug_print("[DESKTOP_MAIN] Calling desktop_run...\n");
    
    /* Run desktop event loop - this polls mouse/keyboard input */
    desktop_run();
    
    /* If we get here, desktop exited - shutdown */
    nx_exit(0);
    
    /* Should never reach here */
    while (1) {
        __asm__ volatile("pause");  /* Ring 3 safe */
    }
}
