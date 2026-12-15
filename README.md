# os-practice

A tiny RISC-V (RV32) operating system, built from scratch and incrementally,
as a hands-on companion to
["45分でゼロから作る！OS自作ライブコーディング"](https://youtu.be/dPEsTeL2F98)
(OSC2023 Online/Kyoto) and the ideas behind
[*Operating System in 1,000 Lines*](https://operating-system-in-1000-lines.vercel.app/).

The point isn't to build a usable OS. It's the same idea as the talk: an OS
looks intimidatingly huge, but its first steps (boot, talk to the firmware,
handle a trap, switch between execution contexts) are small and
understandable — you can write and run them yourself in an afternoon.

## What's implemented

- **Boot**: linker script + a hand-written stack setup, jumping into a C
  `kernel_main`.
- **SBI calls**: the RISC-V equivalent of a syscall, from kernel (S-mode) to
  firmware (M-mode) — used to implement `putchar` and, on top of that, a
  small `printf` (`%s`, `%d`, `%x`, `%%`).
- **Trap handling**: full register save/restore, so a trap can either
  panic (reporting `scause`/`sepc`, matching the talk's illegal-
  instruction demo) or actually resume whatever it interrupted.
- **Context switching**: kernel threads that give up the CPU by
  saving/restoring callee-saved registers on their own stacks.
- **Scheduler**: a fixed-size thread pool (`MAX_THREADS`, 8 slots) and
  round-robin `yield()` — extending past the talk's own two hardcoded
  threads to a pool the scheduler itself picks from, currently filled
  with eight independently-created threads (`thread_a`–`thread_e` plus
  three U-mode launchers).
- **Preemption**: a timer interrupt forces a switch even for threads that
  never call `yield()` themselves — ties the trap handler and scheduler
  together.
- **Thread exit**: a thread whose entry function returns (instead of
  looping forever, like the demo threads) frees its slot for reuse
  instead of jumping into whatever happens to follow it in memory.
- **Physical memory allocation**: a bump page allocator hands out zeroed
  RAM from a region reserved in the linker script — thread stacks now
  come from it instead of being embedded, unused-or-not, in every pool
  slot's `.bss`.
- **Virtual memory**: Sv32 page tables, built and switched on at boot —
  identity-mapped for now (there's still only one page table, shared by
  every kernel and U-mode thread alike, not one per process), but the
  addressing every later process needs is real from here on, not
  retrofitted. User mode (below) layers `PAGE_U` permission bits onto
  this same identity map rather than giving it a reason to stop being
  one.
- **Per-thread `sepc`/`sstatus`**: fixes a latent bug where a thread
  resumed by a *different* thread's trap would `sret` using that other
  trap's leftover CSR values — invisible until a thread with a genuinely
  different code shape existed to expose it.
- **User mode and syscalls**: a thread that drops to U-mode and talks to
  the kernel only through `ecall` (its own syscall convention, not
  SBI's) — preemptible and resumable like any other thread, now that
  `sepc`/`sstatus` are saved per-thread.
- **`SYS_EXIT`**: a U-mode program can terminate itself through the same
  `thread_exit()` a kernel thread's entry function returning into (Step
  7) already uses — a syscall away rather than a plain C `return`, since
  U-mode has no such thing as "returning into the kernel".
- **`sstatus.SUM`** *(superseded by Step 22 below — kept here for the
  project's own history, not as a description of current behavior)*:
  set correctly, rather than relying on QEMU not enforcing it — S-mode
  needed it to read/write a `PAGE_U` page, which `kernel_entry`'s own
  trap-frame push did the moment a U-mode thread trapped onto its own
  (`PAGE_U`-marked) stack. Removed once Step 22's dedicated kernel stack
  meant S-mode never touched a `PAGE_U` page at all.
- **Well-defined scheduler bookkeeping**: `yield()` no longer subtracts
  pointers to two unrelated objects (undefined behavior, even though it
  happened to produce a usable value) to detect the one case — the very
  first call — where `current_thread` isn't in the thread pool at all.
- **`printf`'s `%d` and `INT_MIN`**: fixed a signed-overflow bug (negating
  `INT_MIN` doesn't fit in an `int`) that no current caller happened to
  trigger, by computing the magnitude through unsigned arithmetic
  instead of negation.
- **16-byte stack alignment at boot**: `__stack_top` — loaded straight
  into `sp` before `kernel_main` ever runs — is now actually aligned to
  the 16 bytes the RISC-V calling convention requires at function entry,
  not just 4.
- **`sfence.vma` as a real compiler barrier**: it now carries a `memory`
  clobber, so the one instruction whose whole job is a memory-translation
  fence can't be treated by the optimizer as having no effect on memory
  at all.
- **`READ_CSR`/`WRITE_CSR` as real compiler barriers too**: every
  `csrr`/`csrw` in this kernel now carries the same `memory` clobber, for
  the same reason — nothing else stops the optimizer from treating a
  write to `satp`, `sstatus`, or `stvec` as having no effect on memory.
- **`kernel.h` include guard**: inert today (one translation unit
  includes it), but a standard `#ifndef`/`#define`/`#endif` guard either
  way, closing a gap Step 19's split left open.
- **Housekeeping**: removed `Makefile`'s dead `OBJCOPY` variable and
  fixed a stale comment in `kernel.h` pointing at a `kernel.c`
  definition that Step 19's split had already moved into the header.
- **A dedicated kernel stack for U-mode traps**: `kernel_entry_from_user`
  swaps to each thread's own kernel stack via `sscratch` before building
  its trap frame, instead of landing that frame on the U-mode program's
  own (`PAGE_U`-marked) stack -- a real gap left open since Step 11,
  closed without needing a spare register to track it. `sstatus.SUM`
  (Step 13) is gone with it: nothing left for it to permit.
- **`kernel_entry_from_user` re-arms `sscratch` on every return path**:
  not just the one that happens to call `yield()` -- a plain `SYS_PUTCHAR`
  ecall was leaving `sscratch` pointing at the wrong thing for the next
  trap, invisible only because `user_entry` never moves its own stack
  pointer between syscalls.
- **One shared register list for both trap entry points**: `kernel_entry`
  and `kernel_entry_from_user` used to carry the same 30-register
  save/restore sequence twice, verbatim -- the exact shape of risk that
  let Step 23's bug happen in the first place. Now defined once and
  reused by both, confirmed byte-identical in the generated code.
- **A second, independent U-mode thread**: `user_launcher_entry2`/
  `user_entry2`, printing `'V'` instead of `'U'` -- proving
  `kernel_entry_from_user`'s per-thread kernel stack and `stvec` target
  (Step 22) actually hold up with two U-mode threads getting preempted
  and resumed independently, not just the one that existed when that
  design was written and verified.
- **`launch_user_program`**: `user_launcher_entry`/`user_launcher_entry2`
  used to carry the same stack-allocation-and-mapping logic twice,
  verbatim, except for which U-mode program to jump to -- the same
  shape of risk Step 24 factored out of the trap entry points, this
  time for real C logic rather than a textual macro.
- **`SYS_YIELD`**: a U-mode program can now give up the CPU
  cooperatively, the same way a kernel thread's own `yield()` call
  always could, instead of only ever being preempted. `user_entry3`
  exercises it directly -- each `'W'` it prints lands on its own,
  separated by whatever else was runnable, proving the syscall actually
  transfers control rather than silently returning.
- **`yield()`'s own critical section is now interrupt-safe**: fixes a
  latent race where `kernel_main`'s one direct call to `yield()` (the
  only caller not already reached through a trap, hence not already
  protected by hardware clearing `sstatus.SIE` on entry) could have a
  timer interrupt land between `sscratch`/`stvec` being updated for the
  next thread and `switch_context()` actually switching onto its stack
  -- re-entering `yield()` before the first call finished and
  clobbering that thread's brand-new stack frame before it ever ran.
  Never observed in practice (the window is a handful of instructions,
  nowhere near QEMU's ~0.1s timer period), the same way Step 13's
  `sstatus.SUM` gap never visibly broke anything either.
- **`launch_user_program` sets `trap_vector` at the right moment now**:
  same root cause as the `yield()` fix above, one call deeper -- the
  struct field a later `yield()` dispatch reads to restore `stvec` was
  being written before `alloc_pages()`/`map_page()`'s own
  interrupts-enabled work, not atomically with `enter_user_mode`'s
  actual privilege/stack transition. A timer interrupt in that window
  could have this thread's own later resumption trap through
  `kernel_entry_from_user` while `sp` was still an ordinary kernel
  pointer, stomping its own in-progress stack. Moved next to
  `enter_user_mode`'s call, behind the same `csrci` pattern.
- **`alloc_pages()` is now atomic with respect to preemption**: its
  bump-allocator counter (`next_free`) had a read-check-increment that
  nothing stopped a timer interrupt from landing in the middle of --
  concretely reachable once `kernel_main`'s own thread-creation loop
  races against an already-dispatched thread's `launch_user_program()`
  call, both allocating stacks through the same counter. A single
  interrupt in that window (not two, unlike the previous two fixes)
  would hand the same physical memory to both callers. Fixed with
  `csrrci`, which atomically reads and clears `sstatus.SIE`, restoring
  the original value (not an unconditional re-enable) before returning.
- **`map_page()` is now atomic with respect to preemption too**: the
  same check-then-allocate shape as `alloc_pages()` above, deliberately
  left alone when that one was fixed since no call site concretely
  collides today (every `launch_user_program()` call maps a different
  address). Not reachable yet isn't the same as safe to leave -- fixed
  with the same `csrrci` pattern rather than left as a remembered risk
  for whenever that stops being true.
- **Global interrupts now turn on only once `kernel_main` is done
  creating threads**: `sstatus.SIE` used to be enabled well before its
  `thread_create()` loop finished, while `kernel_main` was still
  represented by `idle_thread` -- which `yield()` never schedules back
  to. A timer interrupt landing anywhere in that loop, once at least
  one call had already made some slot `RUNNABLE`, would switch straight
  into that thread and strand every remaining `thread_create()` call
  (and the function's own final `yield()`) forever, silently booting
  with fewer threads than intended. Moved the `sstatus.SIE` write to
  immediately before that final `yield()`; `sie`'s `STIE` bit and
  `arm_timer()` stay where they were, since neither depends on it.
- **One shared `panic()` instead of four hand-written halt loops**:
  `alloc_pages()`'s out-of-memory check, `handle_trap()`'s unknown-
  syscall and unexpected-trap cases, and `thread_create()`'s no-free-
  slots check each wrote out the same `for (;;) { wfi; }` loop by hand
  -- the same shape of risk Step 24 already fixed once for
  `kernel_entry`/`kernel_entry_from_user`'s register save/restore
  sequence. Each call site still prints its own message first; only
  the halt loop after it is now shared.
- **A shared `USER_PUTCHAR_LOOP_THEN_EXIT` macro for `user_entry`/
  `user_entry2`**: the two raw-asm U-mode programs were byte-for-byte
  identical except which character they printed -- the same shape of
  risk already fixed twice before at other layers (`launch_user_program`
  for the C-level stack setup `user_launcher_entry`/`user_launcher_entry2`
  used to duplicate, `SAVE_ALL_GPRS`/`RESTORE_ALL_GPRS` for
  `kernel_entry`/`kernel_entry_from_user`'s register list) but never
  applied to these two bodies themselves. `user_entry3` keeps its own
  separate body, since it genuinely differs (`SYS_YIELD` after every
  character), not just a different character.
- **`handle_trap`'s unknown-syscall panic reads `f->a3` with the right
  `va_arg` type now**: it used to print the syscall number with `%d`,
  which this project's own `printf` reads via `va_arg(ap, int)` -- but
  `f->a3` is `uint32_t`, a value read straight from a U-mode register
  this kernel never bounds, and C11 only excuses a signed/unsigned
  `va_arg` type mismatch when the value is representable in both types.
  A syscall number `>= 0x80000000` isn't, landing outside that
  exception and into undefined behavior on the read itself. Switched to
  `%x` (`va_arg(ap, unsigned)`, the type `f->a3` already is), matching
  the next `printf` down, which already uses `%x` for the same reason
  (`scause`/`sepc`, also raw unsigned register values).
- **`printf` no longer drops unrecognized format specifiers**: a
  conversion character its own `switch` doesn't handle (a typo like
  `%q`, say) used to match none of its cases and silently vanish --
  along with the `%` in front of it -- instead of printing anything,
  with no sign anything was wrong. No call site in this kernel has
  ever hit this (every one sticks to `%s`/`%d`/`%x`/`%%`), but a new
  `default:` case now prints the `%` and the character back out
  literally, the same thing the bare-trailing-`%` case already did,
  so a mistake like this shows up instead of disappearing.
- **Thread kernel stacks have overflow detection**: every thread's
  8KB kernel stack (`THREAD_STACK_SIZE`) had no check that a trap
  frame plus whatever that thread's own call chain pushed ever stayed
  inside it -- an overflow would silently corrupt whatever
  `alloc_pages()` handed out next instead of reporting anything wrong.
  `thread_init()` now writes a sentinel value to the very bottom of
  each new stack, and `yield()` checks it against `current_thread` on
  essentially every dispatch; a mismatch panics with `"stack overflow
  detected"` rather than letting the corruption spread silently. Not a
  substitute for a real guard page (which would catch the clobber at
  the exact instant it happens, not shortly after), but a real,
  working step toward it that fits this project's current scope.
- **The boot stack has overflow detection too**: the check above can't
  reach `idle_thread` (`kernel_main`'s own 128KB stack, reserved by
  `kernel.ld` rather than handed out by `alloc_pages()`, used right up
  until the first `yield()` hands off to a real thread), since it has
  no `struct thread`-tracked `stack_top` to check. `boot()` now writes
  the same sentinel value to `__boot_stack_bottom` before `kernel_main`
  ever runs, and `kernel_main` checks it back right before that first
  `yield()` -- the one remaining stack this kernel runs on now has the
  same overflow detection every per-thread stack already does.
- **`yield()` can no longer get interrupts stuck disabled outside a
  trap**: `yield()` disables `sstatus.SIE` for its own duration and
  relies on whatever resumes afterward (`sret`, or a new thread's own
  `thread_trampoline` dispatch) to re-enable it -- but its one early
  return (nothing else runnable) never goes through either, so a
  non-trap caller (`kernel_main`'s own final call, `thread_exit()`'s
  loop) hitting that exact branch would leave interrupts off for good.
  Not reachable by today's demo (`thread_a`/`thread_b`/`thread_c` never
  exit, so something is always runnable there), but `yield()` now
  re-enables interrupts on that path too, the same way every other path
  out of it already does.
- **`panic()` now guarantees its own halt instead of relying on every
  caller**: a bare `for (;;) { wfi; }` isn't actually unconditional --
  `wfi` can still wake on a *pending* timer interrupt with
  `sstatus.SIE` clear, and if `SIE` happened to be *set* at the time,
  that same interrupt would trap straight through `yield()` into a
  live thread, silently "recovering" from a condition declared
  unrecoverable. Every current call site happens to already have `SIE`
  disabled, but only by caller convention, not anything `panic()`
  itself enforced -- confirmed the gap was real with a temporary direct
  call to `panic()` right after `kernel_main` enables `SIE`, which let
  a live thread's output appear right after the panic message instead
  of a clean halt. `panic()` now disables interrupts itself before its
  `wfi` loop.
- **CI**: builds and boots the kernel under QEMU on every push and pull
  request (`.github/workflows/build-and-run.yml`), checking exactly
  what this project's own daily review already checks by hand -- no
  new compiler warning in either `kernel.c` or `kernel.h` (GCC
  attributes a diagnostic to whichever file the code actually lives
  in, not just the top-level translation unit, so both are checked),
  no panic, and the thread behavior `kernel_main` sets up for all
  eight threads it creates (`D`/`U`/`V` each one clean run of 5, `W`
  interleaved 5 times rather than bunched -- proof `SYS_YIELD`
  actually transfers control -- and `A`/`B`/`C`/`E` all still alive)
  staying correct.

## Source layout

`kernel.h` declares everything (types, macros, struct layouts, function
prototypes); `kernel.c` implements it, following the split used by
[*Operating System in 1,000 Lines*](https://github.com/nuta/operating-system-in-1000-lines)
itself (its own `kernel.h`/`kernel.c`, alongside `common.*` and `user.*`
for the pieces this project doesn't need a separate file for yet). The
"why" behind each piece stays as a comment in `kernel.c`, next to the
code it explains, not duplicated into the header.

See [`docs/JOURNAL.md`](docs/JOURNAL.md) for what each step does and why,
including two real bugs hit and fixed while building this (a PIE/
build-id linking issue that made QEMU jump into non-code bytes, and an
interrupt-enable bit that silently stayed cleared after switching into a
never-before-run thread).

`make run` now passes QEMU `-m 128M` explicitly: the page allocator's
region, reserved in `kernel.ld`, is sized against that assumption.

## Building and running

Everything runs inside QEMU's RISC-V `virt` machine — no real hardware
needed.

```sh
# Debian/Ubuntu
sudo apt-get install qemu-system-misc gcc-riscv64-linux-gnu \
    binutils-riscv64-linux-gnu opensbi

make run
```

Exit QEMU with `Ctrl-A X`.

## Why RV32 with a `riscv64-linux-gnu` compiler?

There's no separately-packaged bare-metal `riscv64-unknown-elf-gcc` in
Ubuntu's repos, but `gcc-riscv64-linux-gnu`'s RISC-V backend accepts
`-march=rv32imac_zicsr_zifencei -mabi=ilp32` and happily emits valid RV32
code — we just never link against its (rv64-only) libc, since the kernel is
built `-ffreestanding -nostdlib` throughout.
