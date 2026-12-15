#include "kernel.h"

void *memset(void *buf, char c, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    while (n--)
        *p++ = c;
    return buf;
}

// An SBI call is the RISC-V analog of a syscall, but from kernel (S-mode)
// to firmware (M-mode) instead of from userspace to the kernel: put the
// extension ID in a7, the function ID in a6, arguments in a0-a5, and
// execute `ecall`. Firmware handles it and returns with a0/a1 holding
// the result.
struct sbiret sbi_call(long arg0, long arg1, long arg2, long arg3, long arg4,
                        long arg5, long fid, long eid) {
    register long a0 __asm__("a0") = arg0;
    register long a1 __asm__("a1") = arg1;
    register long a2 __asm__("a2") = arg2;
    register long a3 __asm__("a3") = arg3;
    register long a4 __asm__("a4") = arg4;
    register long a5 __asm__("a5") = arg5;
    register long a6 __asm__("a6") = fid;
    register long a7 __asm__("a7") = eid;

    __asm__ __volatile__("ecall"
                          : "=r"(a0), "=r"(a1)
                          : "r"(a0), "r"(a1), "r"(a2), "r"(a3), "r"(a4), "r"(a5), "r"(a6), "r"(a7)
                          : "memory");

    return (struct sbiret){.error = a0, .value = a1};
}

// Legacy extension 0x01 ("Console Putchar"): writes one character to the
// debug console. There's no modern replacement extension we need yet, so
// this is the whole of our output story for now.
void putchar(char ch) {
    sbi_call(ch, 0, 0, 0, 0, 0, 0, 1);
}

// A small printf: %s, %d, %x, %%. This is more than the single-format
// demo it started as, since the upcoming trap handler wants %d (for
// scause) and %s (for messages) too -- not worth writing three ad-hoc
// print helpers instead of one small, real printf.
void printf(const char *fmt, ...) {
    va_list vararg;
    va_start(vararg, fmt);

    while (*fmt) {
        if (*fmt != '%') {
            putchar(*fmt);
            fmt++;
            continue;
        }

        fmt++;
        switch (*fmt) {
            case '\0':
                putchar('%');
                goto end;
            case '%':
                putchar('%');
                break;
            case 's': {
                const char *s = va_arg(vararg, const char *);
                while (*s)
                    putchar(*s++);
                break;
            }
            case 'd': {
                int value = va_arg(vararg, int);
                unsigned magnitude = (unsigned)value;
                if (value < 0) {
                    putchar('-');
                    // Not `(unsigned)(-value)`: negating INT_MIN is
                    // signed overflow, undefined behavior, since
                    // -INT_MIN doesn't fit in an int. 0u - (unsigned)value
                    // gets the same magnitude through unsigned
                    // arithmetic alone, which wraps modularly by
                    // definition rather than overflowing.
                    magnitude = 0u - (unsigned)value;
                }
                unsigned divisor = 1;
                while (magnitude / divisor > 9)
                    divisor *= 10;
                while (divisor > 0) {
                    putchar((char)('0' + magnitude / divisor));
                    magnitude %= divisor;
                    divisor /= 10;
                }
                break;
            }
            case 'x': {
                unsigned value = va_arg(vararg, unsigned);
                for (int i = 7; i >= 0; i--)
                    putchar("0123456789abcdef"[(value >> (i * 4)) & 0xf]);
                break;
            }
            default:
                // Every case above handles one specific character after
                // '%'; anything else (a typo'd format string, or a
                // conversion this printf just hasn't grown yet) used to
                // fall through the whole switch doing nothing at all --
                // not even consuming a vararg, just silently vanishing
                // from the output with no sign anything was wrong. No
                // call site in this kernel has ever hit this (grep -on
                // '%.' kernel.c confirms every printf call here only
                // ever uses %s/%d/%x/%%), the same "latent, never yet
                // triggered" shape as the va_arg type mismatch this
                // file's unknown-syscall panic itself used to have.
                // Printing the '%' and the character back out literally
                // -- the same thing the '\0' case above already does for
                // a bare trailing '%' -- makes a mistake like this show
                // up in the output instead of disappearing from it.
                putchar('%');
                putchar(*fmt);
                break;
        }
        fmt++;
    }
end:
    va_end(vararg);
}

// Halts forever -- the only sane response to a condition this kernel has
// no way to recover from (out of memory, no free thread slots, an
// unknown syscall, a trap this kernel doesn't know how to handle). Pulled
// out once four call sites had all written out the same loop by hand --
// the same shape of risk Step 24 already fixed once for kernel_entry/
// kernel_entry_from_user's register save/restore sequence, just for a
// halt loop instead of a register list this time. Each call site still
// prints its own message first (the one thing that actually differs
// between them); this is only ever what runs after.
__attribute__((noreturn)) void panic(void) {
    // Halting forever only actually holds if interrupts stay disabled
    // while it does. wfi below can still "wake" on a *pending* timer
    // interrupt even with sstatus.SIE clear (RISC-V's wfi wake
    // condition is based on sip & sie, not the global enable bit), but
    // a pending interrupt only actually *traps* -- into kernel_entry,
    // which calls handle_trap, which calls yield(), which can
    // reschedule a completely different thread, escaping this "halt
    // forever" entirely -- if sstatus.SIE is set. Every current call
    // site into this function happens to already have SIE disabled:
    // alloc_pages's own csrrci, hardware automatically clearing it on
    // trap entry for handle_trap's two panics, check_stack_canary's via
    // yield()'s own csrci, and check_boot_stack_canary's/thread_create's
    // simply because they only ever run before kernel_main enables SIE
    // for the first time. But that's an unenforced property of each
    // *caller*, not a guarantee this function makes on its own.
    // Confirmed the gap is
    // real, not just theoretical: a temporary direct call to panic()
    // with SIE force-enabled (right where kernel_main already enables
    // it, before its own final yield()) let a pending timer interrupt
    // trap straight through to a live thread's own output appearing
    // right after the panic message, instead of a clean, permanent
    // halt. Disabling SIE here too makes panic()'s own "the only sane
    // response ... halts forever" promise hold regardless of what any
    // future caller's own context happens to leave SIE set to.
    __asm__ __volatile__("csrci sstatus, 2" ::: "memory");
    for (;;) {
        __asm__ __volatile__("wfi");
    }
}

// A bump allocator: hands out the next `n` pages and never frees, so it
// needs no free-list. Nothing in this kernel has a lifetime shorter than
// "forever" yet -- thread_exit() frees a *thread slot* for reuse, not the
// physical memory backing that thread's stack. Zeroes what it hands out,
// since leftover bytes from OpenSBI or an earlier boot aren't safe to
// hand a new thread as its stack.
//
// next_free's read-check-increment has to be atomic with respect to
// preemption, not just correct in isolation: this is called both from
// kernel_main's own thread-creation loop (thread_init(), for each new
// thread's kernel stack) and from inside a thread that loop has already
// made RUNNABLE (launch_user_program(), for a U-mode stack, the first
// time that thread is ever dispatched) -- and interrupts are enabled
// for both by the time either runs. A timer interrupt landing between
// this function's own read of next_free and its write-back, followed by
// yield() dispatching straight into the other caller, would let that
// second call read the exact same next_free before the first call ever
// advances it -- handing out the same physical memory to both, not a
// theoretical conflict but a guaranteed one once it happens. `csrrci`
// atomically reads the old sstatus and clears SIE (bit 1) in one
// instruction; the original value (whatever it was) is restored
// verbatim before returning, so a future caller that already had
// interrupts disabled for its own reasons isn't affected either way.
paddr_t alloc_pages(uint32_t n) {
    static paddr_t next_free = (paddr_t)__free_ram;

    unsigned long old_sstatus;
    __asm__ __volatile__("csrrci %0, sstatus, 2" : "=r"(old_sstatus) :: "memory");

    paddr_t addr = next_free;
    uint32_t size = n * PAGE_SIZE;
    if (next_free + size > (paddr_t)__free_ram_end) {
        printf("PANIC: out of memory\n");
        panic();
    }
    next_free += size;

    memset((void *)addr, 0, size);

    __asm__ __volatile__("csrw sstatus, %0" :: "r"(old_sstatus) : "memory");
    return addr;
}

