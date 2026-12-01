/*
 * process.c - libgxproc.so, loaded ahead of a browser (LD_PRELOAD) when it
 * runs as several processes: its fork() is gx's vfork.
 *
 * There is one address space under gx, and a child cannot have a copy of
 * it: it runs on its parent's stack, in its parent's memory, until it calls
 * execve, as the child of a vfork does (gsys.c, do_vfork()). glibc's fork()
 * would have it reinitialise the locks of malloc and stdio, put the other
 * threads' stacks back in the cache, run the atfork handlers: all of it in
 * the parent's memory, under its threads' feet. What a program does between
 * fork() and execve when it starts another (Chromium's LaunchProcess()) is
 * made to be safe in a child of vfork: no malloc, no locks. So fork() is the
 * syscall alone.
 *
 * Almost: Chromium's child also clears the table of which descriptors are
 * owned (ResetFDOwnership()), which here is its parent's, and Chromium checks
 * that table when it closes one and crashes when it does not agree (its
 * children did too, as they started). That check is a guard against mistakes:
 * it is turned off, in every process, by having the code that reads whether
 * it is on read "no" (fdown.h). The first process looks for that code; the
 * others are told where it is (GXPROC_FDOWN, offsets in the program).
 */
#define _GNU_SOURCE
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>
#include "fdown.h"

#define GX_SYS_VFORK 0x47580003
#define MAX_LOADS 8

static const uint8_t *here(void *ctx, uint64_t addr)
{
	(void)ctx;
	return (const uint8_t *)addr;
}

struct program {
	uint64_t base, text_lo, text_hi, data_lo, data_hi, message;
};

/* The program's own segments (the first object dl_iterate_phdr() gives,
 * with no name), and where the message is in its read-only data. */
static int program_segments(struct dl_phdr_info *info, size_t size, void *arg)
{
	static const char msg[] = "Crashing due to FD ownership violation";
	struct program *p = arg;

	(void)size;
	if (info->dlpi_name && info->dlpi_name[0])
		return 1;   /* not the program: nothing more to see */
	p->base = info->dlpi_addr;
	p->data_lo = ~0UL;
	for (int i = 0; i < info->dlpi_phnum; i++) {
		const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
		uint64_t at = info->dlpi_addr + ph->p_vaddr;

		if (ph->p_type != PT_LOAD)
			continue;
		if (ph->p_flags & PF_X) {
			p->text_lo = at;
			p->text_hi = at + ph->p_filesz;
		} else if (ph->p_flags & PF_W) {
			if (at < p->data_lo)
				p->data_lo = at;
			if (at + ph->p_memsz > p->data_hi)
				p->data_hi = at + ph->p_memsz;
		} else if (!p->message) {
			void *hit = memmem((void *)at, ph->p_filesz, msg, sizeof(msg) - 1);

			if (hit)
				p->message = (uint64_t)hit;
		}
	}
	return 1;
}

static void say(const char *s)
{
	ssize_t r = write(2, s, strlen(s));

	(void)r;
}

/* The LDARB at pc becomes "mov w<t>, #0": the check always reads off. */
static int patch_load(uint64_t pc)
{
	uint32_t *insn = (uint32_t *)pc;
	uintptr_t page = pc & ~4095UL;

	if ((*insn & 0xfffffc00) != 0x08dffc00)
		return -1;
	if (mprotect((void *)page, 4096, PROT_READ | PROT_WRITE | PROT_EXEC))
		return -1;
	*insn = 0x52800000 | (*insn & 31);
	__builtin___clear_cache((char *)insn, (char *)(insn + 1));
	mprotect((void *)page, 4096, PROT_READ | PROT_EXEC);
	return 0;
}

__attribute__((constructor)) static void fd_ownership_checks_off(void)
{
	struct program p = { 0 };
	uint64_t at[MAX_LOADS];
	const char *told = getenv("GXPROC_FDOWN");
	char env[MAX_LOADS * 20 + 1] = "", *s;
	int n = 0, patched = 0;

	dl_iterate_phdr(program_segments, &p);
	if (!p.text_lo)
		return;
	if (told) {
		/* Where the first process found it, in the same program. */
		for (s = (char *)told; *s && n < MAX_LOADS; s++) {
			at[n++] = p.base + strtoull(s, &s, 16);
			if (!*s)
				break;
		}
	} else {
		uint64_t flag;

		if (!p.message)
			return;   /* not Chromium */
		flag = fdown_find(here, NULL, p.text_lo, p.text_hi, p.message, p.data_lo, p.data_hi);
		if (flag) {
			n = fdown_loads(here, NULL, p.text_lo, p.text_hi, flag, at, MAX_LOADS);
			__atomic_store_n((uint8_t *)flag, 0, __ATOMIC_SEQ_CST);
		}
		for (int i = 0; i < n; i++)
			snprintf(env + strlen(env), sizeof(env) - strlen(env), "%s%lx", i ? "," : "",
				 (unsigned long)(at[i] - p.base));
		if (n)
			setenv("GXPROC_FDOWN", env, 1);
	}
	for (int i = 0; i < n; i++)
		patched += !patch_load(at[i]);
	if (!told || patched != n) {
		char line[96];

		snprintf(line, sizeof(line), "gxproc: FD ownership checks off at %d of %d places\n", patched, n);
		say(line);
	}
}

pid_t fork(void)
{
	return syscall(GX_SYS_VFORK);
}

pid_t vfork(void)
{
	return syscall(GX_SYS_VFORK);
}
