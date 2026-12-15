# Build journal

What each step adds, why, and what actually broke while building it.

## Step 1+2: boot, SBI calls, and "Hello World"

### Boot

QEMU's `virt` machine, given `-bios <opensbi>`, starts OpenSBI in M-mode.
OpenSBI does minimal setup and jumps to S-mode at the kernel's load
address. At that point there is no valid stack yet — `boot()` in
`kernel.c` is a `naked` function containing nothing but inline assembly
that sets `sp` to `__stack_top` (computed by `kernel.ld`, 128KB above
`.bss`) and jumps to `kernel_main`. `naked` matters here: a normal
function's compiler-generated prologue might touch the stack before we've
pointed `sp` anywhere valid.

`kernel_main` immediately zeroes `.bss` (`__bss` to `__bss_end`, also from
`kernel.ld`) — the linker only reserves that space, nothing has
initialized it yet.

### SBI calls

SBI (Supervisor Binary Interface) is the RISC-V analog of a syscall, but
one level down: kernel (S-mode) asking firmware (M-mode) to do something,
via `ecall`. The legacy "Console Putchar" extension (EID `0x01`) takes one
argument (the character) in `a0` and needs no function ID. `sbi_call()`
puts the extension ID in `a7`, function ID in `a6`, and up to 6 arguments
in `a0`-`a5`, matching the C calling convention closely enough that at
`-O2` the compiler mostly just moves the *already-correctly-positioned*
function arguments straight into the `ecall`.

`putchar()` wraps that for EID 1. `printf()` (`%s`, `%d`, `%x`, `%%`) is
built on top of `putchar()` alone — more format specifiers than the talk's
own demo (which only needed `%x`), added because the upcoming trap handler
wants `%d` for `scause` and `%s` for messages, and a real minimal `printf`
isn't much more code than a hex-only one.

### The bug: QEMU jumped into non-code bytes