// Timer interrupts: the SBI legacy "Set Timer" extension (EID 0) arms a
// one-shot interrupt for an absolute `time` value; OpenSBI delivers it as
// a supervisor timer interrupt (scause 0x80000005) once the clock reaches
// that value. There's no periodic mode -- each interrupt has to re-arm
// the next one itself, which handle_trap does below.
uint64_t read_time(void) {
    // RV32 has no single 64-bit read of `time`; reading the 32-bit low
    // and high halves separately risks catching a rollover between the
    // two reads, so re-check the high half afterward and retry if it
    // moved.
    uint32_t lo, hi;
    do {
        hi = (uint32_t)READ_CSR(timeh);
        lo = (uint32_t)READ_CSR(time);
    } while ((uint32_t)READ_CSR(timeh) != hi);
    return ((uint64_t)hi << 32) | lo;
}

void arm_timer(void) {
    uint64_t next = read_time() + TIMER_INTERVAL;
    sbi_call((long)(uint32_t)next, (long)(uint32_t)(next >> 32), 0, 0, 0, 0, 0, 0);
}

// Virtual memory: every address the CPU has used up to this point has
// been its physical address, straight into RAM. That stops being an
// option the moment there's more than one address space (one per
// process) -- Sv32 (RV32's page table format) is what makes "the same
// virtual address means something different depending on who's running"
// possible at all, and it has to exist before user mode can, not after.
//
// Sv32 is a 2-level table: a 32-bit virtual address splits into a 10-bit
// vpn1 (indexes the root table, itself exactly one page of 1024 4-byte
// PTEs), a 10-bit vpn0 (indexes a second-level table the root's PTE
// points at), and a 12-bit page offset. The second-level table is
// allocated lazily, on first use for a given vpn1 -- most of a 4GB
// address space maps nothing at all, so pre-allocating all 1024 possible
// second-level tables up front would waste far more memory than the
// laziness saves here.
void map_page(uint32_t *table1, uint32_t vaddr, paddr_t paddr, uint32_t flags) {
    uint32_t vpn1 = (vaddr >> 22) & 0x3ff;

    // Same atomicity requirement as alloc_pages() (Step 33), and the
    // same reason: table1[vpn1]'s check-then-allocate has to run as one
    // step with respect to preemption. Two calls for the same vpn1
    // interleaving here would both see PAGE_V unset, each allocate its
    // own table0 via alloc_pages(), and the second write would silently
    // orphan the first one's page instead of sharing it. No call site
    // concretely collides today (each launch_user_program() call maps a
    // freshly alloc_pages()'d stack at a different address -- see Step
    // 33's own note on this), but nothing about map_page() itself should
    // have to rely on that staying true. csrrci atomically reads the old
    // sstatus and clears SIE in one instruction; nesting with
    // alloc_pages()'s own identical pattern below is safe, since the
    // inner call just restores back to "disabled," never an early
    // re-enable.
    unsigned long old_sstatus;
    __asm__ __volatile__("csrrci %0, sstatus, 2" : "=r"(old_sstatus) :: "memory");

    if ((table1[vpn1] & PAGE_V) == 0) {
        paddr_t table0_paddr = alloc_pages(1);
        table1[vpn1] = ((table0_paddr / PAGE_SIZE) << 10) | PAGE_V;
    }

    uint32_t *table0 = (uint32_t *)((table1[vpn1] >> 10) * PAGE_SIZE);
    uint32_t vpn0 = (vaddr >> 12) & 0x3ff;
    table0[vpn0] = ((paddr / PAGE_SIZE) << 10) | flags | PAGE_V;

    __asm__ __volatile__("csrw sstatus, %0" :: "r"(old_sstatus) : "memory");
}

// There's only one page table so far (no per-process address spaces
// yet), built once in kernel_main -- global so launch_user_program()
// (Step 11; folded out of user_launcher_entry's own body by Step 27,
// shared by all three U-mode launcher threads since) can also call
// map_page() against it, to add PAGE_U to the specific pages each
// U-mode program actually needs.
uint32_t *kernel_page_table;

// Turns on Sv32 translation: satp holds the mode bit plus the root
// table's physical page number. sfence.vma afterward is required, not
// optional -- the CPU is free to have cached translations (or the
// absence of one) from before this write, and nothing else tells it to
// stop trusting that cache.
void enable_paging(uint32_t *table1) {
    WRITE_CSR(satp, SATP_SV32 | ((uint32_t)table1 / PAGE_SIZE));
    // "memory" here isn't decoration: sfence.vma's entire job is a fence
    // on memory translation, so the compiler has to be told not to
    // reorder, hoist, or cache memory accesses across it -- without this
    // clobber, nothing stops it from treating this asm as a no-op with
    // respect to memory and reordering real loads/stores around it,
    // which would defeat the fence (especially if this small a function
    // ever gets inlined into its caller).
    __asm__ __volatile__("sfence.vma" ::: "memory");
}

// A CPU normally just keeps executing the next instruction, but on a
// syscall, an interrupt from hardware, or an invalid instruction, it
// instead "traps": control transfers to whatever address is in stvec.
//
// Unlike Step 3's handler (which only ever panicked and halted), a timer
// interrupt has to be resumable: the interrupted thread hasn't finished,
// it just got preempted, so kernel_entry must save *every* register (not
// just the callee-saved ones switch_context cares about -- an interrupt
// can land in the middle of any instruction sequence, not just at a
// function-call boundary) and end with `sret` instead of falling off.
//
// sepc and sstatus ride along too, not just the 30 GPRs -- see Step 10's
// journal entry for why: they're CSRs, not GPRs, so switch_context()
// switching the stack out from under a suspended trap does nothing to
// preserve them, and yield() can resume a *different* thread than the one
// that just trapped, on a stack that's been sitting there since some
// earlier, unrelated trap.
void handle_trap(struct trap_frame *f) {
    uint32_t scause = READ_CSR(scause);
    uint32_t sepc = READ_CSR(sepc);

    if (scause == SCAUSE_SUPERVISOR_TIMER_INTERRUPT) {
        arm_timer();
        // yield() may switch_context() into a completely different
        // thread; this call only returns once the scheduler picks *this*
        // thread again, at which point kernel_entry resumes exactly as
        // if nothing happened.
        yield();
        return;
    }

    if (scause == SCAUSE_ECALL_FROM_U_MODE) {
        switch (f->a3) {
            case SYS_PUTCHAR:
                putchar((char)f->a0);
                break;
            case SYS_YIELD:
                // The exact same yield() the timer-interrupt path above
                // already calls -- a U-mode thread giving up the CPU
                // voluntarily instead of waiting to be preempted, same
                // mechanism either way. f still points at *this* trap's
                // own frame on *this* thread's own dedicated kernel
                // stack (kernel_entry_from_user) regardless of how many
                // other threads run in between, so f->sepc below is set
                // correctly whenever this thread is next dispatched.
                yield();
                break;
            case SYS_EXIT:
                // Same destination as a kernel thread's entry function
                // returning (Step 7) -- current_thread is still the
                // U-mode program that just called this, so thread_exit()
                // frees exactly its slot, then never comes back here.
                thread_exit();
                break;  // unreachable; thread_exit() never returns
            default:
                // %x, not %d: f->a3 is uint32_t (an unsigned type), and
                // this project's own printf's '%d' case reads its
                // argument via va_arg(ap, int) -- well-defined for an
                // unsigned-typed argument only when the value is
                // representable in both int and unsigned int (C11
                // 7.16.1.1p2's own explicit exception for a
                // signed/unsigned corresponding pair). f->a3 is a
                // syscall number straight from a U-mode register this
                // kernel never bounds or validates before this read --
                // a U-mode program can set it to anything, including a
                // value >= 0x80000000 that isn't representable as a
                // 32-bit int at all, landing exactly outside that
                // exception and into undefined behavior on the read
                // itself, before this message ever gets to print
                // anything. '%x' reads via va_arg(ap, unsigned), the
                // actual type f->a3 already is, so no value it can ever
                // hold leaves that match -- consistent with the
                // scause/sepc panic below, which already uses %x for
                // the same reason (both raw, unsigned register values).
                printf("\nPANIC: unknown syscall %x\n", f->a3);
                panic();
        }
        // ecall doesn't advance pc on its own -- skip over it ourselves,
        // or we'd re-execute the same ecall forever. Written into the
        // *frame*, not the live CSR: kernel_entry now restores sepc from
        // here (see Step 10), so writing the CSR directly would just get
        // overwritten again before sret.
        f->sepc = sepc + 4;
        return;
    }

    printf("\nPANIC: unexpected trap scause=%x, sepc=%x\n", scause, sepc);
    panic();
}

