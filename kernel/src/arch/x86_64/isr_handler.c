/*
 * NeolyxOS Interrupt Handler Dispatch
 * 
 * Main C handler called from assembly ISR stubs.
 * Routes interrupts to appropriate handlers.
 * 
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "arch/x86_64/idt.h"
#include "arch/x86_64/page_entry.h"
#include "drivers/pit.h"
#include "drivers/keyboard.h"
#include "video/bootlog.h"
#include "core/process.h"

/* ============ External Dependencies ============ */

extern void serial_puts(const char *s);
extern void serial_putc(char c);
extern void pic_send_eoi(uint8_t irq);
extern void nxmouse_irq_handler(void *frame);

/* ============ Register State ============ */

/* Pushed by assembly stub - ORDER MUST MATCH isr.S push/pop sequence!
 * First pushed register is at HIGHEST offset from RSP.
 * Assembly pushes: rax, rbx, rcx, rdx, rsi, rdi, rbp, r8-r15, ds, es
 * So in struct: es (at RSP), ds, r15, r14...r8, rbp, rdi, rsi, rdx, rcx, rbx, rax
 */
typedef struct {
    /* Segment registers (pushed last, at RSP) */
    uint64_t es;
    uint64_t ds;
    /* General purpose (pushed in reverse order) */
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    /* ISR stub values */
    uint64_t int_no;        /* Interrupt number */
    uint64_t err_code;      /* Error code (or 0) */
    /* CPU-pushed interrupt frame */
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
} __attribute__((packed)) registers_t;

/* ============ Exception Names ============ */

static const char *exception_names[] = {
    "Division Error",
    "Debug",
    "NMI",
    "Breakpoint",
    "Overflow",
    "Bound Range",
    "Invalid Opcode",
    "Device Not Available",
    "Double Fault",
    "Coprocessor Overrun",
    "Invalid TSS",
    "Segment Not Present",
    "Stack Fault",
    "General Protection Fault",
    "Page Fault",
    "Reserved",
    "x87 FP Exception",
    "Alignment Check",
    "Machine Check",
    "SIMD FP Exception"
};

/* ============ Helper ============ */

static void serial_hex64(uint64_t val) {
    const char hex[] = "0123456789ABCDEF";
    serial_puts("0x");
    for (int i = 60; i >= 0; i -= 4) {
        serial_putc(hex[(val >> i) & 0xF]);
    }
}

static void serial_dec(uint64_t val) {
    char buf[21];
    int i = 20;
    buf[i--] = '\0';
    if (val == 0) { serial_putc('0'); return; }
    while (val > 0 && i >= 0) {
        buf[i--] = '0' + (val % 10);
        val /= 10;
    }
    serial_puts(&buf[i + 1]);
}

/* ============ Crash Report ============ */

/* Nonzero while an exception report is being printed. A second exception
 * in that window (for example a bad pointer met by the stack walk) prints
 * one line and halts instead of recursing. */
static volatile int crash_report_depth = 0;

static void report_reg(const char *label, uint64_t val) {
    serial_puts(label);
    serial_hex64(val);
}

/* General registers, segments and control registers of the faulting context */
static void crash_print_registers(const registers_t *regs) {
    uint64_t cr0, cr2, cr3, cr4;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));

    serial_puts("\nRegisters:\n");
    report_reg("  RAX=", regs->rax); report_reg("  RBX=", regs->rbx); serial_puts("\n");
    report_reg("  RCX=", regs->rcx); report_reg("  RDX=", regs->rdx); serial_puts("\n");
    report_reg("  RSI=", regs->rsi); report_reg("  RDI=", regs->rdi); serial_puts("\n");
    report_reg("  RBP=", regs->rbp); report_reg("  R8 =", regs->r8);  serial_puts("\n");
    report_reg("  R9 =", regs->r9);  report_reg("  R10=", regs->r10); serial_puts("\n");
    report_reg("  R11=", regs->r11); report_reg("  R12=", regs->r12); serial_puts("\n");
    report_reg("  R13=", regs->r13); report_reg("  R14=", regs->r14); serial_puts("\n");
    report_reg("  R15=", regs->r15); serial_puts("\n");
    report_reg("  SS =", regs->ss & 0xFFFF); report_reg("  DS =", regs->ds & 0xFFFF);
    serial_puts("\n");
    report_reg("  ES =", regs->es & 0xFFFF); serial_puts("\n");
    report_reg("  CR0=", cr0); report_reg("  CR2=", cr2); serial_puts("\n");
    report_reg("  CR3=", cr3); report_reg("  CR4=", cr4); serial_puts("\n");
}

/* Vectors 10-13 carry a selector error code when it is not zero */
static void crash_print_selector_error(uint64_t int_no, uint64_t err) {
    if (int_no < 10 || int_no > 13 || err == 0) return;
    serial_puts("Selector error: index ");
    serial_dec((err >> 3) & 0x1FFF);
    serial_puts((err & 2) ? " in the IDT" : ((err & 4) ? " in the LDT" : " in the GDT"));
    if (err & 1) serial_puts(", caused by an external event");
    serial_puts("\n");
}

