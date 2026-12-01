/*
 * fdown.h - where Chromium keeps whether it enforces who owns a file
 * descriptor (base/files/scoped_file_linux.cc: g_is_ownership_enforced), found
 * in its code, which has no symbols for it.
 *
 * Its close() checks, for a descriptor some ScopedFD owns and while that flag
 * is set, and crashes ("Crashing due to FD ownership violation"). A child of
 * fork() clears the table of who owns what (ResetFDOwnership()) before it
 * execs: its own copy, on Linux; the parent's, under gx, where a child of
 * fork() is one of vfork, in its parent's memory (process.c). The parent then
 * crashed closing its own descriptors. The flag is only a check for
 * mistakes: process.c clears it.
 *
 * The way to it: the message is in the read-only data; the one function
 * whose code makes its address (ADRP, ADD) is the one that crashes; the
 * functions that call it (BL) read the flag just before, with a load-acquire
 * of a byte (LDARB) from an address made the same way (ADRP, ADD) and used
 * as it is, not as the base of a table (which the table of owners is, an
 * index added to it before its LDARB).
 *
 * mem(vaddr) gives where an address of the program can be read.
 */
#include <stdint.h>
#include <string.h>

#ifndef FDOWN_DEBUG
#define FDOWN_DEBUG(...)
#endif

typedef const uint8_t *(*fdown_mem_fn)(void *ctx, uint64_t vaddr);

static uint32_t fdown_insn(fdown_mem_fn mem, void *ctx, uint64_t pc)
{
	const uint8_t *p = mem(ctx, pc);

	return p ? (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24 : 0;
}

/* ADRP at pc then ADD of the same register: the address made, or 0. */
static uint64_t fdown_adrp_add(fdown_mem_fn mem, void *ctx, uint64_t pc, int *reg)
{
	uint32_t a = fdown_insn(mem, ctx, pc), b;
	int64_t imm;
	uint64_t page;

	if ((a & 0x9f000000) != 0x90000000)
		return 0;
	imm = ((int64_t)((a >> 5) & 0x7ffff) << 2 | ((a >> 29) & 3)) << 12;
	if (imm & (1LL << 32))
		imm -= 1LL << 33;
	page = (pc & ~0xfffULL) + imm;
	b = fdown_insn(mem, ctx, pc + 4);
	/* ADD (immediate), 64 bits, same register in and out, no shift. */
	if ((b & 0xffc00000) != 0x91000000 || (b & 31) != (a & 31) || ((b >> 5) & 31) != (a & 31))
		return 0;
	*reg = a & 31;
	return page + ((b >> 10) & 0xfff);
}

/*
 * The loads of the flag (ADRP, ADD to it, then LDARB from the register): up
 * to max of their addresses in at[]; returns how many.
 */
static int fdown_loads(fdown_mem_fn mem, void *ctx, uint64_t text_lo, uint64_t text_hi, uint64_t flag,
		       uint64_t *at, int max)
{
	int n = 0;

	for (uint64_t pc = text_lo; pc + 12 <= text_hi && n < max; pc += 4) {
		int reg;
		uint32_t next;

		if (fdown_adrp_add(mem, ctx, pc, &reg) != flag)
			continue;
		next = fdown_insn(mem, ctx, pc + 8);
		if ((next & 0xfffffc00) == 0x08dffc00 && ((next >> 5) & 31) == reg)
			at[n++] = pc + 8;
	}
	return n;
}

/*
 * Returns the flag's address, or 0. text: the code, rodata: where the message
 * may be; data_lo/data_hi: where the flag may be (the program's writable
 * data). find(ctx, lo, hi, needle) looks for bytes in the program's memory.
 */
static uint64_t fdown_find(fdown_mem_fn mem, void *ctx, uint64_t text_lo, uint64_t text_hi, uint64_t message,
			   uint64_t data_lo, uint64_t data_hi)
{
	uint64_t crash = 0;

	/* The function that prints the message: its first instruction, the
	 * nearest "stp x29, x30, [sp, #-n]!" or "sub sp" before the ADRP. */
	for (uint64_t pc = text_lo; pc + 8 <= text_hi && !crash; pc += 4) {
		int reg;

		if (fdown_adrp_add(mem, ctx, pc, &reg) != message)
			continue;
		FDOWN_DEBUG("message made at %#lx\n", (unsigned long)pc);
		for (uint64_t back = pc; back >= text_lo && back + 64 > pc; back -= 4) {
			uint32_t i = fdown_insn(mem, ctx, back);

			if ((i & 0xffc07fff) == 0xa9807bfd) {  /* stp x29, x30, [sp, #-n]! */
				uint32_t before = fdown_insn(mem, ctx, back - 4);

				crash = back;
				/* With what may come first: PACIASP, BTI c. */
				if (before == 0xd503233f || before == 0xd503245f)
					crash = back - 4;
				break;
			}
		}
	}
	FDOWN_DEBUG("crash function at %#lx\n", (unsigned long)crash);
	if (!crash)
		return 0;
	/* Its callers, and what they load just before calling it. */
	for (uint64_t pc = text_lo; pc + 4 <= text_hi; pc += 4) {
		uint32_t i = fdown_insn(mem, ctx, pc);
		int64_t off;

		if ((i & 0xfc000000) != 0x94000000)   /* BL */
			continue;
		off = (int64_t)(i & 0x3ffffff) << 2;
		if (off & (1LL << 27))
			off -= 1LL << 28;
		if (pc + off != crash)
			continue;
		FDOWN_DEBUG("called from %#lx\n", (unsigned long)pc);
		for (uint64_t at = pc > text_lo + 160 ? pc - 160 : text_lo; at < pc; at += 4) {
			int reg;
			uint64_t addr = fdown_adrp_add(mem, ctx, at, &reg);

			if (addr)
				FDOWN_DEBUG("  %#lx makes %#lx, then %08x\n", (unsigned long)at, (unsigned long)addr,
					    fdown_insn(mem, ctx, at + 8));
			if (!addr || addr < data_lo || addr >= data_hi)
				continue;
			/* The next instruction loads a byte from it as it is:
			 * LDARB w?, [x<reg>]. */
			uint32_t next = fdown_insn(mem, ctx, at + 8);

			if ((next & 0xfffffc00) == 0x08dffc00 && ((next >> 5) & 31) == reg)
				return addr;
		}
	}
	return 0;
}