// Saves all 30 non-zero, non-sp registers (sp itself is preserved simply
// by the push/pop being balanced -- nothing needs to record its value)
// onto the interrupted thread's own stack, calls handle_trap with a
// pointer to that saved frame, then restores everything and `sret`s.
// RISC-V requires stvec (which holds this function's address) to be
// 4-byte aligned.
//
// kernel_entry and kernel_entry_from_user save/restore the exact same 30
// registers at the exact same offsets -- only what happens around that
// (which stack, what else gets saved) differs. Factored out so the two
// can't quietly drift apart from each other the way Step 23's sscratch
// fix had to notice and correct; adjacent string literals concatenate at
// compile time, so these expand inline into each function's own asm
// template exactly as if they'd been written out by hand.
#define SAVE_ALL_GPRS \
    "sw ra,   4 * 0(sp)\n" \
    "sw gp,   4 * 1(sp)\n" \
    "sw tp,   4 * 2(sp)\n" \
    "sw t0,   4 * 3(sp)\n" \
    "sw t1,   4 * 4(sp)\n" \
    "sw t2,   4 * 5(sp)\n" \
    "sw s0,   4 * 6(sp)\n" \
    "sw s1,   4 * 7(sp)\n" \
    "sw a0,   4 * 8(sp)\n" \
    "sw a1,   4 * 9(sp)\n" \
    "sw a2,   4 * 10(sp)\n" \
    "sw a3,   4 * 11(sp)\n" \
    "sw a4,   4 * 12(sp)\n" \
    "sw a5,   4 * 13(sp)\n" \
    "sw a6,   4 * 14(sp)\n" \
    "sw a7,   4 * 15(sp)\n" \
    "sw s2,   4 * 16(sp)\n" \
    "sw s3,   4 * 17(sp)\n" \
    "sw s4,   4 * 18(sp)\n" \
    "sw s5,   4 * 19(sp)\n" \
    "sw s6,   4 * 20(sp)\n" \
    "sw s7,   4 * 21(sp)\n" \
    "sw s8,   4 * 22(sp)\n" \
    "sw s9,   4 * 23(sp)\n" \
    "sw s10,  4 * 24(sp)\n" \
    "sw s11,  4 * 25(sp)\n" \
    "sw t3,   4 * 26(sp)\n" \
    "sw t4,   4 * 27(sp)\n" \
    "sw t5,   4 * 28(sp)\n" \
    "sw t6,   4 * 29(sp)\n"

#define RESTORE_ALL_GPRS \
    "lw ra,   4 * 0(sp)\n" \
    "lw gp,   4 * 1(sp)\n" \
    "lw tp,   4 * 2(sp)\n" \
    "lw t0,   4 * 3(sp)\n" \
    "lw t1,   4 * 4(sp)\n" \
    "lw t2,   4 * 5(sp)\n" \
    "lw s0,   4 * 6(sp)\n" \
    "lw s1,   4 * 7(sp)\n" \
    "lw a0,   4 * 8(sp)\n" \
    "lw a1,   4 * 9(sp)\n" \
    "lw a2,   4 * 10(sp)\n" \
    "lw a3,   4 * 11(sp)\n" \
    "lw a4,   4 * 12(sp)\n" \
    "lw a5,   4 * 13(sp)\n" \
    "lw a6,   4 * 14(sp)\n" \
    "lw a7,   4 * 15(sp)\n" \
    "lw s2,   4 * 16(sp)\n" \
    "lw s3,   4 * 17(sp)\n" \
    "lw s4,   4 * 18(sp)\n" \
    "lw s5,   4 * 19(sp)\n" \
    "lw s6,   4 * 20(sp)\n" \
    "lw s7,   4 * 21(sp)\n" \
    "lw s8,   4 * 22(sp)\n" \
    "lw s9,   4 * 23(sp)\n" \
    "lw s10,  4 * 24(sp)\n" \
    "lw s11,  4 * 25(sp)\n" \
    "lw t3,   4 * 26(sp)\n" \
    "lw t4,   4 * 27(sp)\n" \
    "lw t5,   4 * 28(sp)\n" \
    "lw t6,   4 * 29(sp)\n"

// Only ever stvec while the CPU is running in S-mode (kernel_main/
// idle_thread, or any thread that has never called enter_user_mode) --
// see kernel_entry_from_user's own comment for the other case, and
// yield()'s for how the two stay in sync with whichever thread is
// actually about to run.
__attribute__((naked))
__attribute__((aligned(4)))
void kernel_entry(void) {
    __asm__ __volatile__(
        "addi sp, sp, -4 * 32\n"
        SAVE_ALL_GPRS

        // sepc/sstatus onto *this* thread's own trap frame -- t0 is
        // already safely saved above (slot 3), so it's free to reuse as
        // scratch here without losing anything.
        "csrr t0, sepc\n"
        "sw t0,   4 * 30(sp)\n"
        "csrr t0, sstatus\n"
        "sw t0,   4 * 31(sp)\n"

        "mv a0, sp\n"
        "call handle_trap\n"

        // Restored before the GPRs below overwrite the t0 used as scratch
        // just above -- by the time `sret` runs, sepc/sstatus hold *this*
        // frame's own values, not whatever the CPU's CSRs happened to
        // hold most recently (which, if yield() resumed a thread other
        // than the one that just trapped, would belong to that other
        // trap instead).
        "lw t0,   4 * 30(sp)\n"
        "csrw sepc, t0\n"
        "lw t0,   4 * 31(sp)\n"
        "csrw sstatus, t0\n"

        RESTORE_ALL_GPRS
        "addi sp, sp, 4 * 32\n"
        "sret\n"
    );
}