/* CPU vendor string and the process that was running */
static void crash_print_context(void) {
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    char vendor[13];
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0), "c"(0));
    (void)eax;
    for (int i = 0; i < 4; i++) {
        vendor[i]     = (char)((ebx >> (8 * i)) & 0xFF);
        vendor[4 + i] = (char)((edx >> (8 * i)) & 0xFF);
        vendor[8 + i] = (char)((ecx >> (8 * i)) & 0xFF);
    }
    vendor[12] = '\0';
    serial_puts("CPU vendor: ");
    serial_puts(vendor);
    serial_puts("\n");

    process_t *p = process_current();
    serial_puts("Process: ");
    if (p) {
        char name[PROCESS_NAME_MAX];
        int n = 0;
        while (n < PROCESS_NAME_MAX - 1 && p->name[n]) { name[n] = p->name[n]; n++; }
        name[n] = '\0';
        serial_puts("PID ");
        serial_dec(p->pid);
        serial_puts(" '");
        serial_puts(name);
        serial_puts("'\n");
    } else {
        serial_puts("none (boot context)\n");
    }
}

/*
 * Return addresses of the interrupted kernel code, newest first, by
 * following the saved frame pointers (the kernel is built with
 * -fno-omit-frame-pointer). Only memory between the interrupted RSP and
 * the end of that stack is read: the running process's kernel stack when
 * RSP lies in it, otherwise the rest of RSP's page. A frame pointer
 * outside that range, misaligned or not moving up ends the walk. So does an
 * address that is not mapped: after a stack overflow RSP itself can point
 * to one, and reading it would end the report with a second exception.
 */
#define CRASH_TRACE_MAX_FRAMES 24

/* May the report read the 8 aligned bytes at @addr? */
static int crash_can_read(uint64_t addr) {
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    return nx_pte_is_mapped(cr3 & NX_PTE_ADDR_MASK, addr);
}

static void crash_print_backtrace(const registers_t *regs) {
    uint64_t lo = regs->rsp;
    uint64_t hi = (lo & ~0xFFFULL) + 0x1000ULL;
    process_t *p = process_current();
    if (p && p->kernel_stack && p->kernel_stack_top > p->kernel_stack &&
        lo >= p->kernel_stack && lo < p->kernel_stack_top) {
        hi = p->kernel_stack_top;
    }

    serial_puts("\nStack trace (resolve with scripts/symbolize.sh):\n");
    report_reg("  #0  ", regs->rip);
    serial_puts("\n");

    uint64_t fp = regs->rbp;
    for (int depth = 1; depth <= CRASH_TRACE_MAX_FRAMES; depth++) {
        if ((fp & 7) != 0 || fp < lo || fp > hi - 16 || hi < 16) break;
        if (!crash_can_read(fp) || !crash_can_read(fp + 8)) break;
        const uint64_t *frame = (const uint64_t *)fp;
        uint64_t next = frame[0];
        uint64_t ret = frame[1];
        if (ret == 0) break;
        serial_puts("  #");
        serial_dec((uint64_t)depth);
        serial_puts(depth < 10 ? "  " : " ");
        serial_hex64(ret);
        serial_puts("\n");
        if (next <= fp) break;
        fp = next;
    }

    serial_puts("Stack at RSP:\n");
    for (int i = 0; i < 8; i++) {
        uint64_t addr = lo + (uint64_t)i * 8;
        if ((lo & 7) != 0 || addr > hi - 8) break;
        report_reg("  ", addr);
        if (!crash_can_read(addr)) {
            serial_puts(": not mapped\n");
            break;
        }
        report_reg(": ", *(const uint64_t *)addr);
        serial_puts("\n");
    }
}

/* ============ Main Interrupt Handler ============ */

/* Forward declaration */
extern void fault_route(uint64_t vector, uint64_t error_code, uint64_t rip, uint64_t cs);

extern void e1000_irq_handler(void);

