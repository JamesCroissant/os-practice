ENTRY(boot)

SECTIONS {
    /* OpenSBI (fw_dynamic) jumps to S-mode here on the QEMU "virt" machine. */
    . = 0x80200000;
    __kernel_base = .;

    .text :{
        KEEP(*(.text.boot));
        *(.text);
    }

    /* Every small U-mode program (user_entry, user_entry2, user_entry3,
       all __attribute__((section(".text.user")))) shares this one
       page-aligned output section instead of matching the generic .text
       above (which, on purpose, no longer globs .text.* -- it needs the
       PAGE_U bit set on its mapping, and S-mode can never execute a
       PAGE_U page (see Step 11's journal entry), so it must not share a
       page with any code the kernel itself runs. */
    . = ALIGN(4096);
    __user_text_start = .;
    .text.user : {
        *(.text.user)
    }
    . = ALIGN(4096);
    __user_text_end = .;

    .rodata : ALIGN(4) {
        *(.rodata .rodata.*);
    }

    .data : ALIGN(4) {
        *(.data .data.*);
    }

    .bss : ALIGN(4) {
        __bss = .;
        *(.bss .bss.* .sbss .sbss.*);
        __bss_end = .;
    }

    /* ALIGN(16), not ALIGN(4): boot() loads this straight into sp before
       jumping to kernel_main, and the RISC-V calling convention requires
       sp to be 16-byte aligned at function entry, not just 4-byte --
       128KB (a multiple of 16) preserves whatever alignment this starts
       at, so getting __stack_top itself 16-aligned depends on aligning
       the *base* to 16, not 4. */
    . = ALIGN(16);
    /* __boot_stack_bottom marks the lowest address of this reservation,
       the same way __free_ram marks the start of the range below it --
       boot() writes a canary word here, right before jumping to
       kernel_main, so an overflow of this stack (kernel_main's own,
       until the first yield() hands off to a real thread) can be
       detected the same way check_stack_canary() already catches one on
       a per-thread stack. */
    __boot_stack_bottom = .;
    . += 128 * 1024; /* 128KB kernel stack */
    __stack_top = .;

    /* Everything past here, up to the end of RAM (see Makefile's -m 128M),
       is handed out by alloc_pages() -- a page allocator has to own a
       range it's sure nothing else is using. */
    . = ALIGN(4096);
    __free_ram = .;
    . += 64 * 1024 * 1024; /* 64MB, well inside the 128MB RAM given to QEMU */
    __free_ram_end = .;
}