// kernel_entry's own comment explains the 30-GPR-plus-sepc-plus-sstatus
// frame; this is the same thing for a trap whose sp, at the moment it
// fires, points at a *user* stack -- PAGE_U-marked (Step 11), so S-mode
// can't safely treat it as scratch space the way kernel_entry does with
// a kernel thread's own stack (Step 13's sstatus.SUM working around
// exactly that, before this function existed).
//
// The fix is a dedicated kernel stack per thread (thread_init already
// allocates one; enter_user_mode's `mv sp, a1` just means it's not this
// thread's *current* stack once it drops to U-mode) and `csrrw sp,
// sscratch, sp` to reach it -- an atomic GPR/CSR swap, not two separate
// instructions, so there's no window where sp is left pointing at
// neither stack. Crucially, it needs no spare GPR to pull off: sscratch
// now holds the original (trapped-from) sp, which this frame saves to
// its own extra 33rd slot the exact same way kernel_entry already saves
// sepc/sstatus above -- by storing the real t0 first (so t0 is free to
// reuse), then reading sscratch into it. The reverse, at the very end,
// doesn't even need that: loading the saved value straight into sp
// *is* the restore, no separate `addi` to undo the frame afterwards.
//
// sscratch has to already hold this thread's own stack top by the time
// this runs -- set by yield() on every dispatch, not read back out of
// anywhere in this function, since the whole point is that there's
// nothing left in any GPR to read it from. But yield() isn't the only
// way out of here: an ecall that doesn't hit SCAUSE_SUPERVISOR_TIMER_
// INTERRUPT (SYS_PUTCHAR, say) returns from handle_trap without ever
// calling it, straight into this same function's own epilogue -- which
// has to re-arm sscratch back to stack_top itself before its own sret,
// or the *next* trap would swap sp to whatever this one's trapped-from
// sp happened to be instead.
__attribute__((naked))
__attribute__((aligned(4)))
void kernel_entry_from_user(void) {
    __asm__ __volatile__(
        "csrrw sp, sscratch, sp\n"
        "addi sp, sp, -4 * 33\n"
        SAVE_ALL_GPRS

        // Same trick as kernel_entry: t0's real value is already safe at
        // slot 3, so it's free to reuse as scratch here, once more, for
        // the original sp that landed in sscratch above.
        "csrr t0, sepc\n"
        "sw t0,   4 * 30(sp)\n"
        "csrr t0, sstatus\n"
        "sw t0,   4 * 31(sp)\n"
        "csrr t0, sscratch\n"
        "sw t0,   4 * 32(sp)\n"

        "mv a0, sp\n"
        "call handle_trap\n"

        "lw t0,   4 * 30(sp)\n"
        "csrw sepc, t0\n"
        "lw t0,   4 * 31(sp)\n"
        "csrw sstatus, t0\n"

        // sscratch was repurposed by the prologue's swap -- it's held
        // this thread's *trapped-from* sp (saved above, slot 32) ever
        // since, not its stack_top, so a trap that returns without ever
        // calling yield() (any ecall that isn't a timer interrupt) would
        // otherwise resume with sscratch still wrong for next time. sp
        // right now is still this frame's base, i.e. stack_top - 33
        // words -- recomputing it here, with t0 still free (its real
        // value isn't restored until the lw below), re-establishes the
        // invariant unconditionally, the same way yield() does for the
        // dispatch path.
        "addi t0, sp, 4 * 33\n"
        "csrw sscratch, t0\n"

        RESTORE_ALL_GPRS

        // Restores sp directly from the frame instead of `addi`-ing the
        // frame away first -- this *is* the original (trapped-from, user)
        // sp, not the kernel stack's, so there's nothing left to balance.
        "lw sp,   4 * 32(sp)\n"
        "sret\n"
    );
}

#undef SAVE_ALL_GPRS
#undef RESTORE_ALL_GPRS

// A context switch saves the CPU state of the thread giving up the CPU
// and restores the state of the one taking over -- that's the entire
// mechanism multiple threads sharing one CPU are built on. "CPU state"
// here means the callee-saved registers (ra, s0-s11: the ones a function
// is required to preserve across a call) -- caller-saved registers and
// globals need no help, since the caller already protects its own and
// code/globals are shared between threads anyway.
//
// Pushes the 13 callee-saved words onto the current stack, records where
// they ended up (*prev_sp), then does the reverse for the incoming
// thread: loads its saved sp, pops its 13 words back into the same
// registers, and returns -- landing at whatever address the incoming
// thread's saved `ra` holds.
// prev_sp/next_sp are read directly via a0/a1 in the asm below, not as C
// parameters -- naked functions shouldn't contain ordinary C statements
// (no guaranteed stack frame), so __attribute__((unused)) silences the
// warning instead of a (void) cast in the body.
__attribute__((naked)) void switch_context(uint32_t *prev_sp __attribute__((unused)),
                                            uint32_t *next_sp __attribute__((unused))) {
    __asm__ __volatile__(
        "addi sp, sp, -13 * 4\n"
        "sw ra,   0 * 4(sp)\n"
        "sw s0,   1 * 4(sp)\n"
        "sw s1,   2 * 4(sp)\n"
        "sw s2,   3 * 4(sp)\n"
        "sw s3,   4 * 4(sp)\n"
        "sw s4,   5 * 4(sp)\n"
        "sw s5,   6 * 4(sp)\n"
        "sw s6,   7 * 4(sp)\n"
        "sw s7,   8 * 4(sp)\n"
        "sw s8,   9 * 4(sp)\n"
        "sw s9,  10 * 4(sp)\n"
        "sw s10, 11 * 4(sp)\n"
        "sw s11, 12 * 4(sp)\n"

        "sw sp, (a0)\n"
        "lw sp, (a1)\n"

        "lw ra,   0 * 4(sp)\n"
        "lw s0,   1 * 4(sp)\n"
        "lw s1,   2 * 4(sp)\n"
        "lw s2,   3 * 4(sp)\n"
        "lw s3,   4 * 4(sp)\n"
        "lw s4,   5 * 4(sp)\n"
        "lw s5,   6 * 4(sp)\n"
        "lw s6,   7 * 4(sp)\n"
        "lw s7,   8 * 4(sp)\n"
        "lw s8,   9 * 4(sp)\n"
        "lw s9,  10 * 4(sp)\n"
        "lw s10, 11 * 4(sp)\n"
        "lw s11, 12 * 4(sp)\n"
        "addi sp, sp, 13 * 4\n"
        "ret\n"
    );
}

// A thread switched to via a timer interrupt normally resumes through
// kernel_entry's own `sret`, which is what re-enables interrupts
// (hardware automatically clears sstatus.SIE on trap entry and restores
// it from sstatus.SPIE on sret). A thread running for the very first
// time never goes through that `sret` at all -- switch_context's `ret`
// jumps straight to its entry point -- so it would otherwise start
// running with interrupts still disabled from whatever trap led here,
// silently killing all future preemption. This trampoline is what every
// new thread's saved "ra" actually points to, so that gap has exactly
// one place to be closed: enable interrupts explicitly, then call the
// real entry point (left in s0 by thread_init, and reloaded into s0 by
// switch_context's own restore before we get here) -- `jalr`, not `jr`,
// so a thread whose entry function returns normally (unlike thread_a/b/c,
// which never do) falls into thread_exit instead of jumping into
// whatever garbage instructions happen to sit after this function.
__attribute__((naked)) void thread_trampoline(void) {
    __asm__ __volatile__(
        "csrsi sstatus, 2\n"  // sstatus.SIE (bit 1) = 1
        "jalr s0\n"
        "call thread_exit\n"
    );
}