First build produced *zero* output — not even a crash, just silence after
the OpenSBI banner. `-d int -D trace.log` showed the real story: QEMU was
repeatedly raising an illegal-instruction trap at `epc:0x80200000` (our
kernel's supposed entry address) and never getting anywhere.

`readelf -l` explained why: the build was producing a **PIE, dynamically-
linked** executable (an `INTERP` segment requesting
`/lib/ld-linux-riscv32-ilp32.so.1`, a `DYNAMIC` segment, `.dynsym`/`.got`/
`.plt`) — Ubuntu's GCC defaults to PIE, which is completely wrong for a
freestanding kernel with no loader. That pushed the first `LOAD` segment's
address to start *before* `.text` (ELF/program headers first), and —
this was the actual surprising part — QEMU's kernel loader jumps to the
**first LOAD segment's address**, not the ELF's `e_entry` field. Once
those two addresses differ, QEMU executes whatever bytes happen to sit at
the segment's start, code or not.

Two fixes, both in `Makefile`:
- `-static -fno-pie -no-pie -Wl,--no-dynamic-linker` to kill the PIE/
  dynamic-linking segments entirely.
- `-Wl,--build-id=none` because even after that fix, a `.note.gnu.build-id`
  section was still landing *before* `.text.boot` at the segment's start
  (build-id notes get emitted early by default) — 36 bytes of ELF note
  data, decoded as instructions, is exactly the kind of thing that looks
  like an illegal instruction.

After both, `readelf -h`'s entry point and `readelf -l`'s first `LOAD`
segment address matched (`0x80200000`), and `boot` — not a stray note —
was the first thing at that address. "Hello World!" and the `%d`/`%x`
test line printed immediately.

**Verified**: `make run`'s serial output shows the OpenSBI banner followed
immediately by `Hello World!` and `1 + 2 = 3, 0x1234abcd` — confirming
boot, the stack, `.bss` zeroing, `sbi_call`, `putchar`, and `printf`'s
`%d`/`%x` paths all work together.

## Step 3: trap handler

A CPU trap (syscall, hardware interrupt, or — the case exercised here —
an invalid instruction) transfers control to whatever address is in the
`stvec` CSR. `kernel_entry` reads `scause` (why) and `sepc` (where)
directly into `a0`/`a1` and calls `handle_trap(scause, sepc)`, which
prints both and halts. No register-saving beyond that: this handler never
resumes the code that trapped, so there's nothing to restore later. RISC-V
requires `stvec` to be 4-byte aligned, hence
`__attribute__((aligned(4)))` on `kernel_entry`.

Tested by deliberately executing `unimp` — a reserved, all-zero
instruction encoding that RISC-V guarantees is always illegal — right
after the Step 2 printf calls.

**Verified**: output shows `scause=00000002` (RISC-V's standard "illegal
instruction" exception code) and `sepc=8020023e`. Cross-checked against
`objdump -d`: `8020023e` is exactly the `unimp` instruction's address,
confirming the trap fired for the right reason at the right place, not
just that *some* trap happened to occur.

## Step 4: context switching

Multiple threads sharing one CPU comes down to one mechanism: save the
CPU state of the thread giving up the CPU, restore the state of the one
taking over. "CPU state" here means just the callee-saved registers
(`ra`, `s0`-`s11` — the ones a function is contractually required to
preserve across a call); caller-saved registers need no help since the
caller already protects its own, and code/globals are shared between
threads regardless.

`switch_context(prev_sp, next_sp)` pushes those 13 words onto the
*current* stack, stashes the resulting `sp` into `*prev_sp`, then does
the exact reverse using `*next_sp`: load the incoming thread's saved
`sp`, pop the 13 words back into the same registers, `ret`. That `ret`
is the whole trick — it jumps to whatever `ra` was just popped, which for
a thread's first-ever switch is wherever `thread_init` put its entry
point.

`thread_init` has to build that 13-word frame by hand for a thread that
has never run, since `switch_context`'s restore side unconditionally pops
13 words no matter what's actually there — only slot 0 (`ra`) is
meaningful the first time; `s0`-`s11` start zeroed since nothing's read
them yet.

Two cooperative threads (`thread_a`/`thread_b`) each print one character
and immediately yield to the other, forever.

**Verified**: captured 2 seconds of serial output — the section following
`Hello World!`/the `%d`/`%x` line is 437,192 characters of exactly
`ABABAB...` (checked programmatically, not just eyeballed), followed only
by the harness's own timeout-kill message. Confirms both directions of
the switch work repeatedly (not just once) and that no register/stack
corruption creeps in over ~200k round trips.

## Step 5: scheduler

The talk itself stops at two threads directly naming each other
(`thread_a` calls `switch_context` on `thread_b` and vice versa) and
says, in closing, that this doesn't scale: a third or fourth thread has
nowhere hardcoded to hand off to, so *something* has to decide who runs
next. That something is a scheduler.

`threads[MAX_THREADS]` replaces the two named globals with a pool, each
slot tagged `THREAD_UNUSED` or `THREAD_RUNNABLE`. `thread_create(entry)`
claims the first free slot and initializes it exactly as `thread_init`
did before. `yield()` is the scheduler itself: starting just after
`current_thread`'s own slot, it scans round-robin for the next
`THREAD_RUNNABLE` thread and switches to it. Threads no longer call
`switch_context` directly or know who they're yielding to — they just
call `yield()`.

`idle_thread` stands in for `kernel_main`'s own execution before the
first `yield()` hands off to whichever thread the scheduler picks; it's
never in the pool and never selected as a destination, only ever a place
for `current_thread` to point at momentarily.

Three threads now (`thread_a`/`thread_b`/`thread_c`, printing A/B/C) —
deliberately more than the two the direct-handoff version could ever
generalize beyond.

**Verified**: over 400,000 characters of serial output following the
Step 1-2 lines are exactly `ABCABCABC...`, confirming round-robin order
across three independently-created threads holds over hundreds of
thousands of switches, not just for the first few.

(Side note on this step's own debugging: `-serial mon:stdio` -- used for
every earlier step's verification -- started silently producing zero
output when re-tested in this session, unrelated to any kernel code
change (a bare OpenSBI boot with no kernel at all also produced nothing).
Swapping to `-serial stdio -monitor none` for the verification commands
in this environment resolved it immediately. `Makefile`'s `make run`
target still uses `mon:stdio`, since it's meant for a real interactive
terminal, where that combination is standard and gives access to the
QEMU monitor via `Ctrl-A C`.)

## Step 6: preemptive scheduling via timer interrupt

Everything so far is cooperative: a thread only ever gives up the CPU by
calling `yield()` itself. The talk's own closing remarks point at what's
missing without saying it outright -- a thread that never calls `yield()`
would simply hang onto the CPU forever. Fixing that needs a hardware
timer interrupt to force a switch, tying the trap handler (Step 3) and
the scheduler (Step 5) together for the first time.

**Enabling it**: `sie` bit 5 (STIE, supervisor timer interrupt enable),
`sstatus` bit 1 (SIE, global S-mode interrupt enable), then arm the first
interrupt via the SBI legacy "Set Timer" extension (EID 0) with an
absolute `time` value read via the `time`/`timeh` CSRs (RV32 exposes the
64-bit mtimer as two 32-bit halves; `read_time()` re-checks the high half
after reading the low one to avoid catching a rollover mid-read). There's
no periodic mode — each timer interrupt has to re-arm the next one
itself.

**Full register save, and `sret`**: Step 3's trap handler only ever
panicked, so it never needed to resume anything. A timer interrupt is
different — it has to return exactly to whatever the interrupted thread
was doing, mid-instruction-sequence, not just at a function-call
boundary — so `kernel_entry` now saves all 30 non-zero, non-sp registers
(not just the 13 callee-saved ones `switch_context` cares about) and
ends with `sret` instead of halting. `handle_trap` takes a
`struct trap_frame *` matching that layout; on a supervisor timer
interrupt (`scause == 0x80000005`) it re-arms the timer and calls
`yield()`, which may switch to a completely different thread's stack.
Handling that correctly means a `switch_context` call nested *inside* a
trap frame, on the same physical stack — this only works because
`switch_context` was already written generically enough to not care what
called it.

**The bug this step actually hit**: after wiring all that up, the timer
only ever fired once in 3 seconds of runtime, not the expected ~28.
`-d int` showed why: thousands of `supervisor_ecall` traps (every
`putchar`) but only a single `s_timer` interrupt, total. RISC-V trap
entry automatically clears `sstatus.SIE` and `sret` automatically
restores it from `sstatus.SPIE` — but a *freshly created* thread's first
run never executes an `sret` at all: `switch_context`'s `ret` jumps
straight to the thread's entry point, since there's no suspended trap to
resume. The first timer interrupt (while `thread_a` was running solo)
preempted into `thread_b`'s brand-new context — which then ran with
interrupts silently still disabled from that trap, so the *next* timer
interrupt fired the hardware timer but was never delivered.

Fix: every new thread's saved `ra` now points at `thread_trampoline`
(with the real entry function stashed in the saved `s0` slot instead),
which explicitly does `csrsi sstatus, 2` before jumping to the real
entry — closing exactly the gap that skipping `sret` left open.

**Verified**: three threads (still A/B/C, still no `yield()` calls in
their bodies at all) produce output in clean, single-letter runs of
roughly 10,000-15,000 characters each, in strict `A, B, C, A, B, C, ...`
order — 29 runs matching 28 traced timer interrupts. Confirms preemption
now recurs correctly (not just once), stays fair across threads that
never cooperate, and correctly resumes a previously-interrupted thread's
exact register state each time it comes back around.

## Step 7: thread exit

Every thread so far (`thread_a`/`b`/`c`) is written as an infinite loop,
so the question of what happens when a thread's entry function actually
*returns* never came up -- but nothing stopped a thread from being written
that way, and `switch_context`'s `ret` landing in `thread_trampoline`
followed by a bare `jr s0` meant a returning entry function would fall
into whatever instructions happen to sit right after `thread_trampoline`
in memory. Not a hang, not a crash with a useful `scause` -- just silent
execution of garbage.

Fix: `thread_trampoline` now uses `jalr s0` (a call, not a tail-jump) so
`s0`'s return address is `thread_trampoline`'s own next instruction,
followed by `call thread_exit`. `thread_exit` marks the current thread's
slot `THREAD_UNUSED` and calls `yield()` in a loop -- it can't free its
own stack while still running on it, so it just gives up the CPU
permanently instead; since a `THREAD_UNUSED` slot is never selected by
`yield()`'s scan, that first `yield()` call is also the last time this
thread ever runs.

A fourth thread, `thread_d`, exists solely to exercise this path: unlike
`a`/`b`/`c` it does finite work (prints `D` five times) and returns
normally.

**Verified**: captured 3 seconds of serial output. The five `D`s appear
as exactly one contiguous run (`DDDDD`, confirmed by scanning byte
offsets, not just eyeballing) partway through the capture, and never
again afterward, while `A`/`B`/`C` keep running in the same interleaved
pattern as before for the rest of the run — confirming `thread_d` ran
once, returned through the new trampoline path without corrupting
anything, and was correctly excluded from the scheduler's rotation from
then on.

## Step 8: physical memory allocation

Every thread's stack so far has been a `uint8_t stack[THREAD_STACK_SIZE]`
array embedded directly in its `struct thread` slot — reserved in `.bss`
for all `MAX_THREADS` slots whether or not a thread is ever created in
them. That was fine as long as the only thing anyone needed memory for
*was* a thread stack; it stops being fine the moment something else
(a page table, a buffer for a driver) also needs RAM, since there's
nowhere to ask for it from.

`alloc_pages(n)` is a minimal fix: a bump allocator over a region
(`__free_ram` to `__free_ram_end`) that `kernel.ld` now reserves in the
`.bss`-and-stack tail, sized at 64MB against the 128MB QEMU is now told
to give the machine explicitly (`-m 128M`, previously left at whatever
QEMU's default happened to be — the allocator's region has to be sized
against a number that's actually guaranteed, not assumed). It never
frees, so no free-list is needed yet: nothing in this kernel has a
lifetime shorter than "forever" so far (`thread_exit` frees a *thread
slot* for `thread_create` to reuse, not the physical memory backing that
thread's stack). It zeroes what it hands out — stale bytes from OpenSBI
or an earlier boot aren't safe to hand a new thread as its stack.

`thread_init` now calls `alloc_pages(THREAD_STACK_SIZE / PAGE_SIZE)`
instead of pointing into its own embedded array, and `struct thread`
drops the array entirely. This is the allocator's first real caller, not
a toy demo bolted on beside the real code: if it handed back overlapping
or non-zeroed memory, thread stacks would corrupt each other immediately.

**Verified**: `readelf -s` confirms `__free_ram_end` (`0x84221000`) sits
comfortably below the 128MB ceiling (`0x88000000` from a `0x80000000`
base). Re-ran the same 3-second capture used to verify Step 7: `thread_d`
still prints exactly one contiguous run of 5 `D`s and exits cleanly,
`thread_a`/`b`/`c` keep interleaving correctly for the rest of the run
with no panic and no corruption — confirming stacks now allocated from
the page allocator behave identically to the previous embedded-array
ones, which is exactly what should happen when the allocation is correct.

## Step 9: virtual memory (Sv32 page tables)

Every address used so far -- code fetches, stack accesses, the pages
`alloc_pages()` hands out -- has been a physical address, straight into
RAM. That's fine for a kernel that's one flat address space, but it's
also exactly what has to stop being true before user mode can exist:
different processes need the *same* virtual address (say, where their
code starts) to mean different physical memory. Sv32 -- RV32's 2-level
page table format -- is the mechanism; it has to go in before user mode,
not after, since user mode has nothing to run in without it.

`map_page(table1, vaddr, paddr, flags)` builds one page's worth of
mapping: a 10-bit `vpn1` indexes the root table (itself exactly one
page -- 1024 4-byte PTEs) to find or lazily allocate a second-level
table, and a 10-bit `vpn0` indexes *that* to place the leaf PTE. Lazy
allocation matters here for the same reason `alloc_pages()` itself
matters: pre-allocating all 1024 possible second-level tables up front,
to cover a 4GB address space that (for this kernel) maps only ~66MB of
it, would waste far more memory than it saves.

`kernel_main` now builds one page table identity-mapping the entire
kernel image *and* the whole `alloc_pages()` range -- virtual address
equals physical address for every page mapped, deliberately, so nothing
written before this step (or since -- the thread stacks `alloc_pages()`
hands out later) has to change to keep working once translation turns
on. Mapping the *whole* free-RAM range up front, not just what's
allocated so far, is what makes that "later" safe: a thread created after
boot still gets a stack inside an already-mapped region. `enable_paging()`
writes the mode bit and root table's physical page number into `satp`,
then `sfence.vma` -- required, not optional, since the CPU is free to
have cached a translation (or the absence of one) from before the write.

**Verified**: `kernel_main` now prints `satp` right after enabling
paging: `satp=80080221`. Bit 31 set confirms Sv32 mode; the PPN field
(`0x80221`) times 4096 is `0x80221000` -- which `readelf -s` confirms is
exactly `__free_ram`, i.e. the very first page `alloc_pages()` ever
handed out (used for `kernel_page_table` itself, before any thread stack
was allocated). Re-ran the same 3-second capture again: `thread_d` still
prints exactly one contiguous run of 5 `D`s and exits cleanly, `thread_a`/
`b`/`c` keep interleaving with no panic -- confirming the kernel runs
identically with translation on, which is exactly what a correct identity
mapping should produce, and that traps (`stvec`), context switches, and
SBI calls all keep working through the switch to paged addressing.

## Step 10: per-thread `sepc`/`sstatus` (a latent scheduling bug)

While sketching out what user mode would need next, a real problem
turned up: `kernel_entry` saves and restores all 30 GPRs per thread, but
`sepc` and `sstatus` are CSRs, not GPRs -- `handle_trap` only ever reads
them into local variables, and nothing writes them back per-thread.
`sret`, at the end of `kernel_entry`, uses whatever the *hardware*
currently holds in those CSRs -- which is simply whatever the most
recent *actual* trap set them to.

That matters because `yield()` doesn't necessarily resume the thread
that just trapped. Trace: thread A traps (sepc = A's own interrupted
PC), `yield()` picks B, `switch_context` swaps onto B's stack and does a
plain `ret` -- landing back inside B's *own*, long-dormant call chain
(its earlier `yield()` → `handle_trap()` → `kernel_entry`'s tail),
entirely through ordinary C-level returns, no new hardware trap anywhere
in that unwind. By the time B's `kernel_entry` reaches its own `sret`,
the CSR `sepc` is still A's, not B's.

Confirmed with `qemu -d int`: every single `s_timer` trap, across an
unmodified capture, landed at the exact same `epc` (`0x8020014e`,
`objdump` places it right after `printf`'s SBI `ecall`). Not a
coincidence -- `thread_a`/`b`/`c`/`d`'s entire bodies live inside
`printf()`, one shared function, so *every* thread's own trap happens at
that same address anyway. The bug was real from the start; it just had
no way to become visible, since "the wrong thread's stale sepc" and
"this thread's own correct sepc" were, by construction, always equal.

Fix: `struct trap_frame` grows two fields, `sepc` and `sstatus`;
`kernel_entry` now `csrr`s both into the frame right after saving the 30
GPRs (reusing the already-saved `t0` as scratch -- its real value sits
safely in slot 3 by then) and `csrw`s them back from the frame before
restoring the GPRs and `sret`ing. Each thread's own stack now carries
its own correct values, independent of whatever the CSRs most recently
held.

**Verified**: added `thread_e`, deliberately unlike `a`/`b`/`c`/`d` --
almost all of its time is a plain busy-loop with no `printf`/`ecall` at
all, printing `E` only once every million iterations. Its own trap PC
therefore has to land somewhere genuinely different from the others.
Re-ran the trace: two distinct `s_timer` epc values now appear
(`0x80200162`, `objdump`-confirmed still inside `printf`, for
`a`/`b`/`c`/`d`; `0x802002e0`, confirmed inside `thread_e_entry`'s own
loop, for `e`) -- proof the scheduler is now resuming threads at their
*own* trap-time PC, not silently reusing whichever thread trapped most
recently. 3-second capture: no panic, `thread_d` still exits cleanly
after exactly 5 `D`s, and `A`/`B`/`C`/`E` all keep interleaving
correctly for the rest of the run.

## Step 11: user mode and syscalls

Everything so far runs in S-mode. Sv32 (Step 9) exists specifically to
make U-mode possible, and Step 10's fix specifically removes the one
thing that would have made a U-mode thread unsafe to preempt and resume
through the existing scheduler. This step is the payoff: an actual
U-mode thread.

**The mechanism**: `enter_user_mode(entry, user_sp)` is a one-way trip,
the same shape as `thread_trampoline`'s jump into a brand-new thread,
just crossing a privilege boundary instead of a function-call one --
write `sepc` (where `sret` lands), clear `sstatus.SPP` (which privilege
`sret` drops into -- 0 is U), set `sstatus.SPIE` (restored into `SIE` by
that same `sret`, or this thread would run in U-mode permanently
un-preemptible), point `sp` at a separate user stack, `sret`.

**The syscall convention is ours, not SBI's.** U-mode's `ecall` traps
straight to *this* kernel (OpenSBI's `medeleg` delegates "environment
call from U-mode", cause 8, down to S-mode) -- it never reaches M-mode
at all, so `sbi_call()` itself is simply unusable from U-mode. `handle_trap`
dispatches on `f->a3` (syscall number) with one implemented so far,
`SYS_PUTCHAR`, reading the character from `f->a0`. `ecall` doesn't
advance `pc` on its own, so the handler sets `f->sepc = sepc + 4` --
written into the *frame*, not the live CSR, since Step 10 means
`kernel_entry` now restores `sepc` from there.

**The bug this step actually hit**: the first attempt gave *every*
mapped page -- kernel code included -- `PAGE_U`, reasoning that real
per-process isolation was a problem for a later step. The kernel never
even reached its own first `printf` after enabling paging: `qemu -d int`
showed an `exec_page_fault` at `0x80200000` (the kernel's own entry
point), forever, with firmware re-jumping to `Domain0 Next Address`
(also `0x80200000`) each time and faulting again immediately. The actual
rule, independent of `sstatus.SUM` (which only governs S-mode
loads/stores): **S-mode can never execute an instruction fetched from a
page with `PAGE_U` set, full stop.** Marking the kernel's own code
`PAGE_U` meant the kernel could no longer execute itself the instant
translation turned on.

Fix: `PAGE_U` only goes on the specific pages that need it.
`user_entry`'s code gets a dedicated, page-aligned linker output section
(`.text.user`, with `__user_text_start`/`__user_text_end`) specifically
so it can never end up sharing a page with code the kernel itself runs
-- `kernel.ld`'s main `.text` was narrowed from `*(.text .text.*)` to
`*(.text)` so its wildcard can't sweep `.text.user` in first. The user
stack (allocated at runtime via `alloc_pages()`, so it can't be handled
in the linker script) gets a second, explicit `map_page()` call adding
`PAGE_U` just to that range. Everything else the main identity-map loop
covers keeps the Step 9 flags, unchanged (`PAGE_R | PAGE_W | PAGE_X`, no
`U`).

**Verified**: 3-second capture, no panic. `qemu -d int` shows 80,192
`user_ecall` (cause 8) events, every one at `epc=0x80201006` --
`objdump`-confirmed as `user_entry`'s own `ecall` instruction -- and the
serial output has exactly that many `U`s. `s_timer` events now show
*three* distinct epc values: `0x80200162` (inside `printf`, for
`a`/`b`/`c`/`d`), `0x802002e0` (inside `thread_e`'s loop), and
`0x8020100a` (inside `user_entry`'s own loop, right after its `ecall`) --
confirming the U-mode thread genuinely gets caught by the timer mid-loop
and correctly resumes in U-mode afterward, not just that its syscalls
work. `thread_d` still exits cleanly after exactly 5 `D`s; `A`/`B`/`C`/`E`
keep interleaving correctly for the whole run.

No real isolation yet -- one page table, shared by every thread, kernel
and user alike; a U-mode thread could still read or write any *other*
page that happens to lack `PAGE_U` just by having the kernel map it that
way, since nothing stops `map_page()` from being called against the same
table for anything. Per-process page tables are the next thing this
design was always leaving for later, not a gap found by accident this
time.

## Step 12: `SYS_EXIT`

Step 11's `user_entry` only ever looped forever -- there was no way for
a U-mode program to actually finish. The same question already has an
answer on the kernel-thread side: `thread_exit()` (Step 7), reached when
a thread's entry function returns. A U-mode program has no C-level
"return into the kernel" to hook, so it needs a syscall instead, but the
destination is the same function: `SYS_EXIT`'s case in `handle_trap`
just calls `thread_exit()` directly. `current_thread` is still whichever
thread issued the `ecall` (nothing switches it before this point), so
`thread_exit()` frees exactly that thread's slot and never returns, the
same way it does when reached from `thread_trampoline`'s `call` after a
kernel thread's own entry function returns.

`user_entry` now prints `U` a fixed 5 times (mirroring `thread_d`'s
pattern from Step 7 exactly) and then calls `SYS_EXIT`, instead of
looping forever.

**Verified**: 5-second capture, no panic. Serial output has exactly one
contiguous run of 5 `U`s, same shape as `thread_d`'s 5 `D`s, never
repeating afterward. `qemu -d int` shows exactly 6 `user_ecall` events
total across the whole capture -- 5 at `epc=0x80201008`
(`SYS_PUTCHAR`'s `ecall`) and exactly 1 at `epc=0x80201014`
(`SYS_EXIT`'s, a different instruction address, confirming it's a
genuinely separate call) -- and not one more after that, confirming the
thread actually stopped rather than merely going quiet. `A`/`B`/`C`/`E`
keep running correctly for the rest of the capture, same as every step
since Step 7.

## Step 13: `sstatus.SUM` (found reviewing Step 11/12, not by a visible failure)

Nothing was broken when this step started -- it came from re-reading
Step 11's own reasoning rather than from a crash. That comment claimed
`PAGE_U` only ever restricts *execution* in S-mode, never load/store,
since only `PAGE_X` governs that. True for U-mode, false for S-mode: the
RISC-V privileged spec also gates S-mode *loads and stores* to a
`PAGE_U` page behind `sstatus.SUM` ("permit Supervisor User Memory
access") -- SUM=0 means those accesses fault too, not just execution.

That should matter a lot here: `kernel_entry`'s very first instructions
on any trap push the 32-word frame onto whatever `sp` currently is, and
for a U-mode thread that's the `PAGE_U`-marked user stack `user_launcher_entry`
mapped (Step 11) -- no sscratch-based kernel-stack switch exists yet, a
gap already called out in that step's journal entry. Checking
`sstatus` directly after `enable_paging()` showed `SUM` reading back
`0` -- never set anywhere in this kernel -- and yet Step 11 and Step
12's own verification both passed repeatedly, with the trap frame
pushed and popped from that exact stack dozens of times. QEMU's RV32
model simply isn't enforcing the SUM check here, at least not in this
configuration.

Not something to leave relying on an emulator's leniency: fixed by
setting `sstatus.SUM` once in `kernel_main`, alongside the existing
`SIE` setup, before any thread (kernel or user) ever runs.
`enter_user_mode`'s clear/set of `SPP`/`SPIE` only ever touches those
two bits (`and`/`or` against a mask, not a wholesale overwrite), so
`SUM` -- set once, globally, before it matters -- survives into every
thread's own saved `sstatus` through Step 10's per-thread save/restore
untouched, including a thread that's currently running in U-mode.

**Verified**: a temporary debug print showed `sstatus` reading back
`0x80006000` (bit 18 clear) right after `enable_paging()`, before the
fix; `0x80046002` (bit 18 set) right after the new `WRITE_CSR`, after
it -- confirming the write actually lands, not just that the code
compiles. Re-ran the full Step 12 verification afterward: no panic,
`thread_d` and `user_entry` each still produce exactly one clean run of
5 characters (`DDDDD`, `UUUUU`), and `A`/`B`/`C`/`E` keep interleaving
correctly -- confirming the fix changes nothing observable (as it
shouldn't, since nothing was failing), just makes the one access this
kernel actually depends on -- S-mode's own trap-frame push onto a
U-mode thread's stack -- correct by the spec rather than correct by
coincidence of which emulator happens to be running it.

## Step 14: `current_thread - threads` (another review-found issue)

Same kind of find as Step 13 -- not a crash, a second pass over
`yield()` with Step 13's "correct by spec, not by luck" question in
mind. `int current_index = (int)(current_thread - threads);` subtracts
two pointers to compute where `current_thread` sits in the pool -- but
the very first call, from `kernel_main`, has `current_thread ==
&idle_thread`, a *separate* global, not an element of `threads[]`. The
C standard only defines pointer subtraction between pointers into the
same array (or one past its end); subtracting pointers to two unrelated
objects is undefined behavior, not just "a negative number that happens
to fall out of the math." The existing comment already knew the result
needed to land out of range for the loop below to behave -- it just
didn't notice that *getting* that value was itself the undefined part.

Fix: compare addresses instead of subtracting them for the one case
that isn't actually an array access -- `(current_thread == &idle_thread)
? -1 : (int)(current_thread - threads)`. Pointer *comparison* between
any two pointers is always well-defined, so this produces the exact
same `-1` the old code relied on, by a route the standard actually
permits, and the subtraction itself now only ever executes when
`current_thread` genuinely does point into `threads[]`.

**Verified**: no behavior to change (same value, different route to
it), so verification is that nothing broke -- re-ran the full QEMU
capture: no panic, `thread_d`/`user_entry` each still produce exactly
one clean run of 5 characters, `A`/`B`/`C`/`E` keep interleaving
correctly.

## Step 15: `printf`'s `%d` and `INT_MIN` (a third review-found issue)

A third pass, same question as Steps 13-14: is this correct by the
language's rules, or correct by luck? `printf`'s `%d` case negates a
negative `value` to get its magnitude: `magnitude = (unsigned)(-value);`.
For `value == INT_MIN`, `-value` is signed overflow -- `INT_MIN`'s
magnitude (2147483648) doesn't fit in an `int`, and `int` has no
"wrap around" defined for overflow the way unsigned types do. No
caller in this kernel happens to pass `INT_MIN` today, so nothing was
visibly broken; it's a latent bug in a function every future `printf`
call trusts.

Fix: skip the signed negation entirely. `0u - (unsigned)value` gets the
exact same magnitude through unsigned arithmetic alone -- converting a
negative `int` to `unsigned` and subtracting are both modular
operations the standard defines completely, for every possible `int`
value including `INT_MIN`, unlike negating a signed `int`.

**Verified**: added a one-off `printf("INT_MIN = %d\n", -2147483647 - 1)`
call (written that way, not as a literal `-2147483648`, since that
token would first parse as negating `2147483648` -- already too big
for an `int` before the fix even applies) right after the existing
`1 + 2 = ...` sanity line. Output: `INT_MIN = -2147483648`, exactly
correct, no panic. Re-ran the full capture afterward: `thread_d`/
`user_entry` still each produce exactly one clean run of 5 characters,
`A`/`B`/`C`/`E` keep interleaving correctly.

## Step 16: `__stack_top` wasn't 16-byte aligned (a fourth review-found issue)

A fourth pass, this time over `kernel.ld` rather than `kernel.c`. The
RISC-V calling convention requires `sp` to be 16-byte aligned at
function entry -- not just word-aligned -- and `boot()` loads
`__stack_top` straight into `sp` before jumping into `kernel_main`, a
perfectly ordinary (non-naked) C function. `kernel.ld` computed
`__stack_top` as `ALIGN(4)` plus a 128KB reservation. 128KB is itself a
multiple of 16, so it preserves whatever alignment the *base* already
had -- and that base is only guaranteed 4-byte aligned, which leaves
`__stack_top`'s alignment mod 16 basically up to how big `.bss` happens
to be on any given build.

`readelf -s` on the actual build confirmed it: `__stack_top` =
`0x8022241c`, which is `12 mod 16`, not `0`. Every kernel thread's own
stack top (from `thread_init`, built on `alloc_pages()`'s page-aligned
output) was already correctly 16-aligned -- this was specifically the
one-time boot stack that wasn't, and it's used exactly once, for
exactly one function entry (`kernel_main`), which is exactly why it
went unnoticed: nothing in this kernel allocates large aligned stack
objects or uses atomics/SIMD that would actually break visibly on a
4-byte-off stack.

Fix: align the *base* to 16 instead of 4 before reserving the 128KB,
so adding a multiple of 16 can't un-fix what alignment already held.

**Verified**: `readelf -s` after the fix: `__stack_top` =
`0x80222420` -- `0 mod 16`. Re-ran the full capture: no panic,
`INT_MIN = -2147483648` still prints correctly, `thread_d`/`user_entry`
each still produce exactly one clean run of 5 characters, `A`/`B`/`C`/`E`
keep interleaving correctly.

## Step 17: `sfence.vma` was missing a `memory` clobber (a fifth review-found issue)

A fifth pass, this time over `enable_paging()`. `sfence.vma`'s entire
purpose is a fence on memory translation -- it exists specifically to
tell the CPU "stop trusting cached translations (or their absence) from
before this point." The inline asm wrapping it,
`__asm__ __volatile__("sfence.vma");`, had no clobber list at all, which
means *the compiler* was never told the equivalent thing: nothing stopped
it from treating this asm as having no effect on memory and reordering,
hoisting, or caching real loads/stores across it, which is exactly the
kind of reordering the fence exists to prevent. `enable_paging()` is a
small, ordinary (non-naked) C function, which -O2 is free to inline into
`kernel_main` -- at which point whatever memory operations surround the
call site are fair game for the optimizer to shuffle across this asm
unless it's told not to.

Fix: add `"memory"` to the clobber list -- `"sfence.vma" ::: "memory"` --
so the compiler treats it as an opaque barrier on memory accesses, the
same way `sbi_call()`'s `ecall` already does (it has `"memory"` in its
own clobber list, which is exactly why that one was never a candidate
for this kind of issue).

**Verified**: no behavior to change by design (the fence's actual runtime
effect is unchanged; only what the *compiler* is allowed to assume around
it changes), so verification is that nothing broke: no panic,
`paging enabled, satp=80080223` and `INT_MIN = -2147483648` both still
print correctly, `thread_d`/`user_entry` each still produce exactly one
clean run of 5 characters, `A`/`B`/`C`/`E` keep interleaving correctly.

## Step 18: `READ_CSR`/`WRITE_CSR` were missing the same `memory` clobber

Step 17 fixed one specific instance of a missing `memory` clobber;
this is the same finding generalized to where it actually lives. Every
`csrr`/`csrw` in this kernel -- `sie`, `sstatus`, `sepc`, `scause`,
`satp`, `stvec`, `time`, `timeh` -- goes through the `READ_CSR`/
`WRITE_CSR` macros, and neither had a `memory` clobber either. Exactly
the same risk Step 17 described: nothing stops the compiler from
treating a `csrr`/`csrw` as having no effect on memory and reordering
ordinary loads/stores across it, which matters most for exactly the
case Step 17 called out -- a small function built around one of these
macros (like `enable_paging()`) getting inlined into its caller.

Before committing to this as "the" fix for the day, checked whether it
was just a theoretical nicety: added the clobber, rebuilt, and diffed
`objdump -d` output for `kernel_main`, `handle_trap`, `enable_paging`,
`arm_timer`, `read_time`, and `thread_create` against the unpatched
build. Identical in every case -- for this specific, small codebase,
GCC already wasn't reordering across these calls (the same turned out
to be true re-checking Step 17's own `sfence.vma` fix: identical
`enable_paging` disassembly with or without that clobber too). Not
proof the gap is harmless in general, only that neither fix changes
today's generated code -- which is exactly the same category Step 13
(`sstatus.SUM`), 14 (pointer UB), and 15 (`printf`'s `INT_MIN`) already
fall into: correct by the rules, not currently exploited by this
specific compiler and this specific code, which is precisely why fixing
it now instead of waiting for it to actually misbehave is the point.

Fix: add `"memory"` to both macros' clobber lists, same pattern as
Step 17.

**Verified**: 5-second QEMU capture, no panic, `paging enabled,
satp=80080223` and `INT_MIN = -2147483648` both print correctly,
`thread_d`/`user_entry` each still produce exactly one clean run of 5
characters, `A`/`B`/`C`/`E` keep interleaving correctly -- identical
behavior to before, as expected.

## Step 19: split `kernel.c` into `kernel.h` + `kernel.c`

Eighteen steps of incremental additions had left every type, macro,
struct, and function in one ~870-line file -- not a bug, but by now a
real readability cost: seeing "the shape of the kernel" meant scrolling
the whole thing. Asked whether this project could draw on its own
reference material for a refactor, the obvious first place to check was
[*Operating System in 1,000 Lines*](https://github.com/nuta/operating-system-in-1000-lines)
itself (already cited in README.md) -- its finished form doesn't stay
one file either: it splits into `kernel.h`/`kernel.c`, `common.h`/
`common.c` (code shared between kernel and user space), and `user.h`/
`user.c`. This kernel's `user_entry` is a tiny naked-asm blob with no C
code of its own, so there's nothing yet that would make a `common.*`
split meaningful -- but the `kernel.h`/`kernel.c` split, separating
*what exists* from *how it works*, applies directly and immediately.

Mechanical, not a design change: every type, `#define`, `struct`, and
function prototype moved into `kernel.h`; `kernel.c` keeps only
implementations (and the comments explaining *why*, which stay next to
the code they explain rather than getting duplicated into the header).
`Makefile` gained `kernel.h` as an explicit dependency so editing it
triggers a rebuild.

**Verified**, more rigorously than "it still boots": built both the
pre-refactor and post-refactor trees, then compared `.text`,
`.text.user`, `.rodata`, and `.data` byte-for-byte via
`objcopy -O binary --only-section=... | md5sum` -- identical in all
four, not just "close." That's stronger than a behavioral QEMU
re-test, but ran the full one anyway: no panic, `paging enabled,
satp=80080223` and `INT_MIN = -2147483648` both print correctly,
`thread_d`/`user_entry` each still produce exactly one clean run of 5
characters, `A`/`B`/`C`/`E` keep interleaving correctly.

## Step 20: `kernel.h` had no include guard

A small gap left over from splitting the header out in Step 19: nothing
stopped `kernel.h` from being included twice (or, had a future split
added a second file including it, redefining every type, macro, and
struct in it) -- there was no `#ifndef`/`#define`/`#endif` guard at
all. With only `kernel.c` including it, this has zero effect today; it
matters the moment a second translation unit (the `common.c`/`user.c`
split this project's reference project uses, and that Step 19's own
journal entry noted this kernel doesn't need yet) ever includes it
too.

Fix: wrapped the whole header in a standard `#ifndef KERNEL_H` /
`#define KERNEL_H` / `#endif` guard.

**Verified**: no behavior to change (today's build has exactly one
translation unit, so the guard is inert either way) -- rebuilt and ran
the same QEMU capture: no panic, `paging enabled, satp=80080223` and
`INT_MIN = -2147483648` both print correctly, `thread_d`/`user_entry`
each still produce exactly one clean run of 5 characters, `A`/`B`/`C`/`E`
keep interleaving correctly.

## Step 21: two small leftovers from Steps 18-19

Two genuine, minor things, not invented ones. First: `Makefile` had
defined `OBJCOPY = riscv64-linux-gnu-objcopy` since early on, and
nothing has ever actually used it -- dead configuration, not a tool
this build needs. Second, and more worth fixing: `kernel.h`'s comment
on `READ_CSR`/`WRITE_CSR` says "see kernel.c's definitions for why" --
but Step 19's split moved both macros' *only* definition into
`kernel.h` itself; there's no separate implementation in `kernel.c` for
that comment to actually be pointing at. A stale cross-reference left
over from drafting the comment before deciding where the macros would
end up living.

Fix: removed the unused `OBJCOPY` line, and rewrote the comment to
explain the `memory` clobber inline (matching Step 17/18's own
reasoning) with a correct pointer to this journal instead of a
nonexistent `kernel.c` definition.

**Verified**: no behavior to change (a Makefile variable and a
comment, neither touching generated code) -- rebuilt and ran the full
QEMU capture: no panic, `paging enabled, satp=80080223` and
`INT_MIN = -2147483648` both print correctly, `thread_d`/`user_entry`
each still produce exactly one clean run of 5 characters, `A`/`B`/`C`/`E`
keep interleaving correctly.

## Step 22: a dedicated kernel stack for U-mode traps (`sscratch`)

A real gap, not a cosmetic one, called out since Step 11's own journal
entry and worked around rather than fixed by Step 13's `sstatus.SUM`:
`kernel_entry` pushes its 32-word trap frame onto whatever `sp` already
is, and for `user_entry` (the one U-mode thread) that's the
`PAGE_U`-marked user stack `user_launcher_entry` mapped -- not a kernel
stack. SUM made that *legal* (S-mode is allowed to touch a `PAGE_U`
page with it set), but a U-mode program's own stack still isn't a place
the kernel should be building its own trap state on top of.

The standard fix -- swap to a dedicated kernel stack via `sscratch` the
moment a trap arrives -- ran into a real obstacle the first time this
was attempted: `kernel_entry`'s existing frame already uses all 30
non-`sp` GPRs, leaving no spare register to juggle "which case is this"
or "what value to restore into `sp`" during the save/restore sequence.
Unconditionally swapping via `csrrw sp, sscratch, sp` on *every* trap
doesn't need that register at all, as it turns out -- the original `sp`
simply sits in `sscratch` until it's convenient to store, and gets
`lw`'d straight back into `sp` at the very end, no GPR involved either
way -- but it does need somewhere safe to swap *to*, and a single global
answer (today's own `kernel_entry` behavior, reused for every trap) is
exactly wrong for a kernel thread like `thread_a`: those threads keep
real, variable-depth C call stacks alive *across* `yield()` calls, so
unconditionally resetting `sp` to a fixed "stack top" on every trap
would silently overwrite whatever that thread was still using, the
moment its actual depth happened to be shallower than one frame.

So the swap only applies to traps that genuinely come from U-mode,
where there's no such risk -- a U-mode thread never uses S-mode stack
depth between traps, so starting fresh from its own dedicated stack's
top is always safe. Rather than detect that case at runtime inside a
single trap handler (the register-pressure problem all over again,
just moved), `stvec` now picks between two separate, unconditional
entry points: `kernel_entry` (unchanged) for anything trapping while
already in S-mode, and a new `kernel_entry_from_user` for U-mode traps,
which does the `sscratch` swap and saves the original `sp` into one
extra frame slot (beyond `struct trap_frame`'s own 32, using the exact
same "save the real register first, then reuse it as scratch" trick
`kernel_entry` already uses for `sepc`/`sstatus`) so it can be restored
with a plain `lw sp, ...` instead of an `addi` at the very end.

Each thread now carries its own `stack_top` (the same buffer
`thread_init` already allocates for `switch_context`, just also usable
as a trap stack once a thread stops using it for anything else) and
`trap_vector` (which of the two entry points its own traps should use).
`yield()` writes both -- `sscratch` and `stvec` -- for whichever thread
it's about to dispatch, on every switch: that's the only place a
thread's own choice of entry point can be *restored* after dispatching
to some other thread in between, and the only place that has to run
before control actually reaches the dispatched thread's code.
`user_launcher_entry` updates its own thread's `trap_vector` before
calling `enter_user_mode`, and `enter_user_mode` itself -- after
disabling interrupts for the rest of the transition, so a timer
interrupt can't land between the user stack becoming live and `stvec`
pointing at the handler that assumes it has -- sets the live `stvec`
CSR to match, right before the `sret` that actually drops to U-mode for
the first time.

With the trap frame no longer landing on a `PAGE_U` page at all,
`sstatus.SUM` (Step 13) has nothing left to permit -- removed, along
with the now-unused `SSTATUS_SUM` macro, rather than left set for a
reason that no longer exists.

**Verified**: rebuilt and ran an 8-second QEMU capture (longer than the
usual check, specifically to catch anything that only shows up after
many preemptions of the U-mode thread). No panic; `thread_d` and
`user_entry` each still produce exactly one clean, contiguous run of 5
characters (`DDDDD`, `UUUUU`); `A`/`B`/`C`/`E` interleave correctly
across 80 separate preemption transitions in that one run, not just
once at the start. Also confirmed by temporarily reverting the change
and comparing: the same capture-and-count method against today's
`main` showed the identical shape (one clean `DDDDD`/`UUUUU` run each,
ongoing `A`/`B`/`C`/`E` interleaving), ruling out a pre-existing
artifact of the test method itself before trusting the post-fix result.

## Step 23: `kernel_entry_from_user` left `sscratch` stale after any trap that didn't yield

Found reviewing Step 22's own code the day after writing it, not by a
visible failure -- same pattern as Step 13. That function's prologue
swaps `sp`/`sscratch` unconditionally (`csrrw sp, sscratch, sp`), which
leaves `sscratch` holding the *trapped-from* sp (needed later, saved to
the frame's own extra slot) instead of this thread's `stack_top` --
exactly the value the *next* trap's prologue needs it to hold. The only
place that ever wrote `stack_top` back into `sscratch` was `yield()`,
on a dispatch. That's fine for a timer interrupt (`handle_trap` always
calls `yield()` for one), but `SYS_PUTCHAR` -- the far more common case,
five calls out of six for `user_entry` -- returns straight from
`handle_trap` without ever touching `yield()`, so `kernel_entry_from_user`
itself would `sret` with `sscratch` left wrong for whatever trap comes
next.

Invisible yesterday because `user_entry` never moves its own `sp`
between `ecall`s: the stale value `sscratch` was left holding (this
trap's own trapped-from sp) happens to equal the *next* trap's real sp
too, so the swap still (accidentally) produces a usable address --
just the wrong *kind* of address, landing the next frame 33 words below
the user's own stack pointer instead of below `stack_top`. Confirmed
directly: a temporary debug print of the trap-frame pointer itself
(`f`, not `sscratch`, since reading `sscratch` from C happens after the
same trap's own prologue has already repurposed it) showed
`stack_top - 132` on the first `SYS_PUTCHAR` trap (set correctly by
`yield()`'s dispatch) but a different, wrong address on every one
after it; commenting out just the two-instruction fix below reproduced
that wrong address exactly, putting the question beyond doubt before
trusting the fix.

Fix: `kernel_entry_from_user`'s epilogue now recomputes `stack_top`
from `sp` itself (`sp` at that point is still the frame's base, i.e.
`stack_top - 33` words, so `addi t0, sp, 4*33` recovers it exactly) and
writes it back to `sscratch`, unconditionally, right before the GPR
restore -- using `t0` as scratch the same way the prologue already
does for `sepc`/`sstatus`, since its real saved value isn't reloaded
until afterward. This re-establishes the invariant on *every* return
path out of this function, not just the one that happens to run
`yield()`.

**Verified**: the same debug-print method as above, this time with the
fix in place -- all five `SYS_PUTCHAR` traps now show the frame pointer
at the correct `stack_top - 132` (`0x80240f7c` against
`stack_top = 0x80241000`), not just the first one. Removed the debug
print, rebuilt clean, and ran a 10-second QEMU capture: no panic,
`thread_d`/`user_entry` each still produce exactly one clean run of 5
characters, `A`/`B`/`C`/`E` interleave across 100 separate preemption
transitions in that run.

## Step 24: factored out `kernel_entry`/`kernel_entry_from_user`'s duplicated register list

Not a bug -- a cleanup, asked for directly rather than found while
hunting for one. The two functions save/restore the exact same 30
registers at the exact same stack offsets (60 lines each, 120 total);
only what happens around that -- which stack, what else gets saved --
actually differs between them. That duplication is exactly the shape
of risk Step 23 just ran into: two near-identical blocks that can drift
out of sync with each other without either one looking wrong on its
own.

Fix: pulled the shared `sw`/`lw` sequences into `SAVE_ALL_GPRS` and
`RESTORE_ALL_GPRS`, two C preprocessor macros defined once, right
before `kernel_entry`, and `#undef`'d right after `kernel_entry_from_user`
since nothing else uses them. Adjacent string literals concatenate at
compile time, so each macro expands inline into its caller's own
`__asm__` template exactly as if the 30 lines had been written out by
hand -- no runtime indirection, no new instructions, just one source of
truth instead of two.

**Verified**: compared `.text`, `.text.user`, `.rodata`, and `.data`
section contents via `objcopy --only-section` + `md5sum` before and
after -- all four hashes identical, confirming the generated code
didn't change at all (as a pure refactor shouldn't). Rebuilt clean and
ran a 10-second QEMU capture anyway: no panic, `thread_d`/`user_entry`
each still produce exactly one clean run of 5 characters, `A`/`B`/`C`/`E`
keep interleaving.

## Step 25: README's `sstatus.SUM` bullet described code that no longer exists

A documentation bug, not a code one -- but a real one, the same class
as Step 21's stale comment. Step 13 added a "What's implemented" bullet
for `sstatus.SUM`, written in the present tense ("set correctly... —
S-mode needs it to read/write a `PAGE_U` page, which `kernel_entry`'s
own trap-frame push does"). Step 22 then deleted that exact mechanism
-- the `WRITE_CSR(sstatus, ... | SSTATUS_SUM)` call, the macro, and the
PAGE_U trap-frame push it was describing -- and documented the removal
correctly in its *own* bullet and journal entry, but never went back to
fix the older bullet this made false. `grep -rn SUM` across the whole
tree turned it up: every other hit was already past tense or clearly
historical; this one still asserted a current fact about code that's
been gone for three days.

Fix: reworded the bullet to say what actually happened -- SUM was
needed, then superseded once Step 22 removed the one reason it existed
-- and marked it explicitly as historical rather than silently leaving
it to contradict the Step 22/24 bullets sitting right below it.

**Verified**: `grep -rn SUM` across `kernel.c`, `kernel.h`, `README.md`,
and `docs/JOURNAL.md` again after the edit -- every remaining
occurrence is now either in this journal's own past-tense account or
correctly marked superseded; nothing still claims SUM is set. No code
changed, so no rebuild or QEMU run was needed.

## Step 26: a second, independent U-mode thread

Not a bug, not a refactor -- a genuinely missing feature, in the same
spirit as "three kernel threads, not two" from early on: proving a
mechanism generalizes by actually running it more than once, instead
of resting on reasoning about a single instance. Since Step 11,
exactly one U-mode thread (`user_launcher_entry`/`user_entry`) has ever
existed. That meant Step 22's per-thread `stack_top`/`trap_vector`
design -- the whole point of which is that *each* U-mode thread gets
its own dedicated kernel stack and its own `sscratch`/`stvec` values,
restored correctly by `yield()` on every dispatch -- has only ever been
checked by reading the code carefully, never by actually putting two
independent instances of it in front of the scheduler at once and
watching them get preempted, interleaved, and resumed independently.

Added `user_entry2`/`user_launcher_entry2`: the exact same shape as
`user_entry`/`user_launcher_entry`, printing `'V'` instead of `'U'`,
launched as its own thread (the 7th of `MAX_THREADS`'s 8 slots) with
its own separately-allocated user stack and its own dedicated kernel
stack via `thread_init`. Nothing about `kernel_entry_from_user`,
`yield()`, or `enter_user_mode` needed to change -- if the per-thread
design from Step 22/23 were actually broken (say, if `stack_top` or
`trap_vector` were accidentally shared instead of per-thread fields),
this is exactly the kind of addition that would have exposed it, by
giving two U-mode threads' traps a real chance to interleave with each
other instead of just with kernel threads.

**Verified**: rebuilt and ran a 10-second QEMU capture. No panic;
`thread_d`, `user_entry`, and `user_entry2` each produce exactly one
clean, contiguous run of 5 characters (`DDDDD`, `UUUUU`, `VVVVV`);
`A`/`B`/`C`/`E` interleave correctly across 100 preemption transitions.
Confirmed the two U-mode threads' output didn't merge or corrupt each
other's runs (`UUUUU` and `VVVVV` each stayed a single unbroken block,
appearing back-to-back once both got scheduled, not interleaved
character-by-character) -- which is exactly what would fail first if
their per-thread state were shared instead of independent.

## Step 27: `user_launcher_entry`/`user_launcher_entry2` shared real duplicated logic

Found reviewing Step 26's own code the next day, not by a visible
failure -- same pattern as Step 23/25. Adding `user_launcher_entry2`
meant writing out `user_launcher_entry`'s entire body a second time,
verbatim except for which `entry` function got passed to
`enter_user_mode`: setting `trap_vector`, allocating the user stack,
mapping it `PAGE_U`. Unlike `user_entry`/`user_entry2` (tiny,
intentionally-duplicated demo bodies, same spirit as `thread_a`/`b`/`c`),
this was real logic -- four meaningful lines, not two -- duplicated
wholesale instead of parameterized, exactly the shape of risk Step 24
factored out of `kernel_entry`/`kernel_entry_from_user` for the same
reason: two near-identical blocks that can drift out of sync without
either one looking wrong on its own.

Fix: pulled the shared body into `launch_user_program(void (*entry)
(void))`, taking the one thing that actually varies as a parameter.
`user_launcher_entry`/`user_launcher_entry2` are now one line each.

**Verified**: rebuilt clean (no new warnings) and ran a 10-second QEMU
capture: no panic; `thread_d`, `user_entry`, and `user_entry2` each
still produce exactly one clean run of 5 characters (`DDDDD`, `UUUUU`,
`VVVVV`); `A`/`B`/`C`/`E` interleave correctly across 83 preemption
transitions. Unlike Step 24's macro extraction, this is a real C-level
restructuring (a new function call, not a textual macro expansion), so
byte-identical generated code isn't the right bar here -- behavior
unchanged is, and it is.

## Step 28: `SYS_YIELD` -- a U-mode program can give up the CPU voluntarily

A genuine missing feature, not a bug: every U-mode thread so far
(`user_entry`/`user_entry2`) only ever gives up the CPU by being
preempted -- there was no way for one to cooperate with the scheduler
the way a kernel thread (`thread_a`/`b`/`c`, calling `yield()` directly)
always could. `yield()` itself needed no changes at all: it's already
correct to call from inside `handle_trap` on `f`'s own dedicated kernel
stack (`kernel_entry_from_user`, Step 22/23) regardless of *why*
`handle_trap` was entered -- a timer interrupt (the existing call,
`handle_trap`'s `SCAUSE_SUPERVISOR_TIMER_INTERRUPT` branch) and a
voluntary `ecall` are both just "control is in `handle_trap` right
now," indistinguishable to `yield()` itself.

Added `SYS_YIELD` (3): `handle_trap`'s ecall switch gains one more
case, calling the exact same `yield()`, then falling through to the
same `f->sepc = sepc + 4` every other syscall case already relies on
to skip the `ecall` instruction on return.

Proving it actually transfers control (not just that it compiles and
doesn't crash) needed a program that *uses* it, but `user_entry`/
`user_entry2` were the wrong place to add that: their whole value as a
verification tool is printing exactly 5 characters as a single,
uninterrupted block, every run, which every step since Step 22 checks
for. Deliberately yielding mid-loop would have broken that invariant,
not exercised it cleanly. Added a third program instead -- `user_entry3`
-- that calls `SYS_YIELD` after every `SYS_PUTCHAR`, printing `'W'`.
Its signature is the *opposite* of `user_entry`/`user_entry2`'s: each
`'W'` landing on its own, separated by whatever else was runnable, is
exactly what proves the syscall worked -- a `WWWWW` block would mean
`SYS_YIELD` silently did nothing.

**Verified**: rebuilt clean and ran a 10-second QEMU capture. No panic;
`thread_d`, `user_entry`, and `user_entry2` still produce their usual
single clean run of 5 (`DDDDD`, `UUUUU`, `VVVVV`) -- confirming
`SYS_YIELD` existing at all didn't change their behavior. `user_entry3`'s
5 `'W'`s came out as 5 *separate* single-character occurrences
(`[1, 1, 1, 1, 1]`, not `[5]`), each one directly bordered by another
thread's output (`...EEEEEWAAAAA...`, repeated) -- the scheduler
genuinely ran something else between every single `SYS_YIELD` call,
confirming the syscall transferred control rather than silently
returning. `A`/`B`/`C`/`E` kept interleaving correctly throughout.

## Step 29: three stale `user_entry`-singular comments, after Steps 26/28 added siblings

Found reviewing a part of the codebase the last several days' reviews
hadn't touched closely -- `kernel.ld` and the extern declarations in
`kernel.h` -- rather than the U-mode/scheduler code every recent step
has been circling. Three comments still described `.text.user` and
`__user_text_start`/`__user_text_end` as holding "`user_entry`'s own
code," singular, written back when that was literally true (Step 11).
Step 26 added `user_entry2` to the same section, and Step 28 added
`user_entry3` -- both still correctly placed there
(`__attribute__((section(".text.user")))`), but nothing went back to
update the comments describing *why* that section exists to say so.

Not a functional bug -- the linker script and the mapping loop in
`kernel_main` already treat `.text.user` as a *range*, not a
single-function assumption, so three functions sharing it was already
handled correctly by the actual code, just not by what the comments
claimed. Fixed three spots: `kernel.ld`'s section comment, `kernel.h`'s
extern-declaration comment, and the matching comment in `kernel_main`'s
own mapping loop -- all now say "every small U-mode program" instead of
naming `user_entry` alone. Left README's own `user_entry`-specific
bullet (Step 23, about why its stale-`sscratch` bug was invisible)
untouched: that one is genuinely about `user_entry` itself, not the
section it lives in, and stays true regardless of how many other
programs share the page.

**Verified**: `grep -n "section(\".text.user\")" kernel.c` confirms all
three functions (`user_entry`, `user_entry2`, `user_entry3`) share the
section the fixed comments now describe correctly. Comment-only change
-- rebuilt clean anyway and ran a QEMU capture: no panic.

## Step 30: `kernel_main`'s "three threads" comment stopped being true after Steps 9/26/28

Another stale comment, this time sitting directly above the
`thread_create` calls in `kernel_main` itself: "Three threads, not two
-- proving the scheduler actually decides who runs next instead of two
threads just hardcoding each other." True when it was the only comment
there and `thread_a`/`thread_b`/`thread_c` were the only threads
`kernel_main` created. Step 9 added `thread_d`/`thread_e` right below
it, and Steps 11/26/28 added the three `user_launcher_entry*` threads
further down -- all eight calls ended up sitting under a comment that
still said "three."

Not a functional bug -- `thread_create`'s pool-slot loop and `yield()`'s
round-robin scan don't care how many callers there are, only that
`MAX_THREADS` (8) isn't exceeded, which it isn't exactly. Purely a
comment that quietly stopped describing the code below it as new
threads were added over several steps, the same shape of drift Step 29
just fixed in a different part of the file.

Reworded the comment to scope its "three" claim to `thread_a`/`thread_b`/
`thread_c` specifically (what it was always actually about) and added a
line noting that `thread_d`/`thread_e` and the three user-mode launchers
bring the real total to eight, pointing at each one's own existing
comment instead of repeating what they already explain.

**Verified**: comment-only change -- confirmed with
`riscv64-linux-gnu-objcopy --dump-section` + `md5sum` on `.text`,
`.text.user`, and `.rodata` before and after that the generated code is
byte-for-byte unchanged, then rebuilt clean and ran a QEMU capture: no
panic, A/B/C/E still interleaving as before.

## Step 31: `yield()`'s own critical section was only ever protected by accident

Found reviewing `yield()` itself, not from a crash -- QEMU's timer
interrupt lands roughly every ~0.1s, nowhere near often enough to have
ever actually hit the handful of instructions this closes. `yield()`
updates `current_thread`, writes `sscratch`/`stvec` to reflect `next`,
*then* calls `switch_context()`, which is the only part of this
sequence that actually moves onto `next`'s own stack. Every existing
call site happens to already run with interrupts disabled, but only
because `handle_trap`'s two callers (the timer-interrupt path and the
`SYS_YIELD` ecall path) are themselves reached through a trap, and
hardware clears `sstatus.SIE` automatically on trap entry -- `yield()`
itself never arranged for that protection; it was just always true of
every caller that happened to exist so far.

`kernel_main`'s own direct call at the very end of `kernel_main` is the
one exception: by that point `sstatus.SIE` has already been set
explicitly (to arm preemption at all), and this call isn't reached
through a trap -- it's kernel_main's own ordinary S-mode flow,
continuing straight from boot. A timer interrupt landing between the
`sscratch`/`stvec` writes and `switch_context()` in *this specific call*
would trap using `next`'s already-written `sscratch` (its fresh,
unused `stack_top`) and `stvec`, while still actually running on
whatever stack this call is on -- not `next`'s. If that trap reaches
`SCAUSE_SUPERVISOR_TIMER_INTERRUPT`'s path and calls `yield()` a second
time, re-entrantly, before the first call ever reaches
`switch_context()`, that nested call would save *this* call's own
still-in-progress stack pointer into `next->sp` -- clobbering the
brand-new thread's about-to-be-used initial frame (the one
`thread_init()` built for `thread_trampoline`) with garbage, before
`next` ever gets to run at all.

Same shape as Step 13's `sstatus.SUM` finding: nothing in this kernel's
own single-threaded QEMU runs happens to land in a window a few
instructions wide, so it never visibly broke anything -- not a reason
to leave a real correctness gap resting on timing luck rather than an
actual guarantee.

Fixed by disabling interrupts (`csrci sstatus, 2`) at the very top of
`yield()`, protecting the whole function as the critical section it
already was in every caller but one. A no-op for the two call sites
reached through a trap (`sstatus.SIE` is already 0 there); for
`kernel_main`'s direct call, it closes the gap outright. Whichever path
resumes a thread afterward already re-enables interrupts correctly on
its own: `sret` restores `sstatus` from the trap frame's own saved
copy (captured before `handle_trap`/`yield()` ever ran, so unaffected
by clearing the live CSR mid-`yield()`), and `thread_trampoline`'s own
`csrsi` covers a thread's first-ever run, which never goes through
`sret` at all.

**Verified**: the race itself is only a few instructions wide and isn't
reproducible on demand against QEMU's periodic timer, so this rests on
reasoning about the trap model plus confirming no regression: rebuilt
clean and ran a QEMU capture covering every existing thread shape --
no panic, A/B/C/E interleaving, D/U/V each one clean contiguous run of
5, and W's five syscalls still landing separated rather than bunched
(confirming `SYS_YIELD` still transfers control correctly through the
now-protected `yield()`). Thread A specifically (the very first thread
`kernel_main`'s own unprotected call used to hand off to) still starts
and runs normally.

## Step 32: `launch_user_program` set `trap_vector` one call too early

Found re-reading `launch_user_program` right after fixing Step 31's
`yield()` race -- same shape of bug, one call deeper. `trap_vector` was
set to `kernel_entry_from_user` as the very first thing in the
function, with a comment justifying only that it happens "before
`enter_user_mode` ever runs." True, but not enough: `alloc_pages()` and
the `map_page()` loop that follow do real work with interrupts still
enabled (this function runs as an ordinary kernel thread's entry
point, already past `thread_trampoline`'s `csrsi`), and nothing stops a
timer interrupt from landing in that window.

If one did, `yield()` (now itself interrupt-safe since Step 31) would
suspend this thread normally and resume it again later exactly where
it left off -- still inside `alloc_pages`/`map_page`, still on its own
ordinary kernel stack, `sp` nowhere near the user stack yet. But by
then `next->trap_vector` (read by that *resuming* `yield()` call, to
set the live `stvec`) already says `kernel_entry_from_user`, because
the struct field was written before the preemption, far too early. A
*second* timer interrupt landing anywhere in this thread's continued
run -- still mid-`alloc_pages`/`map_page`, still well before
`enter_user_mode`'s own `mv sp, a1` -- would now trap through
`kernel_entry_from_user` instead of `kernel_entry`. Its prologue
(`csrrw sp, sscratch, sp`) swaps `sp` for `sscratch` (== this thread's
own `stack_top`, set by the very same `yield()` dispatch) and starts
pushing a 33-word trap frame downward from the top of a stack this
thread is still genuinely using lower down -- stomping its own
in-progress call frames (`alloc_pages`'s locals, `map_page`'s, this
function's own), not some other thread's memory.

Same root cause as Step 31 (a value read by a *later* `yield()`
dispatch, written too early relative to when it becomes true), just one
function deeper: `enter_user_mode` already disables interrupts
(`csrci sstatus, 2`) and writes the *live* `stvec` itself, atomically,
exactly when `sp` actually moves -- the struct field write is the one
piece of this handoff that was happening outside that protection.

Fixed by moving the `trap_vector` assignment out of the top of
`launch_user_program` and down next to the call into `enter_user_mode`,
behind its own `csrci sstatus, 2` first -- interrupts stay off
continuously from there through `enter_user_mode`'s own (now redundant,
harmless) `csrci` all the way to its `sret`, which sets
`sstatus.SPIE = 1` unconditionally regardless of what this function's
own `sstatus.SIE` was, re-enabling interrupts correctly the instant
U-mode actually starts.

**Verified**: same situation as Step 31 -- the window is a handful of
instructions during `alloc_pages`/`map_page`, not reproducible on
demand against QEMU's periodic timer, so this rests on the reasoning
above plus confirming no regression. Rebuilt clean and ran a QEMU
capture covering every existing thread shape: no panic, A/B/C/E
interleaving, D/U/V each one clean run of 5, W's syscalls still
separated. All three U-mode launcher threads (`user_launcher_entry`,
`user_launcher_entry2`, `user_launcher_entry3` -- all three share this
one function per Step 27) still start and run correctly.

## Step 33: `alloc_pages()`'s own bump counter wasn't atomic with respect to preemption

A different kind of bug from the last two steps' trap_vector/stvec
timing issues, found looking for other code reachable from more than
one preemptible caller. `alloc_pages()`'s entire contract rests on
`next_free`'s read-check-increment running as one atomic step: read
the current value, bump it, hand back the old one. Nothing enforced
that against a timer interrupt landing in the middle of it.

That's concretely reachable here, not just theoretical, because
`alloc_pages()` has two callers that can genuinely race each other
once `kernel_main`'s own thread-creation loop is past its first
`thread_create()` call (`sstatus.SIE` is already set by then):
`kernel_main` itself, still inside `thread_init()` allocating a
*later* thread's kernel stack, and `launch_user_program()`, running
*as* an already-RUNNABLE earlier thread (one of the U-mode launchers)
the moment it's first dispatched, allocating its own user stack. A
timer interrupt landing between `kernel_main`'s own read of
`next_free` and its write-back, followed by `yield()` dispatching
straight into that launcher thread, would let the launcher's call read
the *exact same* `next_free` before `kernel_main`'s call ever advances
it -- handing the same physical memory to both. Unlike Steps 31/32,
this doesn't need a second interrupt in some even-narrower follow-up
window: one interrupt landing anywhere in `alloc_pages()`'s body,
during the entire span of `kernel_main`'s thread-creation loop, is
enough.

`map_page()`'s own `(table1[vpn1] & PAGE_V) == 0` check-then-allocate
has the same shape, but isn't fixed here: the only two call sites that
run with interrupts enabled (`kernel_main`'s own identity-map loops
run earlier, before `sstatus.SIE` is set, so they're already safe)
operate on different, non-overlapping address ranges in practice (each
`launch_user_program()` call maps a freshly `alloc_pages()`'d stack,
each one at a different address), so there's no concrete collision
today -- worth remembering if a future step gives two preemptible
callers a reason to map the same `vpn1` range.

Fixed with the RISC-V `csrrci` instruction, which atomically reads the
old `sstatus` and clears `SIE` (bit 1) in one step -- cheaper and more
general than a hand-rolled read/disable/restore sequence, and restores
the *original* value verbatim before returning (not an unconditional
re-enable), so a future caller that already had interrupts disabled
for its own reasons wouldn't be affected either way.

**Verified**: same situation as Steps 31/32 -- not reproducible on
demand against QEMU's periodic timer, so this rests on the reasoning
above (this one needs only a single interrupt in a much wider window
than the last two fixes, making it if anything the most plausible of
the three to eventually hit in practice) plus confirming no
regression. Rebuilt clean and ran a QEMU capture: no panic, A/B/C/E
interleaving, D/U/V each one clean run of 5, W's syscalls still
separated.

## Step 34: closing `map_page()`'s own deferred check-then-allocate race

Step 33's own journal entry flagged this and deliberately left it
alone: `map_page()`'s `(table1[vpn1] & PAGE_V) == 0` check, followed by
allocating and installing a new second-level table, is a check-then-
act sequence with the exact same shape as `alloc_pages()`'s bump
counter -- two calls for the *same* `vpn1` interleaving here would
both see `PAGE_V` unset, each allocate their own `table0` via
`alloc_pages()`, and the second write would silently orphan the
first's page instead of sharing it. Left unfixed on purpose at the
time, since no call site concretely collides today: each
`launch_user_program()` call maps a freshly `alloc_pages()`'d stack at
a different address, so two concurrent `map_page()` calls never
actually target the same `vpn1` in this program's current shape.

Not reachable today isn't the same as safe to leave, though -- the
whole point of Step 33's note was that this is exactly the kind of gap
that stops being "today's problem" the moment some future addition
gives two preemptible callers a reason to map the same range, and
nothing about `map_page()` itself would warn whoever adds that. Fixed
now rather than left as a remembered risk.

Same fix as Step 33: `csrrci` atomically reads the old `sstatus` and
clears `SIE` in one instruction, restoring the original value verbatim
before returning. Wrapping the *whole* function, not just the check-
then-allocate part, since the trailing PTE write is a single store
that doesn't need its own protection and keeping one disabled region
is simpler than two. Nesting with `alloc_pages()`'s own identical
pattern (called from inside this now-protected region) is safe by
construction: the inner `csrrci` reads back `SIE` already clear and
restores to that same disabled state, never an early re-enable partway
through the outer critical section.

**Verified**: same situation as Steps 31-33 -- no concrete collision to
reproduce on demand (by design, nothing collides today), so this rests
on the reasoning above plus confirming no regression. Rebuilt clean
and ran a QEMU capture: no panic, A/B/C/E interleaving, D/U/V each one
clean run of 5, W's syscalls still separated.

## Step 35: `kernel_main` itself was exposed to the same preemption gap its own threads are protected from

Every one of Steps 31-34 fixed some *thread*'s state being read or
written across a window a timer interrupt could land in. Looking at
`kernel_main` itself with the same question -- what, if anything, is
unprotected while it runs with interrupts enabled? -- turned up a gap
in the one piece of code that isn't a thread at all, yet still runs
exposed to preemption: `kernel_main`'s own body, represented while it
runs by `idle_thread`.

`sstatus.SIE` (global S-mode interrupt delivery) was being enabled
right after arming the timer, several lines and a full
`thread_create()` loop -- eight calls -- before `kernel_main`'s own
final, direct `yield()`. `yield()`'s own comment already says the
quiet part out loud: "the one caller this protects is `kernel_main`'s
own direct call at the end of `kernel_main`... with interrupts already
enabled by *that* point" -- as if enabling them any earlier than
necessary was never actually intended, just where the line happened to
land.

That gap is concretely dangerous, not just untidy: once even the
*first* `thread_create()` call returns, `threads[0]` is `RUNNABLE`. A
timer interrupt landing anywhere after that -- during any of the
remaining seven calls, or in the handful of instructions between the
loop and the final `yield()` -- traps through `kernel_entry`, which
calls `yield()` from inside `handle_trap`. That `yield()` sees
`current_thread == &idle_thread` (so `current_index = -1`), finds the
already-`RUNNABLE` thread, and switches straight into it via
`switch_context()` -- which *does* save `kernel_main`'s own
in-progress stack pointer into `idle_thread.sp` first, so nothing
crashes. But nothing ever reads `idle_thread.sp` back: `yield()`'s own
round-robin scan only ever considers `threads[]`, by design
(`idle_thread` is explicitly "never picked by yield() as a destination"
-- see its own declaration comment). `kernel_main`'s execution is gone
for good at that point -- every remaining `thread_create()` call, the
final `yield()`, and the trailing `wfi` loop simply never happen. The
kernel would still *look* alive (whichever threads got created before
the hit keep running each other in round robin), just permanently
short of however many `thread_create()` calls never ran.

Fixed by moving the `sstatus.SIE` write out of the block that sets up
`STIE` and arms the timer (neither of which depends on global delivery
being on yet -- `sie` only selects which interrupt *types* are locally
recognized, and `arm_timer()`'s SBI call schedules a future trap
condition in M-mode independent of whether S-mode is currently willing
to take it) and down to immediately before the final `yield()`, after
every `thread_create()` call has already returned. This closes the
entire window: nothing can make a thread `RUNNABLE` and then have a
timer interrupt strand `kernel_main` before it's actually ready to
hand off.

**Verified**: same situation as Steps 31-34 -- not reproducible on
demand (the entire exposed window, from the first `thread_create()`
call to the final `yield()`, is a handful of microseconds against
QEMU's ~0.1s timer period), so this rests on the reasoning above plus
confirming no regression. Rebuilt clean and ran a QEMU capture: no
panic; counting characters in the post-boot output confirmed D/U/V
each exactly one clean run of 5, W's 6 syscalls separated rather than
bunched, and A/B/C/E all present and interleaved throughout.

## Step 36: one shared `panic()` instead of four hand-written halt loops

Not a bug this time -- a careful re-read of every function turned up
no new correctness gap, the first time that's happened since Step 31
started this run of narrow preemption fixes. Looking instead at
structure rather than behavior surfaced something Step 24 already
established a precedent for: four separate `PANIC: ...` call sites
(`alloc_pages()`'s out-of-memory check, `handle_trap()`'s unknown-
syscall and unexpected-trap cases, and `thread_create()`'s no-free-
slots check) each wrote out the exact same `for (;;) { wfi; }` loop by
hand. Four copies of one idea is the same shape of risk Step 24's own
journal entry already named for `kernel_entry`/`kernel_entry_from_user`'s
register save/restore sequence: nothing stops them from quietly
drifting apart if one is ever touched and the other three aren't.

Added `panic()` -- declared `__attribute__((noreturn))` in `kernel.h`,
defined in `kernel.c` right before `alloc_pages()` (its first caller)
-- and replaced all four inline loops with a call to it. Each call
site keeps its own `printf` exactly as before; that message is the one
thing that actually differed between them, so there was nothing to
share there. `thread_create()`'s return type (`struct thread *`) and
`handle_trap()`'s (`void`) both still compile cleanly with no new
warnings -- the `noreturn` attribute is what lets the compiler see
that a call to `panic()` needs no `return` after it, the same way the
hand-written infinite loops already did implicitly.

**Verified**: rebuilt clean, `-Wall -Wextra` still silent, no new
warnings from the `noreturn` function or any of its four call sites.
Ran a QEMU capture: no panic, D/U/V each one clean run of 5, W's
syscalls still separated rather than bunched, A/B/C/E all present and
interleaved throughout -- the four panic paths are never exercised in
a normal run, so this confirms the *rest* of the kernel is unaffected,
not the panic paths themselves (which were already unreachable under
normal operation before this change too).

## Step 37: README's "Scheduler" bullet stopped matching the thread count

The same shape of drift Steps 29/30 already found and fixed in
`kernel.c`/`kernel.h`/`kernel.ld` -- just missed in README.md's own
feature list, which neither of those steps touched. README's
"Scheduler" bullet still read "extending past the talk's own two
hardcoded threads to three independently-created ones," true back when
`thread_a`/`thread_b`/`thread_c` were the only threads `kernel_main`
ever created. Step 9 added `thread_d`/`thread_e`, and Steps 11/26/28
added the three `user_launcher_entry*` threads, bringing the real count
to eight -- Step 30 fixed the matching comment inside `kernel_main`
itself to say so, but README's own bullet, describing the scheduler at
a higher level, kept citing the old number of three.

Not a functional bug -- same as Step 30, `thread_create()`'s pool-slot
loop and `yield()`'s round-robin scan don't care how many callers there
are, only that `MAX_THREADS` isn't exceeded. Purely a case of one
doc describing the scheduler in terms of a thread count that stopped
being true several steps ago, and nothing catching it because README's
wording and `kernel_main`'s comment describe the same fact in two
different places.

Reworded the bullet to name `MAX_THREADS` (8 slots) directly and state
the current thread count (eight: `thread_a`-`thread_e` plus the three
U-mode launchers) instead of repeating the stale "three."

**Verified**: documentation-only change, no code touched -- no rebuild
needed.

## Step 38: a dead "wrap a negative modulo" branch in `yield()`'s scan

Not a bug today either -- a careful re-read of every function again
turned up no new correctness gap. Looking at `yield()`'s round-robin
scan once more (last touched for a real race in Step 31) found
something structural instead: `int i = (current_index + offset) %
MAX_THREADS; if (i < 0) { i += MAX_THREADS; }`. That `if` exists to
handle `%` producing a negative result on a negative dividend -- a real
concern in languages with floored modulo, and a real concern in C too,
*if* the dividend here could ever actually be negative.

It can't. `current_index` is `-1` (`idle_thread`) or in `[0,
MAX_THREADS-1]` (anywhere in the pool) -- those are the only two cases
the line right above this loop ever produces. `offset` ranges over
`[1, MAX_THREADS]`. So `current_index + offset` ranges over `[0,
2*MAX_THREADS-1]`, never negative, for every call this function will
ever make. C's `%` on a non-negative dividend and a positive divisor is
itself always non-negative (unlike some other languages' modulo on a
negative dividend), so `i` was never going to be negative here in the
first place -- the `if` was dead code, unreachable under this
function's own actual invariants, not a defensive check against
something that could really happen.

Not a functional bug -- the branch never ran, so removing it changes
no observable behavior, only the generated code (a branch fewer).
Worth fixing anyway for the same reason Steps 29/30/37's stale comments
were: dead code that implies a case (`i` turning up negative) which
can't actually occur is itself a small, standing risk -- a future
change to `current_index`'s range or `offset`'s bounds could silently
make that implied case real without this `if` actually being correct
for it (it unconditionally adds exactly one `MAX_THREADS`, which only
undoes a dividend that was negative by *less than* one divisor's worth
-- not a general fix for an arbitrarily negative dividend). Removed the
branch and added a comment deriving the actual invariant (`current_index
+ offset` is always in `[0, 2*MAX_THREADS-1]`) in its place, so a future
reader sees why no such branch is needed instead of a branch that quietly
never ran.

**Verified**: rebuilt clean, `-Wall -Wextra` still silent. Since this
removes a never-taken branch, generated code for every *other*
function is expected to be byte-identical, and `yield()` itself only
loses the dead comparison/branch -- not worth an objcopy+md5sum
comparison the way a true byte-for-byte refactor gets, since the
`if`'s removal is itself the one intended code difference. Ran a QEMU
capture instead, the behavioral check that actually matters here: no
panic, and isolating the output after "Hello World!" (to exclude
OpenSBI's own startup banner, which contains incidental letters like
the stray "W" in "World!" itself) confirms the real invariants hold --
`D`/`U`/`V` each exactly one clean contiguous run of 5, the 5 genuine
`SYS_YIELD`-driven `W` prints spread far apart rather than bunched
together, and `A`/`B`/`C`/`E` all present and interleaved throughout.

## Step 39: no CI at all

Found stepping back from individual bugs to ask what, structurally,
was still missing -- the same question that turned up the same gap in
`focus-monitor` and `palim` (the two other projects this account also
maintains), both of which just gained CI the same day this step was
written. `os-practice` never had any `.github/workflows/` at all.
Every one of the 38 steps before this one landed with only this
account's own local `make`/QEMU run as evidence -- the exact
"no compiler warning, no panic, D/U each one clean run of 5, A/B/C/E
still alive" check this project's own daily review repeats by hand on
every single change, never scripted anywhere, so nothing would catch
a regression introduced by a change this account didn't make, or
verify the kernel still builds and boots cleanly from a fresh
checkout.

Added `.github/workflows/build-and-run.yml`: installs the same
toolchain README's own Building section already documents
(`qemu-system-misc gcc-riscv64-linux-gnu binutils-riscv64-linux-gnu
opensbi`), builds, and fails if a genuine compiler warning line
(`kernel.c:LINE:COL: warning: ...`) appears -- deliberately not just
any line containing "warning", since the linker's own pre-existing
"LOAD segment with RWX permissions" warning is expected and unrelated
to code quality. Then boots the kernel under QEMU with a 5-second
timeout and checks, against the output after "Hello World!" (to
exclude OpenSBI's own startup banner): no `PANIC`, `D` and `U` each
exactly one clean contiguous run of 5, and `A`/`B`/`C`/`E` each
printing at least once (catching total scheduler starvation, short of
a full interleaving check).

Verified the checks are genuinely load-bearing before trusting them,
not just plausible-looking shell: temporarily changed
`thread_d_entry`'s loop bound from 5 to 7 and confirmed the script
reported `DDDDDDD` as a mismatch against the expected run of 5;
separately, added an unused local variable to `kernel_main` and
confirmed the script's warning grep caught exactly
`kernel.c:998:9: warning: unused variable ...`. Both reverted, rebuilt
clean (`-Wall -Wextra` silent again), and re-ran the full script
against the restored kernel: no panic, `D`: `DDDDD`, `U`: `UUUUU`,
`A`/`B`/`C`/`E` all present.

## Step 40: CI left two of the eight threads completely unchecked

Found while reviewing Step 39's own CI script fresh, the same way this
project's daily review reads every file fresh rather than trusting a
prior day's summary: `kernel_main` creates eight threads
(`thread_a`-`thread_e` plus three U-mode launchers), but the CI script
added yesterday only ever checked six of them -- `D`, `U`, and
`A`/`B`/`C`/`E`. `user_launcher_entry2` (prints `'V'`, documented in
`user_entry2`'s own comment as the same "one clean contiguous run of
5" shape as `U`) and `user_launcher_entry3` (prints `'W'` via
`SYS_YIELD`, documented in `user_entry3`'s own comment as the one
thread whose output should *not* look like that -- interleaved with
whatever else is runnable, proving the yield syscall actually
transferred control) were both left silently unverified. A regression
in either thread -- `V` printing the wrong count, or `SYS_YIELD`
quietly becoming a no-op so `W` prints as one contiguous block instead
of interleaving -- would have passed CI clean.

Added `V` to the existing `D`/`U` contiguous-run-of-5 loop, and a
separate check for `W`: exactly 5 occurrences total, but explicitly
*not* collapsed into one contiguous `WWWWW` run, so a broken
`SYS_YIELD` that still prints 5 `W`'s (just not interleaved) is caught
rather than only checking the raw count.

Fixing this surfaced a second, smaller bug already living in the same
script: the awk filter meant to drop kernel_main's own "Hello World!"
line from the captured thread output (that line has a stray `'W'` of
its own, in "World!") used `{f=1} f` with no `next`, so the flag got
set and checked on that same line, letting it through anyway -- the
exact opposite of what its own comment claimed. Harmless for
`D`/`U`/`A`/`B`/`C`/`E` (none of those letters appear in "Hello
World!"), but it would have made the new `W` count always read 6
instead of 5. Added `next` so the line is actually excluded.

Verified against a real QEMU capture of the current kernel: confirmed
`V` is one clean `VVVVV` run and `W`'s 5 occurrences are each
interleaved with other threads' output, matching
`user_entry2`/`user_entry3`'s own documented invariants exactly.
Confirmed both new checks are load-bearing, not just plausible-looking
shell, by injecting two regressions into a copy of that capture --
truncating `V`'s run to 4 characters, and collapsing `W`'s 5
occurrences into one contiguous run to simulate a broken `SYS_YIELD`
-- and confirming the updated script correctly failed on each one,
then reverting and re-running clean: no panic, `D`/`U`/`V` each one
run of 5, `W` interleaved 5 times, `A`/`B`/`C`/`E` all present.

## Step 41: CI's own step-level comment still only described six threads

Found while reading Step 40's CI change fresh: that step extended the
actual checks in `.github/workflows/build-and-run.yml`'s "Run under
QEMU and verify thread behavior" step to cover all eight threads (`V`
added to the `D`/`U` contiguous-run-of-5 loop, plus a new,
separately-commented check for `W`'s 5 interleaved occurrences) -- and
each of those inline comments was written correctly, right next to
the code it explains. But the step-level summary comment sitting
*above* the whole step, written back on Step 39 before `V`/`W` existed
anywhere in this file, was never touched: it still said only "D and U
each a single clean run of 5, A/B/C/E kept alive and interleaving",
silently describing six threads' worth of checking for a step that
now actually checks all eight.

Not a functional bug -- the comment doesn't run, so this changed no
behavior, the same way Step 29/30/37's stale comments didn't either.
Worth fixing for the same reason: a comment that quietly undersells
what its own code already verifies is exactly the kind of drift that
makes a future reader (or a future day's review) trust a summary
instead of the actual checks beneath it, right in the one file whose
entire job is proving those checks are real.

Updated the comment to name all eight threads and their actual
invariants (`D`/`U`/`V` each one clean run of 5, `W` interleaved 5
times rather than bunched, `A`/`B`/`C`/`E` alive and interleaving),
matching what the step's own inline comments and script already do.

**Verified**: a comment-only change inside a YAML file's `run: |`
block -- nothing executable changed, so there's nothing to rebuild or
re-run under QEMU. Confirmed the diff is comment-only (`git diff`
touches only commented-out lines) and that the updated wording now
matches the step's actual checks line for line.

## Step 42: CI's compiler-warning check only ever looked at `kernel.c`

Found while reading Step 39/40/41's own CI script fresh, the same way
this project's daily review reads every file fresh rather than
trusting a prior day's summary: the "Build" step's warning check greps
`build.log` for lines matching `kernel\.c:[0-9]*:[0-9]*: warning:`, on
the theory that this is specific enough to exclude the linker's own
unrelated pre-existing "LOAD segment with RWX permissions" warning.
That reasoning is correct as far as it goes, but the pattern is also
narrower than it needs to be: GCC attributes a diagnostic to whichever
file the offending code actually lives in, not to the top-level
translation unit being compiled -- so a warning inside one of
`kernel.h`'s own inline functions or macro bodies (`READ_CSR`/
`WRITE_CSR` today, or anything added to the header later) would be
reported as `kernel.h:LINE:COL: warning: ...`, which the `kernel\.c`-
only grep would never match at all.

Confirmed this directly rather than just reasoning about it: added a
throwaway `static inline` function with an unused local variable to
the very end of `kernel.h` (before its `#endif`), rebuilt, and got
exactly `kernel.h:171:9: warning: unused variable ... [-Wunused-
variable]` -- a real, genuine compiler warning that the existing
`kernel\.c`-only grep silently let through, while CI would have
reported green.

Broadened the pattern to `^kernel\.(c|h):[0-9]+:[0-9]+: warning:`, so
either source file's own warnings are caught, not just `kernel.c`'s.

**Verified**: rebuilt clean (no warnings, same as every day) and
confirmed the new pattern still doesn't false-positive on the
linker's own RWX-segment warning. Re-added the same throwaway
`kernel.h` function used to find this gap and confirmed the new grep
now catches it (`kernel.h:171:9: warning: ...` matches), where the old
pattern did not; removed it again, rebuilt clean, and confirmed no
warning either way. No kernel behavior changed -- this is a CI-script
fix only, so no QEMU re-capture was needed; the existing eight-thread
invariants (unaffected either way) were last confirmed fresh this same
session (`D`/`U`/`V` each one run of 5, `W` interleaved 5 times,
`A`/`B`/`C`/`E` all present).

## Step 43: README's "Virtual memory" bullet described a world with no user mode

Another documentation bug, the same class as Step 25's `sstatus.SUM`
bullet. Step 9's "What's implemented" entry for virtual memory said
Sv32 was "identity-mapped for now (no user mode exists yet to need
anything else)" -- true the day Step 9 landed, since user mode didn't
exist yet. Step 11 added user mode two steps later, and documented it
correctly in its own bullet ("User mode and syscalls: a thread that
drops to U-mode and talks to the kernel only through `ecall`..."), but
never went back to fix the older bullet this made false. A reader going
through "What's implemented" top to bottom hits "no user mode exists
yet" and "User mode and syscalls" a few bullets apart, flatly
contradicting each other, with nothing marking the first one as
historical the way Step 25's fix explicitly marked the `sstatus.SUM`
bullet.

Unlike `sstatus.SUM` (an entire mechanism later removed), the
underlying fact here -- a single identity-mapped page table, not one
per process -- is still exactly true today; only the parenthetical's
*reason* ("no user mode exists yet") had gone stale. Fix: reworded it
to state the actual, still-current reason (no per-process address
spaces yet, so every kernel and U-mode thread shares the one page
table) instead of the one that stopped being true, and noted that user
mode layers `PAGE_U` onto this same map rather than giving identity
mapping a reason to stop being one.

**Verified**: re-read the "Virtual memory" and "User mode and
syscalls" bullets together -- no longer contradict each other. `grep
-rn "no user mode exists"` across the tree now returns nothing. No
code changed, so no rebuild or QEMU run was needed; the existing
eight-thread invariants were already confirmed fresh this same session
(`D`/`U`/`V` each one run of 5, `W` interleaved 5 times, `A`/`B`/`C`/`E`
all present).

## Step 44: two comments still described one or two U-mode launcher threads

Found two comments left over from when fewer U-mode launcher threads
existed than do now, the same class of staleness Step 43 just fixed
for the "Virtual memory" bullet: `thread_init`'s comment said
"`user_launcher_entry` is the one thread that ever changes" the
default `kernel_entry` trap vector -- true back when
`user_launcher_entry` was the only one, false since
`user_launcher_entry2` (Step 24) and later `user_launcher_entry3`
(Step 26) started doing the exact same thing through the same shared
`launch_user_program`. `launch_user_program`'s own comment, right
above its definition, had the matching half of the same gap: "Shared
by every U-mode launcher thread (`user_launcher_entry` and
`user_launcher_entry2` below)" -- updated when the second launcher was
added, never again when the third was.

Reworded both to name all three launcher threads. `thread_init`'s
comment now says the three launchers (via their shared
`launch_user_program`) are "the only ones" that change `trap_vector`,
not singling out one by name; `launch_user_program`'s own comment
lists all three and notes the third reused it unchanged, matching how
the second one's own addition was already described.

**Verified**: pure comment changes, confirmed with `git diff` showing
only comment lines touched. Rebuilt anyway as a sanity check (`make
clean && make`) -- clean, only the expected pre-existing linker RWX
warning. No QEMU re-capture needed for a comment-only change; the
existing eight-thread invariants were already confirmed fresh this
same session (`D`/`U`/`V` each one run of 5, `W` interleaved 5 times,
`A`/`B`/`C`/`E` all present).

## Step 45: `user_entry`/`user_entry2` duplicated the same raw-asm body twice

Noticed on a fresh read of the two U-mode programs side by side:
`user_entry` and `user_entry2` were byte-for-byte identical raw asm --
load `SYS_PUTCHAR`'s extension ID, load the character to print, loop 5
times doing the syscall and decrementing a counter, then `SYS_EXIT` --
except for the one `li a0, '...'` line naming which character to
print. Exactly the same shape of risk this project has already caught
and fixed twice before, just never applied to these two bodies
themselves: Step 24 factored `SAVE_ALL_GPRS`/`RESTORE_ALL_GPRS` out of
`kernel_entry`/`kernel_entry_from_user` once a second register-save/
restore sequence existed that had to stay identical to the first, and
`launch_user_program` (added once `user_launcher_entry2` existed)
did the same for the C-level stack-allocation-and-mapping logic
`user_launcher_entry`/`user_launcher_entry2` used to duplicate.
`user_entry`/`user_entry2`'s own raw-asm bodies were never given the
same treatment, even though they're the most literally duplicated of
the three (identical down to the instruction, not just "the same
shape").

Fix: factored the shared body into a `USER_PUTCHAR_LOOP_THEN_EXIT(character)`
macro, following the exact same pattern `SAVE_ALL_GPRS`/
`RESTORE_ALL_GPRS` already established -- defined right before its
first use, `#undef`'d right after its last, and relying on adjacent
string-literal concatenation to expand inline into each caller's own
asm template. The one wrinkle: the character has to end up inside
single quotes in the generated asm (`li a0, 'U'`), so the macro takes
the bare character as its argument (`USER_PUTCHAR_LOOP_THEN_EXIT(U)`,
not `'U'`) and uses `#character` to stringize it, with the quotes
written as literal text around that in the macro body -- stringizing
an already-quoted argument would have produced doubled quotes instead.
`user_entry3` keeps its own separate, unfactored body: it genuinely
differs from the other two (a `SYS_YIELD` ecall after every character,
not just a different character to print), so folding it into the same
macro would have meant parameterizing away a real difference instead
of just a duplicated one.

**Verified**: this is a pure refactor -- same generated code, not just
"behaves the same." Captured `objcopy --only-section={.text,.text.user,
.rodata,.data} -O binary` + `md5sum` on all four sections before and
after the change: all four hashes identical. `make clean && make` also
stayed clean (only the expected pre-existing linker RWX warning, no new
warning from the macro itself). Booted the result under QEMU anyway as
a second check: no panic, `D`/`U`/`V` each exactly one clean contiguous
run of 5, `W` exactly 5 times interleaved (not one bunched run), `A`/
`B`/`C`/`E` all present and interleaving -- identical to every prior
step's own capture, as expected for a change that produced literally
the same machine code.

## Step 46: `launch_user_program`'s comment cited the wrong step for `SYS_YIELD`

Found cross-checking every `Step N` citation in `kernel.c`/`kernel.h`
against what `docs/JOURNAL.md` actually documents at that number --
the same class of staleness Steps 25/37/43/44 already caught, just a
wrong number instead of a stale description. `launch_user_program`'s
own comment named "the third [launcher thread] (Step 26's `SYS_YIELD`
thread)" -- but Step 26 is the *second* U-mode thread
(`user_launcher_entry2`/`user_entry2`, printing `'V'`); `SYS_YIELD` and
the third thread (`user_launcher_entry3`/`user_entry3`, printing `'W'`)
were added two steps later, in Step 28, after Step 27 had already
factored `launch_user_program` itself out in between. Step 29's own
title ("three stale `user_entry`-singular comments, after Steps 26/28
added siblings") independently confirms which two steps actually added
the second and third threads -- 26 and 28, not 26 twice.

Every other `Step N` citation in both files checked out against the
journal's own numbering; this was the one that had drifted.

Fix: changed "Step 26's `SYS_YIELD` thread" to "Step 28's `SYS_YIELD`
thread" -- one word, no behavior change.

**Verified**: `git diff` shows only that one line touched. Rebuilt
anyway as a sanity check (`make clean && make`) -- clean, only the
expected pre-existing linker RWX warning. No QEMU re-capture needed for
a comment-only change; the existing eight-thread invariants were
already confirmed fresh this same session (`D`/`U`/`V` each one run of
5, `W` interleaved 5 times, `A`/`B`/`C`/`E` all present).

## Step 47: `kernel_page_table`'s comment still named `user_launcher_entry()` as `map_page()`'s other caller

Found reading `kernel_page_table`'s own declaration comments (both the
definition in `kernel.c` and the `extern` in `kernel.h`) right after
checking every `Step N` citation for Step 46 -- same class of staleness
as Steps 25/29/30/37/43/44/46, just never actually caught until now.
Both said `kernel_page_table` is global "so `user_launcher_entry()` can
also call `map_page()` against it" -- true the day Step 11 introduced
user mode, when `user_launcher_entry()` itself held the inlined
stack-allocation-and-`map_page()` logic. Step 27 moved that exact logic
out into the new shared `launch_user_program()` function, which is the
actual (and, since Steps 26/28, only) caller of `map_page()` besides
`kernel_main` itself -- `user_launcher_entry()` has been a one-line
`launch_user_program(user_entry);` ever since, calling `map_page()`
nowhere in its own body. Confirmed directly: `grep -n "map_page("
kernel.c` shows exactly three call sites -- the two inside
`kernel_main`'s own identity-mapping loops, and one inside
`launch_user_program()` -- none inside `user_launcher_entry`,
`user_launcher_entry2`, or `user_launcher_entry3`.

Fix: reworded both comments to name `launch_user_program()` instead,
noting in `kernel.c`'s copy (which already carried the `Step 11`
citation) that Step 27 folded the call out of `user_launcher_entry`'s
own body, and that the function is now shared by all three launcher
threads, not just the first.

**Verified**: `git diff` shows only comment lines touched in both
files. Rebuilt anyway (`make clean && make`) -- clean, only the
expected pre-existing linker RWX warning. No QEMU re-capture needed for
a comment-only change; the existing eight-thread invariants were
already confirmed fresh this same session (`D`/`U`/`V` each one run of
5, `W` interleaved 5 times, `A`/`B`/`C`/`E` all present).

## Step 48: `launch_user_program`'s comment cited Step 31 for a bug Step 32 actually fixed

Found doing the same exhaustive `Step N` citation cross-check Steps 46
and 47 already did once each -- re-run from scratch rather than
trusted as "already exhausted," since it had already turned up two
real mistakes before. `launch_user_program`'s own big comment block
(explaining why `trap_vector` has to be written immediately before
`enter_user_mode`, under disabled interrupts) ends with "a real stack
corruption, same shape as Step 31's finding, just one call deeper."
But the exact mechanism that sentence describes -- `trap_vector`
written too early, a later `yield()` dispatch reading it stale, a
*second* timer interrupt then trapping through `kernel_entry_from_user`
and stomping a kernel stack this thread is still using lower down -- is
word-for-word Step 32's own subject (`launch_user_program` set
`trap_vector` one call too early), not Step 31's (a race inside
`yield()` itself, between writing `sscratch`/`stvec` and
`switch_context()`, with nothing about `trap_vector` or
`kernel_entry_from_user` in it at all). Confirmed directly: `grep -n
"Step 32" kernel.c kernel.h README.md` returns nothing at all --
Step 32's own fix is never actually cited by its correct number
anywhere in the current comments, including in the very code its own
fix produced (the `trap_vector` write now sitting right next to
`enter_user_mode`'s call, exactly as Step 32's journal entry describes).
A reader following "Step 31" to understand this paragraph would land on
an unrelated bug in a different function.

The "just one call deeper" phrasing wasn't invented for this comment --
Step 32's own journal entry uses the identical "Same root cause as Step
31 ... just one function deeper" framing to explain *itself* relative
to Step 31's precedent. The code comment kept that relative-depth
phrasing but dropped the part that actually names which step it is,
leaving only the precedent's number where the reader most needed the
fix's own.

Fix: reworded to "fixed here as Step 32: the same root cause as Step
31's yield() race (a value read by a later yield() dispatch, written
too early relative to when it becomes true), just one function
deeper" -- naming the step that actually produced this code first,
and keeping the Step 31 lineage as an explained precedent rather than
a bare, misleading citation.

**Verified**: `git diff` shows only comment lines touched. Rebuilt
(`make clean && make`) -- clean, only the expected pre-existing linker
RWX warning. Ran a fresh QEMU capture anyway: no panic, `D`/`U`/`V`
each one clean run of 5, `W` exactly 5 times interleaved, `A`/`B`/`C`/`E`
all present -- unchanged, as expected for a comment-only change.

## Step 49: `handle_trap`'s unknown-syscall panic read `f->a3` with the wrong `va_arg` type

Found looking for the same shape of hazard a sibling project
(focus-monitor) had just caught: a value from outside this kernel's
own bounded control reaching an operation that silently assumes a
narrower range. `handle_trap`'s `default:` case -- reached when a
U-mode program's `ecall` carries a syscall number that isn't
`SYS_PUTCHAR`/`SYS_YIELD`/`SYS_EXIT` -- printed it with `printf(...,
"%d", f->a3)`. `f->a3` is `uint32_t` (this project's own `typedef
unsigned int uint32_t`), but this project's own small `printf`'s `'d'`
case reads its argument with `va_arg(ap, int)`, not `va_arg(ap,
unsigned)`.

C11 7.16.1.1p2 makes `va_arg` reading a different type than what was
actually passed undefined behavior, with one named exception: a
signed/unsigned corresponding pair (`int`/`unsigned int` is exactly
that pair), *and only when the actual value is representable in both
types*. `f->a3` is a syscall number read straight out of a U-mode
register this kernel never validates or bounds before this code runs
-- a U-mode program can put any 32-bit value there, including one
`>= 0x80000000` that has no representation as a 32-bit `int` at all.
For exactly those values, the exception's own condition fails, and
reading `f->a3` back as `int` is undefined behavior on the read
itself, before the message ever gets to print anything -- not merely
"prints a negative-looking number," as a cast-based version of this
same mistake might have been.

None of today's own U-mode programs (`user_entry`/`2`/`3`) ever
trigger this: all three only ever use the three defined syscall
numbers, so this default case, and the specific `a3` values that
would actually hit the UB clause's gap, are never reached by this
project's own test code. That's exactly why it was never visibly
broken -- the same class of latency Step 10's sepc/sstatus bug and
Step 23's sscratch bug both had before something finally exercised
the gap.

Fix: changed `%d` to `%x`. `va_arg(ap, unsigned)` reads the exact type
`f->a3` already is, so no 32-bit value it can ever hold leaves that
match -- the same reasoning the very next `printf` down
(`scause`/`sepc`, also raw unsigned register values) already applies
with its own `%x` pair, just never extended back to this one.

**Verified**: rebuilt (`make clean && make`) -- clean, only the
expected pre-existing linker RWX warning. Ran a fresh QEMU capture: no
panic, `D`/`U`/`V` each one clean run of 5, `W` exactly 5 times
interleaved, `A`/`B`/`C`/`E` all present -- unchanged (none of the
demo U-mode programs ever reach the changed code path, so this
couldn't have been expected to show up in the capture either way;
the fix is about a case this project's own three demo syscalls never
trigger, not a regression risk to the ones they do).

## Step 50: `printf`'s unrecognized format specifiers silently vanished

Found looking for a genuinely different angle than Step 49's own
sweep (which had already re-checked every `Step N` citation, re-ruled
out any other `%d`-on-`uint32_t` call site, and re-derived the `%d`
magnitude/divisor logic and Sv32 index math) -- this time at `printf`
itself, the one function nearly everything else in this kernel goes
through to report anything at all.

`printf`'s `switch (*fmt)` (after a `%`) has a case for `'\0'`, `'%'`,
`'s'`, `'d'`, and `'x'` -- every specifier this project's own call
sites actually use (confirmed directly: `grep -on '%.' kernel.c`
turns up nothing else) -- but no `default:` case. An unrecognized
specifier character (a typo like `%q`, or any conversion this `printf`
just hasn't grown yet) matched none of the five cases, so the switch
did *nothing at all*: not even `putchar`-ing the character back out,
let alone consuming a vararg. Control fell straight through to the
shared `fmt++` below, meaning both the `%` and the unrecognized
character after it simply disappeared from the output with no trace
either happened.

That's a real correctness gap, not a cosmetic one -- it means a typo
in a format string doesn't just print the wrong thing, it prints
*less* than the rest of the string, silently, with nothing to flag
that anything was dropped. It just never had a chance to show up: every
format string this kernel ever actually calls `printf` with sticks to
`%s`/`%d`/`%x`/`%%`.

Fix: added a `default:` case that `putchar`s the `%` and the
unrecognized character back out literally -- the same thing the
`'\0'` case already does for a bare trailing `%`. A mistake like this
now shows up in the output instead of disappearing from it.

Added a direct exercise of this in `kernel_main`, right next to the
existing `INT_MIN`/`%d` self-test: `printf("%q is not a real
specifier\n")`. `%q` isn't one of `printf`'s own cases, so a correct
`printf` prints the literal text `%q is not a real specifier`, not
(as it did before this fix) ` is not a real specifier` with the `%q`
silently missing.

**Verified**: rebuilt (`make clean && make`) -- clean, only the
expected pre-existing linker RWX warning. Fresh QEMU capture shows
`%q is not a real specifier` printed exactly as expected, no panic,
and `D`/`U`/`V` each one clean run of 5, `W` exactly 5 times
interleaved, `A`/`B`/`C`/`E` all present -- unchanged, since nothing
about this fix touches any of the eight threads' own behavior.
Confirmed load-bearing by temporarily reverting the `default:` case
alone and rebuilding: the exact same QEMU capture then printed
` is not a real specifier`, with the leading `%q` silently gone,
matching precisely what this fix closes -- restored and reconfirmed
the full capture clean again.

## Step 51: no thread's kernel stack had any overflow detection

Found looking at a genuinely different angle than Steps 48-50's own
sweeps (stale `Step N` citations, the `%d`/`va_arg` lead, `printf`'s
missing `default:` case) -- this time at `THREAD_STACK_SIZE` itself
and what, if anything, happens when a thread actually exceeds it.

Every thread's kernel stack is a fixed 8KB (`THREAD_STACK_SIZE`)
buffer from `alloc_pages()`, and `kernel_entry`/`kernel_entry_from_user`
push a 32-GPR-plus-CSR trap frame onto it on every single trap, on top
of whatever that thread's own C call chain had already pushed. Nothing
anywhere checked that the combination ever stayed inside the 8KB this
kernel actually allocated for it. A thread that pushed deep enough --
not reachable by any of today's eight demo threads, all of which stay
shallow, but entirely plausible for a thread with a deeper call chain
or larger locals, once one exists -- would silently write past its own
stack and into whatever `alloc_pages()` handed out next (today, always
some *other* thread's stack, since nothing is ever freed -- see
`alloc_pages`'s own comment), corrupting that thread's state instead
of reporting anything wrong with this one.

A real guard page (an unmapped page below each stack, caught by a
store/load page-fault trap) would catch the clobber at the exact
instruction that causes it, but that's real scope on its own -- a new
`scause` case, and deciding what a page fault even means for a kernel
that has no other use for one yet -- not this step's. A stack canary is
the smaller, well-understood middle ground every "how OSes actually do
this" reference reaches for first: a known sentinel value written once
at the very bottom of the stack, checked periodically, that nothing
short of an actual overflow should ever overwrite.

Added `STACK_CANARY_VALUE` (`kernel.h`) and `check_stack_canary()`
(`kernel.c`): `thread_init()` writes the sentinel to the lowest word of
a thread's freshly-allocated stack, right next to where it already
sets up that thread's initial `sp`/`stack_top`, and `yield()` checks it
against `current_thread` on every dispatch (excluding `idle_thread`,
which is never initialized through `thread_init()` and so has no real
`stack_top` or canary to check -- the exact same exclusion `yield()`'s
own `current_index` computation already needs for the same reason). A
mismatch panics with `"stack overflow detected"` instead of letting the
corruption spread silently into whichever thread the allocator handed
out memory to next. Because `yield()` runs on essentially every
dispatch -- a preempted thread via the timer-interrupt path, a
cooperating one via its own `SYS_YIELD`, the scheduler's own direct
calls -- an overflow is typically caught within one timer tick of
happening, not an unbounded time later; this doesn't catch the clobber
at the instant it happens the way a guard page would, but it's a
real, working, well-scoped step toward that, not a cosmetic check.

**Verified**: rebuilt (`make clean && make`) -- clean, only the
expected pre-existing linker RWX warning. Fresh QEMU capture: no
panic, `D`/`U`/`V` each one clean run of 5, `W` exactly 5 times
interleaved, `A`/`B`/`C`/`E` all present -- unchanged, since none of
today's eight threads ever come close to 8KB of stack depth.
Confirmed the check is actually wired up and reachable: temporarily
had `kernel_main` deliberately zero out `thread_d`'s own canary word
right after creating it, rebuilt, and reran -- the capture printed
`thread_d`'s own `DDDDD` (proving the corrupted thread still ran
normally right up until its own next `yield()`/`thread_exit()` call),
immediately followed by `PANIC: stack overflow detected` instead of
continuing into `A`/`B`/`C`/`E`/`U`/`V`/`W`'s usual output -- then
reverted that temporary corruption, rebuilt, and reconfirmed the
capture clean and unchanged again.

## Step 52: `idle_thread`'s own boot stack was the one stack Step 51's canary couldn't reach

Found looking at a genuinely different angle than the stale-citation
sweeps of Steps 46-48 or the `printf` leads of Steps 49-50: this time at
Step 51's own exclusion. `yield()`'s `check_stack_canary()` call is
guarded by `if (current_index != -1)` specifically because `idle_thread`
has no `struct thread`-tracked `stack_top` for it to read -- it's never
initialized through `thread_init()`. That exclusion is correct as far as
it goes, but it leaves exactly one stack with no overflow detection at
all: the 128KB region `kernel.ld` reserves between `__bss_end` and
`__free_ram` for `kernel_main`'s own execution (as `idle_thread`, before
the first `yield()` at the end of `kernel_main` ever hands the CPU to a
real thread).

That stack is a different shape from a per-thread one -- fixed at
link time instead of handed out by `alloc_pages()`, and 128KB instead of
`THREAD_STACK_SIZE`'s 8KB -- but it's still a finite buffer, and
`kernel_main`'s own setup work (the two mapping loops, eight
`thread_create()` calls, several `printf()`s) is real C call depth
running on top of it, same as any thread's entry function. Nothing ever
checked that this stayed inside its own 128KB either, and the
consequence of overflowing it is arguably worse than a per-thread
overflow: the memory immediately below `__boot_stack_bottom` is `.bss`,
not another thread's already-zeroed stack, so a clobber here would
corrupt live kernel state instead of memory nothing has used yet.

Added `__boot_stack_bottom` (`kernel.ld`, marking the low end of the
128KB reservation the same way `__free_ram` already marks the low end
of the range below it) and `check_boot_stack_canary()` (`kernel.h`/
`kernel.c`) -- the same `STACK_CANARY_VALUE` sentinel Step 51 added,
just written and checked differently since there's no `struct thread`
to hang either operation off of. `boot()` writes the sentinel to
`__boot_stack_bottom` directly in its own inline asm, the instant `sp`
is set and before a single instruction of `kernel_main` runs (mirroring
`thread_init()` writing the per-thread sentinel before its thread ever
runs); `check_boot_stack_canary()` reads it back once, called from
`kernel_main` itself right before the final `yield()` -- the one point
that still matters, since nothing ever switches back to `idle_thread`
once that `yield()` hands off for good.

**Verified**: rebuilt (`make clean && make`) -- clean, only the expected
pre-existing linker RWX warning. Fresh QEMU capture: no panic, `D`/`U`/`V`
each one clean run of 5, `W` exactly 5 times interleaved, `A`/`B`/`C`/`E`
all present -- unchanged, since `kernel_main`'s own setup work comes
nowhere near 128KB of stack depth. Confirmed the check is actually wired
up: temporarily added a line zeroing `__boot_stack_bottom` right before
the `check_boot_stack_canary()` call, rebuilt, and reran -- the capture
printed every one of `kernel_main`'s own startup messages (`paging
enabled`, `Hello World!`, the `%d`/`%x`/`INT_MIN`/`%q` self-tests) and
then `PANIC: stack overflow detected` immediately after, before a single
thread ever ran (expected: this check sits before the first `yield()`
ever dispatches one) -- reverted that temporary line, rebuilt, and
reconfirmed the capture clean and unchanged again.

## Step 53: `yield()` could permanently disable interrupts outside a trap

Found looking at a genuinely different angle than Steps 51-52's own
stack canaries, or Steps 48-50's citation/`printf` sweeps -- this time
at the interrupt-enable bookkeeping around `yield()` itself, and
specifically the one return path out of it that doesn't go through
`switch_context()`.

`yield()` opens with `csrci sstatus, 2`, clearing `sstatus.SIE` for the
rest of the function -- its own comment already explained why: a timer
interrupt landing in the gap between updating `current_thread`/
`sscratch`/`stvec` and `switch_context()` actually swapping stacks would
re-enter `yield()` a second time and clobber the first call's own
in-progress state. Every path that resumes past that point was believed
covered: a dispatch through `switch_context()` either returns through
`sret` (which restores `sstatus` from the resuming thread's own saved
trap frame, unaffected by this function's live CSR write) or, for a
brand-new thread, through `thread_trampoline`'s own `csrsi` right before
its first instruction ever runs.

But `yield()` has a *third* way out that isn't either of those: the
`next == NULL || next == current_thread` branch, taken when nothing else
is runnable, which returns straight back to `yield()`'s own caller
without ever touching `switch_context()` at all. From a trap context
(`handle_trap`'s own two call sites, the timer interrupt and
`SYS_YIELD`), that's harmless -- `kernel_entry`/`kernel_entry_from_user`'s
epilogue unconditionally restores `sstatus` from the trapped thread's own
saved frame right before its own `sret`, overwriting whatever this
function did to the live CSR either way. But `yield()` has two other
callers that run as plain C, entirely outside any trap: `kernel_main`'s
own direct call at the very end of `kernel_main`, and `thread_exit()`'s
own `for (;;) yield();` loop (the latter not even mentioned by this
function's old comment, which only ever named `kernel_main`). Neither
has an `sret` or a trampoline downstream to undo the disable above if
this exact branch is the one taken -- `sstatus.SIE` would stay cleared
for good, silently killing all future preemption kernel-wide, not just
for whichever thread happens to be on the CPU at the time.

Not reachable by today's specific thread mix: `thread_a`/`thread_b`/
`thread_c` never exit, so there's always something runnable whenever
`kernel_main`'s call or `thread_exit()`'s loop reaches this branch --
the same "latent, not yet triggered, but a real gap in the general
mechanism" shape as Step 50's `printf` default case and Steps 51-52's
own stack canaries, just found in the interrupt-enable bookkeeping
instead.

Added a matching `csrsi sstatus, 2` right before the early return, so
this one path re-enables interrupts exactly the way every other path
out of `yield()` already does, one way or another.

**Verified**: rebuilt (`make clean && make`) -- clean, only the expected
pre-existing linker RWX warning. Fresh QEMU capture against the real
eight-thread demo: no panic, `D`/`U`/`V` each one clean run of 5, `W`
exactly 5 times interleaved, `A`/`B`/`C`/`E` all present -- unchanged,
since `thread_a`/`thread_b`/`thread_c` keep this branch unreachable
either way. Confirmed the fix is real, not just plausible reasoning:
temporarily reduced `kernel_main` to create only `thread_d` (so nothing
else is runnable once it exits and calls `thread_exit()`) and added a
throwaway `printf("DIAG sstatus=%x\n", READ_CSR(sstatus))` right after
this branch. With the fix removed, the diagnostic printed
`sstatus=80006000` repeatedly (bit 1 clear -- `SIE` stuck off) after
`thread_d` exited; with the fix restored, it printed `sstatus=80006002`
instead (bit 1 set). Reverted the temporary thread-count reduction and
diagnostic afterward and reconfirmed the real demo's capture clean and
unchanged, as above.

## Step 54: `panic()` itself never guaranteed its own "halts forever"

Found on a genuinely different angle than Step 53's interrupt-enable
bookkeeping in `yield()`, or the citation/`printf`/canary sweeps before
it -- this time at `panic()` itself, the one function every unrecoverable
condition in this kernel (out of memory, no free thread slots, an
unknown syscall, a stack overflow, a trap this kernel doesn't know how
to handle) ultimately calls.

`panic()`'s own comment calls it "the only sane response to a condition
this kernel has no way to recover from," and the implementation was a
bare `for (;;) { wfi; }` -- no CSR writes of its own at all. That's not
actually a permanent halt on its own: RISC-V's `wfi` can still "wake"
(resume to the next instruction) on a *pending* timer interrupt even
with `sstatus.SIE` clear, since `wfi`'s wake condition is `sip & sie`,
not the global enable bit. Waking from `wfi` is harmless by itself --
but if `sstatus.SIE` happens to be *set* at the time, that same pending
interrupt doesn't just wake the `wfi`, it actually *traps*: straight
into `kernel_entry`, which calls `handle_trap`, which calls `yield()`,
which can reschedule a completely different, perfectly healthy thread
-- silently "recovering" from a condition this kernel declared
unrecoverable, with no indication anything was ever wrong beyond
whatever `panic()`'s own caller already printed.

Every one of this function's six current call sites happens to already
have `sstatus.SIE` disabled by the time they reach it: `alloc_pages`'s
own `csrrci` (Step 33), hardware automatically clearing `SIE` on trap
entry for `handle_trap`'s own two panics, `check_stack_canary`'s by way
of `yield()`'s own `csrci` (Step 51), and `check_boot_stack_canary`'s/
`thread_create`'s simply because both only ever run before `kernel_main`
enables `SIE` for the very first time (Step 35). But that coverage is a
property of every *caller*'s own surrounding context, not anything
`panic()` itself guarantees -- the same "real gap, held closed today only
by caller convention" shape as Step 53's `yield()` fix, just one level
further out: a future call site reached from ordinary, interrupts-
enabled code (a new runtime check somewhere, say) would silently
reintroduce exactly this escape, and `panic()`'s own implementation
gives no hint that anything would need to be careful about that.

Added a `csrci sstatus, 2` at the very top of `panic()`, before the
`wfi` loop, so its own "halts forever" promise holds unconditionally,
regardless of what any caller's own context happens to leave `SIE` set
to.

**Verified**: rebuilt (`make clean && make`) -- clean, only the expected
pre-existing linker RWX warning. Fresh QEMU capture against the real
eight-thread demo: no panic, `D`/`U`/`V` each one clean run of 5, `W`
exactly 5 times interleaved, `A`/`B`/`C`/`E` all present -- unchanged,
since none of today's six call sites are reachable by this demo at all.
Confirmed the gap was real, not just plausible reasoning: temporarily
inserted a direct call to `panic()` in `kernel_main`, right after it
enables `sstatus.SIE` for the first time (so `SIE` is genuinely set,
unlike every real call site) and before its own final `yield()`, with
all eight threads already created and runnable. Without this fix, the
capture showed thread output (`A`, then `C`, then `E`) appearing
*after* the panic message -- the armed timer interrupt trapped straight
through `yield()` into a live thread, exactly the escape described
above. With the fix restored, the same test produced no further output
at all for the rest of the run: a genuine, permanent halt. Reverted the
temporary test call afterward and reconfirmed the real demo's capture
clean and unchanged, as above.