void isr_handler(registers_t *regs) {
    uint64_t int_no = regs->int_no;
    
    /* Exception (0-31) */
    if (int_no < 32) {
        /* Determine origin: userspace (CS & 3) or kernel */
        int from_userspace = (regs->cs & 3) == 3;
        
        /* An exception raised while a report is being printed: say so in
         * as few steps as possible and stop. */
        if (crash_report_depth > 0) {
            serial_puts("\n*** EXCEPTION WHILE REPORTING AN EXCEPTION: vector ");
            serial_dec(int_no);
            report_reg(", RIP ", regs->rip);
            report_reg(", error code ", regs->err_code);
            serial_puts(" - SYSTEM HALTED ***\n");
            while (1) {
                __asm__ volatile("cli; hlt");
            }
        }
        crash_report_depth = 1;
        
        serial_puts("\n╔══════════════════════════════════════════════════════════╗\n");
        if (from_userspace) {
            serial_puts("║           USERSPACE EXCEPTION CAUGHT                     ║\n");
        } else {
            serial_puts("║             KERNEL EXCEPTION CAUGHT                      ║\n");
        }
        serial_puts("╚══════════════════════════════════════════════════════════╝\n\n");
        
        serial_puts("Exception: ");
        if (int_no < 20) {
            serial_puts(exception_names[int_no]);
        } else {
            serial_puts("Unknown");
        }
        serial_puts("\n");
        
        serial_puts("Vector: ");
        serial_dec(int_no);
        serial_puts("  Origin: ");
        serial_puts(from_userspace ? "USERSPACE (Ring 3)" : "KERNEL (Ring 0)");
        serial_puts("\n\n");
        
        serial_puts("Error Code: ");
        serial_hex64(regs->err_code);
        serial_puts("\n");
        
        serial_puts("RIP: ");
        serial_hex64(regs->rip);
        serial_puts("\n");
        
        serial_puts("CS:  ");
        serial_hex64(regs->cs);
        serial_puts("\n");
        
        serial_puts("RFLAGS: ");
        serial_hex64(regs->rflags);
        serial_puts("\n");
        
        serial_puts("RSP: ");
        serial_hex64(regs->rsp);
        serial_puts("\n");
        
        /* Page fault: show CR2 and fault details */
        if (int_no == 14) {
            uint64_t cr2, cr4;
            __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
            __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
            
            serial_puts("CR2 (fault addr): ");
            serial_hex64(cr2);
            serial_puts("\n");
            
            serial_puts("CR4: ");
            serial_hex64(cr4);
            serial_puts("\n");
            
            /* Check SMEP and SMAP bits */
            serial_puts("SMEP (bit 20): ");
            serial_puts((cr4 & (1ULL << 20)) ? "ENABLED" : "disabled");
            serial_puts("  SMAP (bit 21): ");
            serial_puts((cr4 & (1ULL << 21)) ? "ENABLED" : "disabled");
            serial_puts("\n");
            
            /* Decode error code bits */
            serial_puts("PF Error bits: ");
            serial_puts((regs->err_code & 1) ? "P=1(protection) " : "P=0(not-present) ");
            serial_puts((regs->err_code & 2) ? "W/R=1(WRITE) " : "W/R=0(READ) ");
            serial_puts((regs->err_code & 4) ? "U/S=1(USER) " : "U/S=0(SUPER) ");
            serial_puts((regs->err_code & 8) ? "RSVD=1(RESERVED!) " : "");
            serial_puts((regs->err_code & 16) ? "I/D=1(IFETCH)" : "");
            serial_puts("\n");
            
            /* Check page alignment */
            serial_puts("Page aligned: ");
            serial_puts((cr2 & 0xFFF) == 0 ? "YES" : "NO (offset=");
            if ((cr2 & 0xFFF) != 0) {
                serial_hex64(cr2 & 0xFFF);
                serial_puts(")");
            }
            serial_puts("\n");
        }
        
        crash_print_selector_error(int_no, regs->err_code);
        crash_print_context();
        crash_print_registers(regs);
        if (!from_userspace) {
            crash_print_backtrace(regs);
        }
        
        /* Route to fault handler for userspace crashes */
        if (from_userspace) {
            crash_report_depth = 0;
            serial_puts("\n[FAULT_ROUTER] Routing userspace exception...\n");
            fault_route(int_no, regs->err_code, regs->rip, regs->cs);
            /* Returning would re-run the faulting instruction forever:
             * terminate the process and run something else instead. */
            extern void process_exit_on_fault(uint64_t vector) __attribute__((noreturn));
            process_exit_on_fault(int_no);
        }
        
        /* Kernel-space exception — unrecoverable, halt. */
        serial_puts("\n*** KERNEL EXCEPTION — SYSTEM HALTED ***\n");
        serial_puts("Press RESET to restart.\n");
        /* Show the last log lines on screen: most machines have no serial port */
        bootlog_show_crash("KERNEL EXCEPTION - SYSTEM HALTED");
        while (1) {
            __asm__ volatile("cli; hlt");
        }
    }
    
    /* Hardware IRQs (32-47) */
    if (int_no >= 32 && int_no < 48) {
        uint8_t irq = int_no - 32;
        
        switch (irq) {
            case 0:  /* Timer */
                pit_tick();
                /* EOI before scheduling: the switch may not come back here
                 * until much later, and the PIC must keep delivering ticks */
                pic_send_eoi(0);
                {
                    extern void scheduler_tick_irq(int from_user);
                    scheduler_tick_irq((regs->cs & 3) == 3);
                }
                return;
                
            case 1:  /* Keyboard */
                keyboard_irq();
                break;
                
            case 11: /* Network (e1000 on QEMU) */
                e1000_irq_handler();
                break;
                
            case 12: /* Mouse */
                nxmouse_irq_handler((void*)regs);
                break;
                
            default:
                break;
        }
        
        /* EOI sent exactly once by dispatcher (never by drivers) */
        pic_send_eoi(irq);
    }
}