// Prepares a thread that has never run yet: switch_context's restore
// side always pops 13 words expecting ra, s0..s11 in that order, so a
// brand new thread needs that exact frame pre-built on its own stack.
// The stack itself now comes from alloc_pages() rather than living
// embedded in struct thread -- a real allocation from the same pool
// everything else will eventually share, not a fixed .bss reservation
// per pool slot regardless of whether it's ever used.
void thread_init(struct thread *th, void (*entry)(void)) {
    paddr_t stack_bottom = alloc_pages(THREAD_STACK_SIZE / PAGE_SIZE);
    uint32_t stack_top = stack_bottom + THREAD_STACK_SIZE;
    uint32_t *sp = (uint32_t *)stack_top;
    sp -= 13;
    // No need to zero sp[2..12] (s1-s11) here -- alloc_pages() already
    // zeroed the whole stack. Only sp[0]/sp[1] (ra/s0) carry real values.
    sp[0] = (uint32_t)thread_trampoline;  // ra
    sp[1] = (uint32_t)entry;              // s0 -- read by the trampoline above
    th->sp = (uint32_t)sp;
    th->stack_top = stack_top;
    // check_stack_canary() below reads this back from stack_top -
    // THREAD_STACK_SIZE, the lowest word of the buffer alloc_pages() just
    // handed back -- written once, here, right after that allocation,
    // not on every dispatch: nothing after this point ever has a reason
    // to write to this exact word again except a stack that's grown too
    // large.
    *(uint32_t *)stack_bottom = STACK_CANARY_VALUE;
    // Every thread starts out running in S-mode, with no stack switch on
    // its own traps (today's plain kernel_entry) -- the three U-mode
    // launcher threads (user_launcher_entry/2/3, via their shared
    // launch_user_program) are the only ones that ever change this,
    // right before each drops to U-mode for good (see that function's
    // own comment).
    th->trap_vector = (uint32_t)kernel_entry;
}

// This kernel's own trap-frame push (SAVE_ALL_GPRS) writes downward from
// wherever a thread's `sp` happens to be when it traps, and nothing
// checks that against the actual bottom of the THREAD_STACK_SIZE buffer
// that stack lives in -- a deep enough call chain inside a trap handler,
// or just a thread whose own code pushes more locals than
// THREAD_STACK_SIZE leaves room for, would silently write past it into
// whatever alloc_pages() handed out next (today, always some later
// thread's own stack, since nothing is ever freed -- see alloc_pages's
// own comment), corrupting that thread's state instead of this one's.
// Checking the canary thread_init() wrote at the very bottom of the
// stack can't catch the clobber at the exact moment it happens (that
// would need a guard page and a page-fault handler, real scope for a
// later step, not this one), but it does catch it soon after, the same
// "this already went wrong, stop before it gets worse" tradeoff
// alloc_pages's own out-of-memory panic already makes.
void check_stack_canary(struct thread *th) {
    uint32_t stack_bottom = th->stack_top - THREAD_STACK_SIZE;
    if (*(uint32_t *)stack_bottom != STACK_CANARY_VALUE) {
        printf("PANIC: stack overflow detected\n");
        panic();
    }
}

// The one stack check_stack_canary() above can never reach: idle_thread
// (kernel_main's own execution, right up until the first yield() below
// hands the CPU to a real thread for good) has no struct thread tracking
// a stack_top for it to read -- the same reason yield()'s own
// current_index computation treats idle_thread as a special case rather
// than indexing into threads[]. Its stack is the fixed 128KB region
// kernel.ld reserves (__boot_stack_bottom to __stack_top), not one of
// the 8KB per-thread buffers alloc_pages() hands out, but it's still a
// finite buffer kernel_main's own setup work (the mapping loops,
// thread_create() calls, printf()s above) runs on top of, with no
// overflow detection of its own until now. boot() writes the canary to
// __boot_stack_bottom before kernel_main ever runs a single instruction
// (mirroring thread_init() doing the same for every per-thread stack);
// this reads it back once, called from kernel_main itself right before
// the final yield() -- the one point that still matters, since nothing
// ever switches back to idle_thread once that yield() hands off.
void check_boot_stack_canary(void) {
    if (*(uint32_t *)__boot_stack_bottom != STACK_CANARY_VALUE) {
        printf("PANIC: stack overflow detected\n");
        panic();
    }
}

// A fixed-size pool instead of thread_a/thread_b as named globals: with a
// hardcoded pair, each thread can only ever hand off to "the other one",
// hardcoded by name. That stops working the moment there's a third
// thread -- with N threads, *something* has to decide who runs next.
// That something is the scheduler below.
struct thread threads[MAX_THREADS];

// Represents kernel_main's own execution while it's not running any of
// the threads above. It's never in the pool and never picked by yield()
// as a destination -- only ever a place for its own state to be saved
// while some thread runs -- so its `state` field is simply never read.
struct thread idle_thread;
struct thread *current_thread = &idle_thread;

struct thread *thread_create(void (*entry)(void)) {
    for (int i = 0; i < MAX_THREADS; i++) {
        if (threads[i].state == THREAD_UNUSED) {
            thread_init(&threads[i], entry);
            threads[i].state = THREAD_RUNNABLE;
            return &threads[i];
        }
    }
    printf("PANIC: no free thread slots\n");
    panic();
}

// Round-robin: starting just after the current thread's slot, find the
// next RUNNABLE one and switch to it. A thread never needs to know who
// it's handing off to -- it just calls yield() and trusts the scheduler.
void yield(void) {
    // Disable interrupts for the rest of this function. current_thread,
    // sscratch, and stvec are all about to be updated to reflect `next`,
    // but switch_context() below hasn't actually swapped onto next's
    // stack yet -- a timer interrupt landing in that gap would trap
    // using next's already-written sscratch/stvec while still running
    // on whichever stack this call happens to be on, re-entering yield()
    // a second time before this call ever reaches switch_context. That
    // second call would then save *this* call's own in-progress stack
    // pointer into next->sp, clobbering it before next ever actually
    // runs.
    //
    // A no-op everywhere yield() is normally called (handle_trap's two
    // call sites are already inside a trap, where hardware clears
    // sstatus.SIE on entry) -- the callers this protects are kernel_main's
    // own direct call at the end of kernel_main and thread_exit()'s own
    // loop, the only two places yield() ever runs outside of a trap, both
    // with interrupts already enabled by that point. A path that resumes
    // via switch_context() below re-enables interrupts correctly on its
    // own: `sret` restores sstatus from the trap frame's own saved copy
    // (taken before this ever ran, so unaffected by clearing the live CSR
    // here), and thread_trampoline's own `csrsi` covers a thread's
    // first-ever run, which never passes through `sret` at all. The one
    // path that does *not* go through switch_context() -- returning
    // below because nothing else is runnable -- has its own matching
    // `csrsi` right before that return, for exactly the same reason.
    __asm__ __volatile__("csrci sstatus, 2" ::: "memory");

    // current_thread - threads is only well-defined pointer arithmetic
    // when current_thread actually points into the threads[] array --
    // idle_thread is a separate object entirely, so subtracting threads
    // from it (as the very first call, from kernel_main, always does) is
    // undefined behavior per the C standard, not just "a negative number
    // that happens to work out." Comparing addresses instead of
    // subtracting them is well-defined for any two pointers, so check
    // for idle_thread explicitly rather than relying on whatever a
    // UB pointer subtraction happens to produce today.
    int current_index = (current_thread == &idle_thread) ? -1 : (int)(current_thread - threads);

    // idle_thread is excluded the same way current_index already treats
    // it above: it's never initialized through thread_init(), so it has
    // no canary word (or even a real stack_top) to check in the first
    // place. Every real thread passes through here on essentially every
    // dispatch -- a preempted thread via the timer-interrupt path, a
    // cooperating one via its own SYS_YIELD or the scheduler's internal
    // calls -- so an overflow is typically caught within one timer tick
    // of happening, not an unbounded time later.
    if (current_index != -1) {
        check_stack_canary(current_thread);
    }

    // current_index is -1 (idle_thread) or in [0, MAX_THREADS-1]
    // (anywhere in the pool), and offset ranges over [1, MAX_THREADS] --
    // so current_index + offset is always in [0, 2*MAX_THREADS-1],
    // never negative. C's `%` on a non-negative dividend and a positive
    // divisor is itself always non-negative, so this can never actually
    // need the "wrap a negative result back up" adjustment a C programmer
    // coming from a language with floored modulo (where a negative
    // dividend *would* need one) might reflexively add here. There used
    // to be exactly that adjustment, dead code that only ever obscured
    // the real invariant above -- removed instead of left as a
    // never-taken branch implying a case that can't occur.
    struct thread *next = NULL;
    for (int offset = 1; offset <= MAX_THREADS; offset++) {
        const int i = (current_index + offset) % MAX_THREADS;
        if (threads[i].state == THREAD_RUNNABLE) {
            next = &threads[i];
            break;
        }
    }

    if (next == NULL || next == current_thread) {
        // Unlike every other way out of this function, this return
        // never reaches switch_context() below, so nothing downstream
        // (sret, thread_trampoline's csrsi) is left to undo the csrci
        // this function opened with. From a trap context (handle_trap's
        // two call sites), that's harmless either way -- kernel_entry/
        // kernel_entry_from_user's own epilogue unconditionally restores
        // sstatus from the trapped thread's own saved frame right before
        // its own sret, overwriting whatever this line does. But this
        // function's other two callers -- kernel_main's own final call,
        // and thread_exit()'s loop -- run as plain C, outside any trap,
        // with nothing else to undo the disable above if this exact
        // branch is ever taken from there: sstatus.SIE would stay
        // cleared for good, silently killing all future preemption
        // kernel-wide, not just for the one thread currently on the CPU.
        // Not reachable by today's specific thread mix (thread_a/b/c
        // never exit, so something is always runnable whenever either
        // of those two callers reaches this point), but a genuinely
        // latent gap in yield() itself -- the same "not yet triggered,
        // but real" shape as this kernel's printf default case and both
        // stack canaries. Confirmed directly: a temporary build with
        // only one finite thread (nothing left runnable once it exits)
        // showed sstatus.SIE still cleared after this branch without
        // this line, and set with it.
        __asm__ __volatile__("csrsi sstatus, 2" ::: "memory");
        return;  // nothing else runnable; keep running (or stay idle)
    }

    struct thread *prev = current_thread;
    current_thread = next;
    // Whichever stack/vector `next`'s own future traps should use has to
    // be live *before* switch_context actually hands it the CPU -- there's
    // no other point left to set these once control is sitting inside
    // next's own code (possibly already past the one spot, like
    // user_launcher_entry's, that would otherwise update them). Harmless
    // for a plain kernel thread (kernel_entry never reads sscratch), and
    // the only way to *undo* a previous dispatch to the one thread that
    // does (see kernel_entry_from_user's own comment) when switching away
    // from it to anyone else.
    WRITE_CSR(sscratch, next->stack_top);
    WRITE_CSR(stvec, next->trap_vector);
    switch_context(&prev->sp, &next->sp);
}

// Reached when a thread's entry function returns, via thread_trampoline's
// `call` after `jalr s0` (see above) -- not just on explicit request.
// There's nowhere to "return" to (the trampoline that got it here wasn't
// called from anywhere resumable), so this is the only sane thing left to
// do: mark the slot free, so thread_create can reuse it, and give up the
// CPU for good. The trailing loop never actually runs a second iteration
// in practice -- once state is THREAD_UNUSED, yield() can never pick this
// thread again, so the first yield() call here is also the last time this
// stack is ever touched.
__attribute__((noreturn)) void thread_exit(void) {
    current_thread->state = THREAD_UNUSED;
    for (;;) {
        yield();
    }
}

// No yield() calls in these bodies anymore -- on purpose. If interleaved
// A/B/C output still shows up, that proves the timer interrupt is
// genuinely preempting a thread that never asks to give up the CPU,
// rather than just observing cooperative yielding again.
void thread_a_entry(void) {
    for (;;) {
        printf("A");
    }
}

void thread_b_entry(void) {
    for (;;) {
        printf("B");
    }
}

void thread_c_entry(void) {
    for (;;) {
        printf("C");
    }
}

// Unlike thread_a/b/c (deliberately infinite, to prove preemption keeps
// working on a thread that never cooperates), this one does finite work
// and returns -- to prove thread_exit's path through thread_trampoline
// actually runs, not just that it compiles.
void thread_d_entry(void) {
    for (int i = 0; i < 5; i++) {
        printf("D");
    }
}

// Unlike thread_a/b/c/d, whose entire loop body is inside printf() --
// meaning every one of *their* timer traps lands at the exact same
// address (right after printf's own SBI ecall), which is exactly what
// let Step 10's bug hide undetected -- this thread spends nearly all its
// time in a plain busy loop with no ecall at all, only printing "E" once
// every million iterations. A timer interrupt catching this thread lands
// somewhere completely different from A/B/C/D's shared address, so if
// sepc/sstatus weren't actually being restored per-thread, resuming this
// thread after some *other* thread's trap would jump to the wrong place.
void thread_e_entry(void) {
    for (;;) {
        for (volatile uint32_t i = 0; i < 1000000; i++) {
        }
        printf("E");
    }
}

// A one-way trip from S-mode into U-mode at `entry`, running on
// `user_sp`: write where `sret` should land (sepc) and which privilege
// it should land at (sstatus.SPP, cleared here), then jump. Nothing
// after `sret` in this function ever runs -- same shape as
// thread_trampoline's jump into a brand-new thread, just crossing a
// privilege boundary instead of just a function-call one.
//
// Safe to resume later via the ordinary preemption path (Step 10's fix)
// now that sepc/sstatus are saved per-thread rather than read live off
// the CPU -- before that fix, a thread resumed by some *other* thread's
// trap would silently come back in the wrong privilege mode.
//
// Also switches stvec to kernel_entry_from_user (see that function's own
// comment for why U-mode traps need a different entry point than S-mode
// ones) -- interrupts are disabled first (sstatus.SIE, restored by sret
// from SPIE below, same as any other trap return) so a timer interrupt
// can't land in between sp moving to the user stack and stvec pointing
// at the handler that assumes it has.
__attribute__((naked)) __attribute__((noreturn))
void enter_user_mode(uint32_t entry __attribute__((unused)),
                      uint32_t user_sp __attribute__((unused))) {
    __asm__ __volatile__(
        "csrci sstatus, 2\n"

        "csrw sepc, a0\n"

        "csrr t0, sstatus\n"
        "li t1, %[spp]\n"
        "not t1, t1\n"
        "and t0, t0, t1\n"
        "li t1, %[spie]\n"
        "or t0, t0, t1\n"
        "csrw sstatus, t0\n"

        "mv sp, a1\n"

        "la t0, kernel_entry_from_user\n"
        "csrw stvec, t0\n"

        "sret\n"
        :
        : [spp] "i"(SSTATUS_SPP), [spie] "i"(SSTATUS_SPIE)
    );
}

// Shared by user_entry/user_entry2 below: print a fixed character 5
// times via SYS_PUTCHAR, then SYS_EXIT -- the two were byte-for-byte
// identical except which character to print, the same shape of risk
// this project has already fixed twice before (launch_user_program's
// C-level stack setup, duplicated between user_launcher_entry/2 before
// that function existed; SAVE_ALL_GPRS/RESTORE_ALL_GPRS's register list,
// duplicated between kernel_entry/kernel_entry_from_user before Step 24)
// but never applied to these raw-asm bodies themselves. `#character`
// stringizes the bare identifier passed in (`U`, not `'U'`) so the
// surrounding single quotes can stay literal text in the asm template;
// adjacent string literals concatenate at compile time, same trick
// SAVE_ALL_GPRS/RESTORE_ALL_GPRS already rely on to expand inline into
// each caller's own asm exactly as if written out by hand. user_entry3
// below keeps its own separate body rather than using this macro too --
// it genuinely differs (SYS_YIELD after every character), not just a
// different character.
#define USER_PUTCHAR_LOOP_THEN_EXIT(character) \
    "li a3, %[sys_putchar]\n" \
    "li a0, '" #character "'\n" \
    "li t0, 5\n" \
    "1:\n" \
    "ecall\n" \
    "addi t0, t0, -1\n" \
    "bnez t0, 1b\n" \
    "li a3, %[sys_exit]\n" \
    "ecall\n"

// The actual U-mode program: syscalls (not sbi_call() -- U-mode's ecall
// traps to *this* kernel, not to OpenSBI, so it has to use our own
// SYS_PUTCHAR/SYS_EXIT convention) to print "U" a fixed 5 times, then
// exit -- same shape as thread_d (Step 7), just reached by SYS_EXIT
// instead of a plain C `return`. Written in raw asm, not C, since
// there's no C-level call for "do a syscall" to begin with.
__attribute__((naked)) __attribute__((section(".text.user")))
void user_entry(void) {
    __asm__ __volatile__(
        USER_PUTCHAR_LOOP_THEN_EXIT(U)
        :
        : [sys_putchar] "i"(SYS_PUTCHAR), [sys_exit] "i"(SYS_EXIT)
    );
}

// Runs in S-mode, exactly like thread_a/b/c/d/e, right up until it hands
// off to enter_user_mode() -- a separate stack for the U-mode program,
// distinct from this thread's own kernel stack (thread_init already gave
// it one; that stack is where this thread's *own* traps now land, via
// kernel_entry_from_user, instead of being abandoned mid-call the moment
// enter_user_mode's `mv sp, a1` points sp at the user one instead).
//
// alloc_pages() hands back memory the main identity map in kernel_main
// already covers, but *without* PAGE_U (kernel_main deliberately keeps
// that off everything it maps, since S-mode can never execute a PAGE_U
// page -- see Step 11's journal entry): re-mapping just this range adds
// PAGE_U so the U-mode program can actually use it as its own stack.
//
// trap_vector has to be updated before enter_user_mode ever runs -- see
// kernel_entry_from_user's own comment for why a U-mode thread's traps
// need a different entry point, and yield()'s for why every future
// dispatch back to this thread needs to see the updated value too. But
// it must happen with interrupts already disabled, immediately before
// that handoff, not any earlier: alloc_pages()/map_page() above do real
// work with interrupts still enabled, and a timer interrupt landing
// after trap_vector is set but before enter_user_mode's own `mv sp, a1`
// actually moves sp onto the user stack would resume this exact thread
// later with stvec already pointing at kernel_entry_from_user while sp
// is still this thread's ordinary kernel-mode pointer -- ordinary,
// because enter_user_mode hasn't run yet, not because kernel_entry_from
// _user's sscratch swap doesn't matter. On *that* later resumption, a
// second interrupt would trap through kernel_entry_from_user, which
// swaps sp for sscratch (== this thread's own stack_top) and starts
// pushing a trap frame downward from the top of a stack this thread is
// still genuinely using lower down -- a real stack corruption, fixed
// here as Step 32: the same root cause as Step 31's yield() race (a
// value read by a later yield() dispatch, written too early relative
// to when it becomes true), just one function deeper.
//
// Shared by every U-mode launcher thread (user_launcher_entry,
// user_launcher_entry2, and user_launcher_entry3 below) -- pulled out
// once a second one existed to write out, verbatim, instead of just
// parameterizing the first; the third (Step 28's SYS_YIELD thread)
// reused it unchanged.
void launch_user_program(void (*entry)(void)) {
    paddr_t user_stack_bottom = alloc_pages(THREAD_STACK_SIZE / PAGE_SIZE);
    for (paddr_t paddr = user_stack_bottom; paddr < user_stack_bottom + THREAD_STACK_SIZE;
         paddr += PAGE_SIZE) {
        map_page(kernel_page_table, paddr, paddr, PAGE_R | PAGE_W | PAGE_U);
    }

    // Disabled here, not re-enabled until enter_user_mode's own `sret`
    // (which sets sstatus.SPIE=1 unconditionally, regardless of this
    // call's own sstatus.SIE) -- enter_user_mode's own `csrci` right
    // after is a harmless no-op on top of this.
    __asm__ __volatile__("csrci sstatus, 2" ::: "memory");
    current_thread->trap_vector = (uint32_t)kernel_entry_from_user;
    enter_user_mode((uint32_t)entry, user_stack_bottom + THREAD_STACK_SIZE);
}

void user_launcher_entry(void) {
    launch_user_program(user_entry);
}

// A second, independently-launched U-mode program -- same shape as
// user_entry/user_launcher_entry, printing 'V' instead of 'U'. Until
// now, exactly one U-mode thread ever existed, which left kernel_entry_
// from_user's per-thread stack_top/trap_vector design (Step 22) resting
// entirely on static reasoning about *other* threads -- never actually
// exercised with two U-mode threads whose traps could interleave and
// preempt each other, the same gap thread_a/b/c (not just one kernel
// thread) closed for the kernel-thread side of the scheduler.
__attribute__((naked)) __attribute__((section(".text.user")))
void user_entry2(void) {
    __asm__ __volatile__(
        USER_PUTCHAR_LOOP_THEN_EXIT(V)
        :
        : [sys_putchar] "i"(SYS_PUTCHAR), [sys_exit] "i"(SYS_EXIT)
    );
}

#undef USER_PUTCHAR_LOOP_THEN_EXIT

// Same shape as user_launcher_entry, via the same launch_user_program --
// a second, separately-allocated stack and thread slot, not a shared
// one: the whole point is for this thread's own stack_top and
// trap_vector (both set inside launch_user_program, from
// current_thread) to be independent of user_launcher_entry's.
void user_launcher_entry2(void) {
    launch_user_program(user_entry2);
}

// A third U-mode program, exercising SYS_YIELD instead of just proving
// another instance of SYS_PUTCHAR/SYS_EXIT (Step 26 already did that).
// user_entry/user_entry2 complete their whole 5-character loop inside
// a single preemption window, every time -- that's the exact invariant
// every prior step's QEMU capture checks for ("DDDDD"/"UUUUU"/"VVVVV"
// each as one clean, contiguous run). This one calls SYS_YIELD after
// every character instead, so it should *not* look like that: giving
// up the CPU voluntarily between prints gives the scheduler a real
// chance to run something else before this thread's own next
// character, same as any other thread sharing CPU time. 'W's that
// come out interleaved with A/B/C/E -- not bunched into one block --
// *is* the evidence the syscall actually transferred control, not a
// failure to reproduce U/V's shape.
__attribute__((naked)) __attribute__((section(".text.user")))
void user_entry3(void) {
    __asm__ __volatile__(
        "li a0, 'W'\n"
        "li t0, 5\n"
        "1:\n"
        "li a3, %[sys_putchar]\n"
        "ecall\n"
        "li a3, %[sys_yield]\n"
        "ecall\n"
        "addi t0, t0, -1\n"
        "bnez t0, 1b\n"
        "li a3, %[sys_exit]\n"
        "ecall\n"
        :
        : [sys_putchar] "i"(SYS_PUTCHAR), [sys_yield] "i"(SYS_YIELD), [sys_exit] "i"(SYS_EXIT)
    );
}

// Same shape as user_launcher_entry/user_launcher_entry2, via the same
// launch_user_program.
void user_launcher_entry3(void) {
    launch_user_program(user_entry3);
}

void kernel_main(void) {
    // The linker only reserves space for .bss; nothing has zeroed it yet.
    memset(__bss, 0, (size_t)__bss_end - (size_t)__bss);

    // Identity-map the entire kernel image plus everything alloc_pages()
    // can ever hand out -- virtual address == physical address for every
    // page mapped here, so nothing above this point, or below it so far,
    // has to change to keep working once translation is switched on.
    // Mapping the *whole* free_ram range up front (not just what's
    // allocated so far) means later allocations -- like the thread stacks
    // below -- already have valid mappings by the time they're used.
    //
    // No PAGE_U here: this range is the kernel's own code, data, and
    // every kernel thread's stack -- S-mode has to be able to *execute*
    // it, and RISC-V flatly never permits an S-mode instruction fetch
    // from a page with PAGE_U set, independent of sstatus.SUM (which
    // only governs S-mode loads/stores). That's not a simplification to
    // revisit later; it's the one restriction Sv32 enforces no matter
    // what, and finding it out the hard way -- the whole kernel silently
    // refusing to execute its own next instruction the moment PAGE_U was
    // (wrongly) applied here too -- is this step's actual journal entry.
    kernel_page_table = (uint32_t *)alloc_pages(1);
    for (paddr_t paddr = (paddr_t)__kernel_base; paddr < (paddr_t)__free_ram_end;
         paddr += PAGE_SIZE) {
        map_page(kernel_page_table, paddr, paddr, PAGE_R | PAGE_W | PAGE_X);
    }

    // Every small U-mode program's page-aligned region (kernel.ld's
    // .text.user, shared by user_entry/user_entry2/user_entry3) is the
    // one place that *does* get PAGE_U, plus PAGE_X so U-mode can
    // actually fetch from it -- isolated to its own page(s) specifically
    // so this never shares a page with code the kernel itself needs to
    // run.
    for (paddr_t paddr = (paddr_t)__user_text_start; paddr < (paddr_t)__user_text_end;
         paddr += PAGE_SIZE) {
        map_page(kernel_page_table, paddr, paddr, PAGE_R | PAGE_X | PAGE_U);
    }

    enable_paging(kernel_page_table);
    printf("\n\npaging enabled, satp=%x\n", READ_CSR(satp));

    WRITE_CSR(stvec, (uint32_t)kernel_entry);

    // Enable supervisor timer interrupts locally (sie bit 5, STIE) and
    // arm the first one now -- neither depends on sstatus.SIE (global
    // S-mode interrupt *delivery*, enabled further below, right before
    // this function's own final yield()): sie only selects which
    // interrupt types are recognized at all, and arm_timer()'s SBI call
    // schedules a future trap condition in M-mode regardless of whether
    // S-mode is currently willing to take it. Without STIE and an armed
    // timer at all, an OS is stuck with only cooperative scheduling: a
    // thread that never calls yield() keeps the CPU forever.
    WRITE_CSR(sie, READ_CSR(sie) | (1 << 5));

    // No SSTATUS_SUM here (Step 13 used to set it): that was only ever
    // needed because kernel_entry's trap-frame push landed on the
    // U-mode thread's own PAGE_U stack. kernel_entry_from_user's
    // dedicated-kernel-stack switch (see its own comment) means S-mode
    // never touches a PAGE_U page at all now, so the one reason SUM was
    // set is gone -- removed instead of left set but unused.
    arm_timer();

    printf("\n\nHello World!\n");
    printf("1 + 2 = %d, 0x%x\n", 1 + 2, 0x1234abcd);
    // -2147483647 - 1, not a literal -2147483648, since that would first
    // parse as unary-minus applied to 2147483648 -- itself already too
    // big for a 32-bit int. Exercises the INT_MIN fix above directly.
    printf("INT_MIN = %d\n", -2147483647 - 1);
    // Exercises the unknown-specifier fix above directly: '%q' isn't one
    // of printf's own cases, so this should print the literal text
    // "%q is not a real specifier" rather than silently dropping "%q"
    // and printing only " is not a real specifier".
    printf("%q is not a real specifier\n");

    // thread_a/b/c: three threads, not two -- proving the scheduler
    // actually decides who runs next instead of two threads just
    // hardcoding each other. thread_d/e each exercise something further
    // (finite exit, trap-address diversity across a busy loop -- see
    // their own comments); the three user_launcher_entry* calls below
    // bring kernel_main's actual thread count to eight.
    thread_create(thread_a_entry);
    thread_create(thread_b_entry);
    thread_create(thread_c_entry);
    thread_create(thread_d_entry);
    thread_create(thread_e_entry);
    thread_create(user_launcher_entry);
    // A second, independent U-mode thread -- see user_launcher_entry2's
    // own comment for why one U-mode thread was never enough to actually
    // exercise kernel_entry_from_user's per-thread design.
    thread_create(user_launcher_entry2);
    // A third, exercising SYS_YIELD instead of relying only on
    // preemption -- see user_entry3's own comment for why its output
    // is expected to look different from user_entry/user_entry2's.
    thread_create(user_launcher_entry3);

    // Global S-mode interrupt delivery (sstatus.SIE) turns on only now,
    // not back when STIE/arm_timer() were set up above -- see Step 35's
    // journal entry for why the gap between those two points has to stay
    // closed. kernel_main is current_thread's placeholder (idle_thread)
    // until the yield() below hands off to whichever thread the
    // scheduler picks; nothing ever switches back to idle_thread
    // afterwards, so a timer interrupt landing anywhere in the
    // thread_create() calls above -- once at least one of them has
    // already made some thread[] slot RUNNABLE -- would have yield()
    // switch straight into that thread and strand this function's own
    // remaining work (every further thread_create() call, and this
    // yield() itself) forever.
    //
    // Checked here, not any earlier: this is the last point kernel_main
    // still cares about its own stack's integrity -- everything above
    // (the mapping loops, the thread_create() calls, every printf()) is
    // real stack-using work on it, and nothing below this line ever
    // touches it again once the yield() below hands off for good.
    check_boot_stack_canary();
    WRITE_CSR(sstatus, READ_CSR(sstatus) | (1 << 1));
    yield();

    for (;;) {
        __asm__ __volatile__("wfi");
    }
}

// OpenSBI jumps here with no stack set up -- naked + inline asm means
// this function is exactly the instructions below, nothing the compiler
// might insert (like a prologue that touches the stack before we've set
// sp to anything valid).
//
// The canary write right after is the same idea as thread_init()'s own
// (see its comment, and check_boot_stack_canary()'s below): a sentinel
// at the very bottom of this stack's fixed reservation, written before
// a single instruction of kernel_main has run, so any growth past the
// 128KB kernel.ld actually reserved for it -- unlikely for kernel_main's
// own shallow setup work, but exactly the same "latent, not yet
// reachable" gap Step 51 closed for every per-thread stack -- leaves
// unmistakable evidence instead of silently corrupting whatever .bss
// happens to sit just below __boot_stack_bottom.
__attribute__((section(".text.boot")))
__attribute__((naked))
void boot(void) {
    __asm__ __volatile__(
        "mv sp, %[stack_top]\n"
        "li t0, %[canary]\n"
        "sw t0, 0(%[stack_bottom])\n"
        "j kernel_main\n"
        :
        : [stack_top] "r" (__stack_top), [stack_bottom] "r" (__boot_stack_bottom),
          [canary] "i" (STACK_CANARY_VALUE)
    );
}
