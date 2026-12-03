/*
 * gmem.c - the guest's address space.
 *
 * LKL has no MMU, so mmap/munmap/mprotect/brk are ours. One arena is reserved
 * from the host and a byte per page says what is mapped there. File mappings
 * are private copies read through LKL. Executable file mappings get their
 * `svc #0` instructions patched as they are mapped, which is what lets ld.so
 * and dlopen() load libraries we never saw.
 *
 * Anonymous memory that is not code ("data": heaps, stacks) is always readable
 * and writable for the host, whatever protection the guest gives it, and is
 * committed 256 KB at a time when the guest commits pieces of a reservation.
 * The guest cannot tell: there are no signals here, so a protection it sets is
 * only ever a fault it does not want. The host can: its kernel keeps a record
 * per run of pages mapped alike, out of a store that runs out (Horizon stops
 * serving the process at about ten thousand), and an allocator that commits
 * its memory sixteen kilobytes at a time makes one run of each.
 *
 * Shared file mappings (MAP_SHARED) are views of one copy of the file, made
 * of memory the host can map at several addresses. The copy is written back
 * to the file when its last view goes, so that a later mapping finds it. On
 * a host without such memory, every view of a file is at the same address.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include "gx.h"

/* How much address space the guest gets. Reserving costs nothing, and some
 * programs reserve a lot (Chromium's allocators take tens of gigabytes). */
#ifndef GX_ARENA_SIZE
#define GX_ARENA_SIZE (4UL << 30)
#endif
#define ARENA_MIN (1UL << 30)
#define BRK_SIZE (256UL << 20)

#define PG_USED 0x80
#define PG_COMMITTED 0x40
#define PG_SHARED 0x20   /* a view of a shared file */
#define PG_COPY 0x10     /* the one copy of a shared file, where views cannot be told apart */
#define PG_HOLE 0x08     /* not ours: the host could not reserve it */
#define PG_PROT 0x07

#define SVC0 0xD4000001u
#define VENEER_SIZE 32
#define BRANCH_RANGE (128L << 20)
#define MAX_IMAGES 1024
/* What data is committed by, inside reservations. Large, because a host may
 * pay for every piece it is asked to map whatever its size: Horizon keeps two
 * records per piece, never merged with their neighbours, and has room for
 * about ten thousand in all; a browser with a gigabyte of data in pieces of
 * 256 KB went through them. */
#define DATA_UNIT (1UL << 20)
#define DATA_PROT (GX_PROT_READ | GX_PROT_WRITE)
/* ld.so's reservation for one library goes with the images (code may only be
 * there on the Switch 2). Firefox's libxul is one ~160 MB library: a 64 MB cap
 * left its reservation among the data, and its code could not be executed. */
#define LIBRARY_RESERVATION_MAX (320UL << 20)   /* see find_free_anonymous() */
#define MAX_SHARED 512
#define MAX_VIEWS 4096
#define MAX_CHUNKS 256
#define KEEP_MAX 24            /* files kept without a view before a clean-up */
#define RAMFS_MAGIC 0x858458f6L
#define CHUNK_MAX_PAGES 4096   /* 16 MB */
#define MADV_DONTNEED 4

/* An image is one non-fixed file mapping (what ld.so makes first for each
 * library) followed by the pool its veneers are taken from. */
struct image {
	uint64_t start, end;
	uint64_t pool, pool_end, pool_next;
};

/*
 * A piece of the host's shared memory. Hosts only map such a piece whole, and
 * may have few to give (Horizon has 80 for the whole console): a large shared
 * file has a chunk of its own, and small ones are put together in chunks of
 * the size the host suggests.
 */
struct chunk {
	uint64_t addr, size;   /* our own mapping of it; size is 0 when the slot is free */
	uint64_t used;         /* pages of it that files have */
	int handle;
	int pooled;            /* shared between files, by chunk_pages[] */
};

/* A file with shared mappings: its contents while it has some. */
struct shared {
	uint64_t dev, ino;
	uint64_t addr, size;   /* where we see all of it, to load and save it */
	struct chunk *chunk;   /* NULL: the host has no shared memory, views are at addr */
	uint64_t off;          /* where the file is in its chunk */
	int views;             /* mappings the guest has of it */
	int kept;              /* without views, but the file may be mapped again */
	int fd;                /* the file, to write the copy back */
	int own;               /* fd is an opening of our own: see is_dead() */
	int written;           /* some view was writable */
};

/* A view maps the whole chunk of its file; the guest has the part it asked
 * for. */
struct view {
	uint64_t base;         /* where the chunk is mapped for this view */
	uint64_t addr, pages;  /* the guest's part; pages is 0 when the slot is free */
	struct shared *object;
};

static struct chunk chunks[MAX_CHUNKS];
static uint8_t chunk_pages[MAX_CHUNKS][CHUNK_MAX_PAGES];
static struct shared shared[MAX_SHARED];
static struct view views[MAX_VIEWS];
static uint8_t *arena;
static uint8_t *page_state;     /* a byte a page of the arena */
#define BLOCK_PAGES 512UL
static uint8_t *block_owner;    /* a byte a block: 0, nobody's yet; or a process's number + 1 */
uint64_t gx_arena_want = GX_ARENA_SIZE;
static uint64_t arena_size;    /* what the host could reserve */
static uint64_t search_hint[2];
/* Where each kind of memory goes (host_arena_window()), in pages of the
 * arena: [window_lo, window_hi). */
static uint64_t window_lo[2], window_hi[2];
static struct image images[MAX_IMAGES];
static uint64_t brk_start, brk_cur;
static struct host_lock *lock;

static inline uint64_t page_of(uint64_t addr) { return (addr - (uint64_t)arena) / GX_PAGE; }
static inline int in_arena(uint64_t addr, uint64_t len)
{
	return addr >= (uint64_t)arena && len <= arena_size &&
	       addr - (uint64_t)arena <= arena_size - len;
}

int gmem_init(void)
{
	size_t size = gx_arena_want;

	/* As much as asked for if the host has it, less otherwise: programs
	 * that reserve a lot will find out. */
	arena = host_reserve(&size);
	arena_size = GX_PAGE_DOWN(size);
	void *hole;

	if (!arena || arena_size < ARENA_MIN || arena_size > gx_arena_want)
		return -1;
	page_state = calloc(arena_size / GX_PAGE, 1);
	block_owner = calloc(arena_size / GX_PAGE / BLOCK_PAGES + 1, 1);
	if (!page_state || !block_owner)
		return -1;
	for (int i = 0; host_reserved_hole(i, &hole, &size); i++) {
		uint64_t from = GX_PAGE_DOWN(hole), to = GX_PAGE_UP((uint64_t)hole + size);

		if (in_arena(from, to - from))
			memset(&page_state[page_of(from)], PG_USED | PG_HOLE, (to - from) / GX_PAGE);
	}
	for (int kind = GX_ARENA_DATA; kind <= GX_ARENA_IMAGES; kind++) {
		uint64_t start = (uint64_t)arena, end = (uint64_t)arena + arena_size;

		host_arena_window(kind, &start, &end);
		if (start < (uint64_t)arena)
			start = (uint64_t)arena;
		if (end > (uint64_t)arena + arena_size || end <= start)
			end = (uint64_t)arena + arena_size;
		window_lo[kind] = search_hint[kind] = page_of(GX_PAGE_UP(start));
		window_hi[kind] = page_of(GX_PAGE_DOWN(end));
	}
	lock = host_lock_new();
	return 0;
}

/*
 * Whose the memory is. The guest's processes (gsys.c) share the arena, and
 * what one of them has mapped is to go when it ends, which it does not undo
 * itself. The arena is the processes' by blocks of 2 MB: a block belongs to
 * the first process that is given addresses in it, and the others are given
 * none there, until all of it goes with its process (gmem_release_owner()).
 * The process is the calling thread's: gmem_owner() says which, the first
 * (0) when nothing was said.
 */
static __thread uint8_t cur_owner;

void gmem_owner(int process) { cur_owner = (uint8_t)process; }

/* Whether the calling thread's next reservations are ld.so's (gsys.c). */
static __thread int cur_from_loader = -1;   /* not said: as if it were */

void gmem_from_loader(int yes) { cur_from_loader = yes; }

/* Processes that use little memory (a browser's utility processes): their
 * reservations of 32 GB may have the host's pages closer to the start of a
 * half (find_free_over_holes()), which gives more places for them all. */
static uint8_t light_owner[256];

void gmem_owner_light(int process, int light) { light_owner[(uint8_t)process] = !!light; }

static inline int others(uint64_t page)
{
	uint8_t o = block_owner[page / BLOCK_PAGES];

	return o && o != cur_owner + 1;
}

static void own(uint64_t first, uint64_t pages)
{
	if (!pages)
		return;
	for (uint64_t b = first / BLOCK_PAGES; b <= (first + pages - 1) / BLOCK_PAGES; b++)
		if (!block_owner[b])
			block_owner[b] = cur_owner + 1;
}

/* Finds free pages for a kind of memory at an address that is a multiple of
 * align bytes. */
static uint64_t find_free_aligned_plain(uint64_t pages, uint64_t align, int kind)
{
	for (int pass = 0; pass < 2; pass++) {
		uint64_t addr = (uint64_t)arena + (pass ? window_lo[kind] : search_hint[kind]) * GX_PAGE;

		for (;;) {
			uint64_t first, p;
			int theirs = 0;

			addr = (addr + align - 1) & ~(align - 1);
			first = page_of(addr);
			if (first >= window_hi[kind] || pages > window_hi[kind] - first)
				break;
			for (p = first; p < first + pages && !(page_state[p] & PG_USED); p++) {
				if ((p == first || !(p % BLOCK_PAGES)) && others(p)) {
					theirs = 1;
					break;
				}
			}
			if (p == first + pages) {
				if (align == GX_PAGE)
					search_hint[kind] = p;
				own(first, pages);
				return addr;
			}
			/* Past the page in use, or the other process's block. */
			if (theirs)
				p |= BLOCK_PAGES - 1;
			addr = (uint64_t)arena + (p + 1) * GX_PAGE;
		}
	}
	return 0;
}

/*
 * The smaller mappings (programs, heaps, stacks: less than a gigabyte each)
 * first where a reservation of 32 GB can never be, because of the host's own
 * pages (slot_big_capable(), once, before the guest has anything): from the
 * bottom of the arena they took the places of 32 GB one after another, a
 * copy of the browser's program for each process (430 MB), and a fourth
 * process found none for its cage (Oilpan: Out of memory).
 */
#define BIG_SLOT_SIZE (32UL << 30)
#define MAX_SMALL_REGIONS 32
static uint64_t small_lo[MAX_SMALL_REGIONS], small_hi[MAX_SMALL_REGIONS], small_hint[MAX_SMALL_REGIONS];
static int small_regions = -1;
static int one_window(void);
static int same_windows(void);
static int slot_big_capable(uint64_t slot);

static void find_small_regions(void)
{
	uint64_t lo = (uint64_t)arena, hi = lo + arena_size;

	small_regions = 0;
	for (uint64_t slot = lo & ~(BIG_SLOT_SIZE - 1); slot < hi && small_regions < MAX_SMALL_REGIONS;
	     slot += BIG_SLOT_SIZE) {
		uint64_t from = slot < lo ? lo : slot, to = slot + BIG_SLOT_SIZE > hi ? hi : slot + BIG_SLOT_SIZE;

		if (slot >= lo && slot + BIG_SLOT_SIZE <= hi && slot_big_capable(slot))
			continue;
		small_lo[small_regions] = small_hint[small_regions] = page_of(from);
		small_hi[small_regions] = page_of(to);
		small_regions++;
	}
	host_log("gx: %d places of 32 GB for the smaller mappings\n", small_regions);
}

static uint64_t find_free_in_region(uint64_t pages, uint64_t align, int r)
{
	for (int pass = 0; pass < 2; pass++) {
		uint64_t addr = (uint64_t)arena + (pass ? small_lo[r] : small_hint[r]) * GX_PAGE;

		for (;;) {
			uint64_t first, p;
			int theirs = 0;

			addr = (addr + align - 1) & ~(align - 1);
			first = page_of(addr);
			if (first >= small_hi[r] || pages > small_hi[r] - first)
				break;
			for (p = first; p < first + pages && !(page_state[p] & PG_USED); p++) {
				if ((p == first || !(p % BLOCK_PAGES)) && others(p)) {
					theirs = 1;
					break;
				}
			}
			if (p == first + pages) {
				if (align == GX_PAGE)
					small_hint[r] = p;
				own(first, pages);
				return addr;
			}
			if (theirs)
				p |= BLOCK_PAGES - 1;
			addr = (uint64_t)arena + (p + 1) * GX_PAGE;
		}
	}
	return 0;
}

/* -P: several processes, each wanting places of 32 GB (gx.h). */
int gmem_keep_big_places;
int gx_commit_anon;   /* see host_nx.c, pool_take_skewed() */
int gx_foreign_seen;

/* Addresses the kernel has something of its own at, met there (host_commit()
 * refused): never the guest's from now on. Under the lock. */
void gmem_mark_hole(uint64_t addr, uint64_t len)
{
	if (!in_arena(addr, len))
		return;
	for (uint64_t p = page_of(addr); p < page_of(addr) + GX_PAGE_UP(len) / GX_PAGE; p++)
		page_state[p] |= PG_HOLE;
	gx_foreign_seen = 1;
}

static uint64_t find_free_aligned(uint64_t pages, uint64_t align, int kind)
{
	if (gmem_keep_big_places && pages * GX_PAGE < (1UL << 30) &&
	    (kind == GX_ARENA_DATA || kind == GX_ARENA_IMAGES) && one_window()) {
		if (small_regions < 0)
			find_small_regions();
		for (int r = 0; r < small_regions; r++) {
			uint64_t addr;

			/* With windows apart (gmem_big_anywhere), only the places
			 * in this kind's own: the programs' copies (380 MB each)
			 * took a place of 32 GB of their own a renderer then had
			 * none of. */
			if (!same_windows() && (small_lo[r] < window_lo[kind] || small_hi[r] > window_hi[kind]))
				continue;
			addr = find_free_in_region(pages, align, r);

			if (addr)
				return addr;
		}
	}
	return find_free_aligned_plain(pages, align, kind);
}

/* Pages from first on are free again: the next search of their window may
 * start there. */
static void freed_from(uint64_t first)
{
	for (int kind = GX_ARENA_DATA; kind <= GX_ARENA_IMAGES; kind++)
		if (first >= window_lo[kind] && first < window_hi[kind] && first < search_hint[kind])
			search_hint[kind] = first;
	for (int r = 0; r < small_regions; r++)
		if (first >= small_lo[r] && first < small_hi[r] && first < small_hint[r])
			small_hint[r] = first;
}

/* The data and the images have the same window, the whole arena (the
 * Switch, the PC): not the Switch 2's windows apart (host_arena_window()). */
static int same_windows(void)
{
	return window_lo[GX_ARENA_DATA] == window_lo[GX_ARENA_IMAGES] &&
	       window_hi[GX_ARENA_DATA] == window_hi[GX_ARENA_IMAGES] && window_lo[GX_ARENA_DATA] == 0 &&
	       window_hi[GX_ARENA_DATA] == arena_size / GX_PAGE;
}

/* Set by a host whose data may be anywhere in the arena though its windows
 * differ (the Switch 2 with kaiHEN's process memory commands: data in the
 * alias region first, images out of it): reservations of gigabytes are then
 * placed in the whole arena, as with one window. */
int gmem_big_anywhere;

/* Where reservations of gigabytes may go: the whole arena. */
static int one_window(void)
{
	return gmem_big_anywhere || same_windows();
}

/* The same from the top of the arena down: the highest that fits. */
static uint64_t find_free_aligned_down(uint64_t pages, uint64_t align)
{
	uint64_t lo = (uint64_t)arena, size = pages * GX_PAGE, addr;

	if (size > arena_size)
		return 0;
	addr = (lo + arena_size - size) & ~(align - 1);
	while (addr >= lo) {
		uint64_t first = page_of(addr), p = first + pages, used;
		int theirs = 0;

		while (p > first && !(page_state[p - 1] & PG_USED)) {
			if ((p == first + pages || !(p % BLOCK_PAGES)) && others(p - 1)) {
				theirs = 1;
				break;
			}
			p--;
		}
		if (p == first) {
			own(first, pages);
			return addr;
		}
		/* Below the page in use, or the other process's block, then. */
		if (theirs)
			p = ((p - 1) & ~(BLOCK_PAGES - 1)) + 1;
		used = lo + (p - 1) * GX_PAGE;
		if (used < lo + size)
			return 0;
		addr = (used - size) & ~(align - 1);
	}
	return 0;
}

/*
 * The largest reservations are of 32 GB at a multiple of 32 GB (an
 * allocator's pools, a heap's cage), of which the arena has a dozen places,
 * and each process of a browser takes one to three: a place that a smaller
 * reservation has gone into is lost to them. So the smaller ones (1 GB and
 * more) go first where a place is already begun, by them or by something the
 * host has there: the highest such address, or 0.
 */
#define BIG_SLOT (32UL << 30)

static int slot_untouched(uint64_t slot)
{
	uint64_t lo = (uint64_t)arena, from = slot < lo ? lo : slot, to = slot + BIG_SLOT;
	const uint8_t *s;
	uint64_t n;

	if (to > lo + arena_size)
		to = lo + arena_size;
	s = &page_state[page_of(from)];
	n = (to - from) / GX_PAGE;
	for (; n && ((uintptr_t)s & 7); s++, n--)
		if (*s)
			return 0;
	for (; n >= 8; s += 8, n -= 8)
		if (*(const uint64_t *)s)
			return 0;
	for (; n; s++, n--)
		if (*s)
			return 0;
	return 1;
}

static int slot_big_capable(uint64_t slot);

/* First (keep_big) not in a place that could still have a 32 GB reservation
 * over the host's pages (find_free_over_holes()): those are as precious as
 * the untouched ones. */
static uint64_t find_free_in_used_slot_pass(uint64_t pages, uint64_t align, int keep_big)
{
	uint64_t lo = (uint64_t)arena, size = pages * GX_PAGE, base = lo & ~(BIG_SLOT - 1);
	uint8_t precious[64];
	unsigned slots;

	if (size > arena_size)
		return 0;
	/* Which places are not to be touched, once: none of a candidate's. A
	 * place cut by the ends of the arena never has 32 GB: the best of all
	 * for the smaller ones. */
	slots = (unsigned)((lo + arena_size - base + BIG_SLOT - 1) / BIG_SLOT);
	if (slots > sizeof(precious))
		slots = sizeof(precious);
	for (unsigned k = 0; k < slots; k++) {
		uint64_t slot = base + k * BIG_SLOT;
		int whole = slot >= lo && slot + BIG_SLOT <= lo + arena_size;

		precious[k] = whole && (slot_untouched(slot) || (keep_big && slot_big_capable(slot)));
	}
	for (uint64_t addr = (lo + arena_size - size) & ~(align - 1); addr >= lo && addr >= align; addr -= align) {
		uint64_t first = page_of(addr), p;
		unsigned k0 = (unsigned)((addr - base) / BIG_SLOT), k1 = (unsigned)((addr + size - 1 - base) / BIG_SLOT);
		int skip = 0;

		for (unsigned k = k0; k <= k1 && k < slots; k++)
			skip |= precious[k];
		if (skip) {
			/* The next candidate that ends before this place. */
			uint64_t below = base + (uint64_t)k0 * BIG_SLOT;

			for (unsigned k = k0; k <= k1 && k < slots; k++)
				if (precious[k]) {
					below = base + (uint64_t)k * BIG_SLOT;
					break;
				}
			if (below < size + align + lo)
				break;
			if (((below - size) & ~(align - 1)) + align < addr)
				addr = ((below - size) & ~(align - 1)) + align;
			continue;
		}
		for (p = first; p < first + pages && !(page_state[p] & PG_USED); p++)
			if ((p == first || !(p % BLOCK_PAGES)) && others(p))
				break;
		if (p == first + pages) {
			own(first, pages);
			return addr;
		}
		/* None that has page p in it: the next one ends before it. */
		{
			uint64_t below = lo + p * GX_PAGE;

			if (below >= size + align && ((below - size) & ~(align - 1)) + align < addr)
				addr = ((below - size) & ~(align - 1)) + align;
		}
	}
	return 0;
}

/*
 * And when there is no such place left: the host has small things of its own
 * all over its address space, where its kernel put them, and few stretches of
 * 32 GB at a multiple of 32 GB are without one (three or four of a dozen,
 * seen). What reserves that much uses little of it, from the start of each
 * half: an allocator's two pools of 16 GB, a heap's cage. So a reservation of
 * 16 GB or more may have the host's pages in it, where they are 6 GB or more
 * into a 16 GB half; the guest is refused memory there if it ever gets that
 * far (gmem_mprotect()), and they stay the host's (commit(), unmap_range()).
 */
#define HOLE_HALF (16UL << 30)
/* 3 GB: all of the guest's memory is 1.9 GB, and what a pool or a cage
 * takes from the start of a half stays well below it. With 6 GB, two of the
 * places that have the host's pages early in a half were lost, and a fourth
 * process of a browser found none (HandlePoolAllocFailure). */
#define HOLE_CLEAR (3UL << 30)

/* Whether a 32 GB reservation could go at slot: nothing of the guest's in
 * it, and the host's pages only where find_free_over_holes() takes them. */
static int slot_big_capable(uint64_t slot)
{
	uint64_t lo = (uint64_t)arena, first, n;

	if (slot < lo || slot + BIG_SLOT > lo + arena_size)
		return 0;
	first = page_of(slot);
	n = BIG_SLOT / GX_PAGE;
	for (uint64_t i = 0; i < n; i++) {
		uint8_t s;

		if (!(i & 7) && i + 8 <= n && !*(const uint64_t *)&page_state[first + i]) {
			i += 7;
			continue;
		}
		s = page_state[first + i];
		if (!(s & PG_USED))
			continue;
		if (!(s & PG_HOLE) || (i * GX_PAGE) % HOLE_HALF < HOLE_CLEAR)
			return 0;
	}
	return 1;
}

static uint64_t find_free_in_used_slot(uint64_t pages, uint64_t align)
{
	uint64_t addr = find_free_in_used_slot_pass(pages, align, 1);

	/* Then less aligned, still out of the places that could have 32 GB:
	 * PartitionAlloc's metadata (16 GB) and V8's sandbox (20 GB) took two
	 * of them for the alignment gmem gives (their size's), which they may
	 * not need; who needs more than it gets asks again for more. */
	if (!addr && align > (1UL << 30))
		addr = find_free_in_used_slot_pass(pages, 1UL << 30, 1);
	return addr ? addr : find_free_in_used_slot_pass(pages, align, 0);
}

static uint64_t find_free_over_holes_pass(uint64_t pages, uint64_t align, int with_holes)
{
	uint64_t lo = (uint64_t)arena, size = pages * GX_PAGE;
	uint64_t clear = light_owner[cur_owner] ? (512UL << 20) : HOLE_CLEAR;

	if (size > arena_size || align < HOLE_HALF)
		return 0;
	for (uint64_t addr = (lo + arena_size - size) & ~(align - 1); addr >= lo && addr >= align; addr -= align) {
		uint64_t first = page_of(addr), p;
		int holes = 0;

		for (p = first; p < first + pages; p++) {
			uint8_t s = page_state[p];

			if ((p == first || !(p % BLOCK_PAGES)) && others(p))
				break;
			if (!(s & PG_USED))
				continue;
			if (!(s & PG_HOLE) || ((p - first) * GX_PAGE) % HOLE_HALF < clear)
				break;
			holes = 1;
		}
		if (p == first + pages && (holes || !with_holes)) {
			own(first, pages);
			return addr;
		}
	}
	return 0;
}

static uint64_t find_free_over_holes(uint64_t pages, uint64_t align)
{
	return find_free_over_holes_pass(pages, align, 0);
}

static uint64_t find_free(uint64_t pages)
{
	return find_free_aligned(pages, GX_PAGE, GX_ARENA_DATA);
}

/* Large anonymous mappings are given the alignment of their size: allocators
 * that need aligned memory (glibc's arenas, PartitionAlloc's pools of tens of
 * gigabytes) otherwise map twice as much to cut an aligned piece out of it,
 * which the arena may not have. Executable ones go with the images: a host
 * may have code only there. */
/*
 * Where the images have a small window of their own (a stock kaiHEN), a page's
 * process has the place for SpiderMonkey's code (128 MB in one piece, see
 * find_free_anonymous()) kept from its start: it asks for it seconds later,
 * when the video decoder's process, started at the same time, had often put
 * its libraries in the middle of what was left. Refused, the page's process
 * ended, and the whole program with it, at the browser's start.
 */
static uint64_t jit_hold[256];

/* Said by gsys.c, not told by the size: 112 MB and their island are 128 MB,
 * what glibc reserves for each of its arenas, and these filled the images'
 * window (130 MB of it gone before the JIT's was even asked for). */
static __thread int cur_for_jit;

void gmem_for_jit(int yes) { cur_for_jit = yes; }

void gmem_hold_jit(void)
{
	uint64_t addr, pages = ((uint64_t)(GX_FF_JIT_MB + 16) << 20) / GX_PAGE;

	if (same_windows())
		return;
	host_lock_acquire(lock);
	if (!jit_hold[cur_owner] &&
	    (addr = find_free_aligned(pages, (2UL << 20) / GX_PAGE * GX_PAGE, GX_ARENA_IMAGES))) {
		memset(&page_state[page_of(addr)], PG_USED, pages);
		jit_hold[cur_owner] = addr;
	}
	host_lock_release(lock);
}

static uint64_t find_free_anonymous_aligned(uint64_t size, int prot)
{
	uint64_t align = GX_PAGE, addr;

	if (size >= (2UL << 20))
		while (align * 2 <= size && align < (32UL << 30))
			align *= 2;
	if (prot & GX_PROT_EXEC)
		return find_free_aligned(size / GX_PAGE, align, GX_ARENA_IMAGES);
	/* A small reservation, nothing to be read or written yet, is where
	 * ld.so puts a library (a file mapped with its code then goes inside
	 * it, at a fixed address): with the images, while they have room.
	 * The allocators' reservations are larger (V8's 4 GB, PartitionAlloc's
	 * pools, glibc's arenas of 128 MB) and data. Only ld.so's, when gsys.c
	 * says whose it is: Chromium's own small reservations filled the window
	 * of the images of the Switch 2 (1.25 GB), and a second process found
	 * no room for its copy of the program. */
	if (!(prot & PG_PROT) && size <= LIBRARY_RESERVATION_MAX && cur_from_loader &&
	    /* With room behind it, which is this process's (own()), for the
	     * library's veneers: two processes loading libxul at once were
	     * given places end to end, and the first one's veneers had to go
	     * past the other's 161 MB, out of a branch's reach. */
	    (addr = find_free_aligned((size + (same_windows() ? 0 : GX_PAGE_UP(size >> 7) + 32 * GX_PAGE)) / GX_PAGE,
				      /* Where the images have a small window of their own (a
				       * stock kaiHEN), the alignment of its size would waste
				       * it: libxul's 160 MB at a multiple of 128 MB left a
				       * third process no room. A library wants 64 KB; blocks
				       * of a process are of 2 MB. */
				      !same_windows() && align > (2UL << 20) ? (2UL << 20) : align,
				      GX_ARENA_IMAGES)))
		return addr;
	/* SpiderMonkey's for its code, cut to 112 MB, with the 16 MB of its
	 * traps' island (gsys.c), on a stock kaiHEN: with the images too. */
	/* Not among the data when the images have no room left: its first code
	 * there ended the whole browser, not only the process asking. Refused,
	 * the process ends alone (a tab that says it crashed). */
	if (!(prot & PG_PROT) && !same_windows() && cur_for_jit &&
	    size == ((uint64_t)(GX_FF_JIT_MB + 16) << 20)) {
		/* Its place, kept since the process started (gmem_hold_jit()). */
		if ((addr = jit_hold[cur_owner])) {
			jit_hold[cur_owner] = 0;
			memset(&page_state[page_of(addr)], 0, size / GX_PAGE);
			return addr;
		}
		return find_free_aligned(size / GX_PAGE, (2UL << 20) / GX_PAGE * GX_PAGE, GX_ARENA_IMAGES);
	}
	/* One to two gigabytes, nothing in them yet: SpiderMonkey's for the code
	 * it compiles (ProcessExecutableMemory, 2 GB less 4 MB), whose pages it
	 * turns from RW to RX and back with mprotect. Where code can only be in
	 * the window of the images (the Switch 2), there: among the data, the
	 * first page made RX ended Firefox's pages. */
	if (!(prot & PG_PROT) && !same_windows() && size >= (1UL << 30) && size <= (2UL << 30) &&
	    (addr = find_free_aligned(size / GX_PAGE, align, GX_ARENA_IMAGES)))
		return addr;
	/* Reservations of gigabytes from the top, the rest from the bottom:
	 * each process of a browser takes several, aligned to 4, 16 and 32 GB,
	 * which smaller mappings among them would leave no room for. Only with
	 * one window for everything: the searches from the top know no other. */
	if (size >= (1UL << 30) && one_window()) {
		addr = size < BIG_SLOT ? find_free_in_used_slot(size / GX_PAGE, align) : 0;
		/* A light process over the host's pages first: the places
		 * without any are for the others. */
		if (!addr && size >= HOLE_HALF && light_owner[cur_owner])
			addr = find_free_over_holes_pass(size / GX_PAGE, align, 1);
		if (!addr)
			addr = find_free_aligned_down(size / GX_PAGE, align);
		if (!addr && size >= HOLE_HALF)
			addr = find_free_over_holes(size / GX_PAGE, align);
		if (addr)
			return addr;
	}
	return find_free_aligned(size / GX_PAGE, align, GX_ARENA_DATA);
}

/*
 * The alignment of the size is a wish, not what Linux promises: refused at it,
 * a large reservation is placed at 2 MB. Through a game that lends a process
 * with 63 GB for the data (Switch 1 games), there were three places of 16 GB
 * at a multiple of 16 GB; each sandbox of Firefox's libraries (RLBox, wasm2c)
 * takes 16 GB to cut 8 GB at a multiple of 8 GB out of them, and spoilt one.
 * The fourth was refused, and its tab ended ("Your tab just crashed").
 */
static uint64_t find_free_anonymous(uint64_t size, int prot)
{
	uint64_t addr = find_free_anonymous_aligned(size, prot);

	if (!addr && size > (2UL << 20) && !(prot & GX_PROT_EXEC))
		addr = find_free_aligned(size / GX_PAGE, 2UL << 20, GX_ARENA_DATA);
	return addr;
}

/* What a host that commits for real has to find: pages committed now and at
 * most, and how far into the arena the guest got. */
static uint64_t committed_pages, committed_peak, top_page;
static int chunk_count, chunk_peak;   /* pieces of the host's shared memory */
static uint64_t wx_to_write, wx_to_exec;   /* see gmem_fault() */
/* And what they cost: all of it, the longest, and the longest wait for the lock. */
static uint64_t wx_ns, wx_ns_max, wx_wait_max;
/* What MADV_DONTNEED was given, in pages: compiled code, data kept (cleared),
 * data given back. */
static uint64_t madv_wx, madv_kept_rw, madv_kept_none, madv_released;

static void count_committed(int64_t pages, uint64_t last_page)
{
	committed_pages += pages;
	if (committed_pages > committed_peak)
		committed_peak = committed_pages;
	if (last_page > top_page)
		top_page = last_page;
}

/* Where the time of mapping files goes: reading them, and patching their
 * code. */
static uint64_t file_read_ns, file_read_bytes, patch_ns;
/* Of patch_ns: opening and closing veneer pools (their pages' protection,
 * which on the Switch 2 is a request to another process), and how many. */
static uint64_t pool_protect_ns, pools_opened;
#ifdef __SWITCH2__
static uint64_t counter_reads_patched;   /* cntvct_el0 made cntpct_el0 (patch_syscalls()) */
#endif

/* Where the committed memory is, when there is a lot of it: the largest runs
 * of committed pages and the 4 GB pieces of the arena they are in (each of
 * Chromium's allocators has its own: V8's cage, PartitionAlloc's pools). Said
 * again each time it grew by 128 MB. */
static uint64_t madv_calls[3];   /* MADV_DONTNEED of < 64 KB, < 1 MB, more */
static uint64_t advice_calls[32], advice_pages[32];   /* every advice, by number */
static uint64_t commit_mmap, commit_mprotect;   /* pages, all along */

static void report_regions(int now)
{
	static uint64_t said_at;
	uint64_t top[8][2] = { { 0 } }, zones[64] = { 0 };
	uint64_t pages = arena_size / GX_PAGE;

	if (!now && (committed_pages < (1024UL << 8) || committed_pages < said_at + (128UL << 8)))
		return;
	said_at = committed_pages;
	for (uint64_t p = 0; p < pages;) {
		uint64_t q = p;

		if (!(page_state[p] & PG_COMMITTED)) {
			p++;
			continue;
		}
		while (q < pages && (page_state[q] & PG_COMMITTED))
			q++;
		zones[((p * GX_PAGE) >> 32) & 63] += q - p;
		for (int i = 0; i < 8; i++) {
			if (q - p > top[i][1]) {
				memmove(top[i + 1], top[i], (7 - i) * sizeof(top[0]));
				top[i][0] = p;
				top[i][1] = q - p;
				break;
			}
		}
		p = q;
	}
	host_log("gx: committed by mmap %lu MB, by mprotect %lu MB; MADV_DONTNEED calls "
		 "< 64 KB %lu, < 1 MB %lu, larger %lu\n",
		 (unsigned long)(commit_mmap >> 8), (unsigned long)(commit_mprotect >> 8),
		 (unsigned long)madv_calls[0], (unsigned long)madv_calls[1],
		 (unsigned long)madv_calls[2]);
	for (int i = 0; i < 64; i++)
		if (zones[i] >= (16UL << 8))
			host_log("gx:   arena +%d GB: %lu MB committed\n", i * 4,
				 (unsigned long)(zones[i] >> 8));
	for (int i = 0; i < 32; i++)
		if (advice_calls[i])
			host_log("gx:   madvise %d: %lu calls, %lu MB\n", i,
				 (unsigned long)advice_calls[i], (unsigned long)(advice_pages[i] >> 8));
	for (int i = 0; i < 8 && top[i][1]; i++)
		host_log("gx:   run at %#lx: %lu MB, state %#x\n",
			 (unsigned long)(arena + top[i][0] * GX_PAGE),
			 (unsigned long)(top[i][1] >> 8), page_state[top[i][0]]);
}

static uint64_t lazy_mapped, lazy_loaded, lazy_ns;   /* files read as they are used, below */

void gmem_report(void)
{
	if (file_read_bytes)
		host_log("gx: mapped files: %lu MB read in %lu ms, %lu ms patching code (%lu ms of it "
			 "opening and closing %lu veneer pools)\n",
			 (unsigned long)(file_read_bytes >> 20), (unsigned long)(file_read_ns / 1000000),
			 (unsigned long)(patch_ns / 1000000), (unsigned long)(pool_protect_ns / 1000000),
			 (unsigned long)pools_opened);
#ifdef __SWITCH2__
	host_log("gx: reads of the virtual counter made reads of the physical one: %lu\n",
		 (unsigned long)counter_reads_patched);
#endif
	if (lazy_mapped)
		host_log("gx: files read as they are used: %lu MB of %lu MB mapped, in %lu ms\n",
			 (unsigned long)(lazy_loaded >> 20), (unsigned long)(lazy_mapped >> 20),
			 (unsigned long)(lazy_ns / 1000000));
	host_log("gx: guest memory: %lu MB committed at most, %lu MB at exit, %lu MB of addresses, "
		 "%d pieces of shared memory at most\n",
		 (unsigned long)(committed_peak >> 8), (unsigned long)(committed_pages >> 8),
		 (unsigned long)(top_page >> 8), chunk_peak);
	if (madv_wx || madv_kept_rw || madv_kept_none || madv_released)
		host_log("gx: memory let go: %lu MB of code given back, %lu MB of data given back, "
			 "%lu MB kept (%lu MB of it accessible)\n",
			 (unsigned long)(madv_wx >> 8), (unsigned long)(madv_released >> 8),
			 (unsigned long)((madv_kept_rw + madv_kept_none) >> 8),
			 (unsigned long)(madv_kept_rw >> 8));
	if (wx_to_write || wx_to_exec)
		host_log("gx: compiled code: made writable %lu times, executable %lu times, "
			 "in %lu ms (%lu ms at most, %lu ms of it waiting)\n",
			 (unsigned long)wx_to_write, (unsigned long)wx_to_exec,
			 (unsigned long)(wx_ns / 1000000), (unsigned long)(wx_ns_max / 1000000),
			 (unsigned long)(wx_wait_max / 1000000));
	report_regions(0);
}

static struct image *image_of(uint64_t addr);
static uint64_t swept_pages, sweeps;

/*
 * When the host has no memory left: gives back the data units that are all
 * inaccessible to the guest and all zeroes. Allocators make what they let go
 * inaccessible and discard it (gmem_madvise() clears it), but in small pieces,
 * so that the units of it are left committed; a browser had half a gigabyte
 * of them when it ran out. Such a unit can go without the guest knowing: it
 * can only touch it after making it accessible, which commits it anew, and it
 * would find zeroes there either way. Called with the lock held, which
 * mprotect takes too.
 */
static uint64_t sweep(void)
{
	const uint64_t unit = DATA_UNIT / GX_PAGE;
	uint64_t pages = top_page < arena_size / GX_PAGE ? top_page : arena_size / GX_PAGE;
	uint64_t freed = 0;

	for (uint64_t p = 0; p + unit <= pages; p += unit) {
		const uint64_t *word;
		uint64_t i, a = (uint64_t)arena + p * GX_PAGE;

		for (i = 0; i < unit && page_state[p + i] == (PG_USED | PG_COMMITTED); i++)
			;
		if (i < unit || image_of(a) || image_of(a + DATA_UNIT - 1))
			continue;
		word = (const uint64_t *)a;
		for (i = 0; i < DATA_UNIT / 8 && !word[i]; i++)
			;
		if (i < DATA_UNIT / 8 || host_decommit((void *)a, DATA_UNIT))
			continue;
		memset(&page_state[p], PG_USED, unit);
		count_committed(-(int64_t)unit, 0);
		freed += unit;
	}
	swept_pages += freed;
	sweeps++;
	host_log("gx: no memory left: %lu MB given back that the guest had let go\n",
		 (unsigned long)(freed >> 8));
	return freed;
}

/* host_commit(), and when it fails, once more after a sweep. */
static int commit_host(void *addr, uint64_t len, int prot)
{
	static uint64_t fruitless_at;

	if (!host_commit(addr, len, prot))
		return 0;
	/* Not again right after a sweep that found nothing: every allocation
	 * then fails, and each would go through the whole arena. */
	if (fruitless_at && host_now_ns() - fruitless_at < 1000000000ULL)
		return -1;
	if (!sweep()) {
		static int said;

		if (!said++)
			report_regions(1);
		fruitless_at = host_now_ns();
		return -1;
	}
	fruitless_at = 0;
	return host_commit(addr, len, prot);
}

static void release(uint64_t addr, uint64_t len)
{
	uint64_t first = page_of(addr), n = len / GX_PAGE;
	uint64_t committed = 0;

	for (uint64_t p = first; p < first + n; p++)
		committed += !!(page_state[p] & PG_COMMITTED);
	count_committed(-(int64_t)committed, 0);
	if (committed)
		host_decommit((void *)addr, len);
	memset(&page_state[first], 0, n);
	freed_from(first);
}

static int commit(uint64_t addr, uint64_t len, int prot)
{
	uint8_t state = PG_USED | (prot & PG_PROT);

	if (prot & PG_PROT) {
		if (commit_host((void *)addr, len, prot))
			return -1;
		state |= PG_COMMITTED;
		count_committed(len / GX_PAGE, page_of(addr) + len / GX_PAGE);
	}
	if (prot & PG_PROT) {
		memset(&page_state[page_of(addr)], state, len / GX_PAGE);
	} else {
		/* A reservation may have the host's own pages in it
		 * (find_free_over_holes()): those stay what they are. */
		uint8_t *s = &page_state[page_of(addr)];

		for (uint64_t i = 0; i < len / GX_PAGE; i++)
			if (!(s[i] & PG_HOLE))
				s[i] = state;
	}
	return 0;
}

/*
 * Memory the guest wants writable and executable at once: what a compiler
 * that runs inside a program (V8's) writes its code to, one large piece asked
 * for once. A host may not have such memory (Horizon does not), so a page of
 * it is one or the other at any time, whichever was needed last: nothing is
 * there until the page is touched, and the fault of a write to a page that is
 * executable, or of a jump to one that is writable, turns it into the other
 * (gmem_fault(), which the host calls). Such a page is known by its
 * protection, all three; PG_COMMITTED says whether it is there.
 *
 * Whole units change together: the host keeps a record per run of pages
 * mapped alike, and compiled code comes in small pieces.
 */
#define WX_UNIT (256UL << 10)
#define WX_PROT (GX_PROT_READ | GX_PROT_WRITE | GX_PROT_EXEC)

static int is_wx(uint8_t state)
{
	return (state & (PG_USED | PG_SHARED | PG_COPY | PG_HOLE | PG_PROT)) == (PG_USED | WX_PROT);
}

/* What is known of the page at addr, for a host to say when a fault there is
 * not understood: the bits of page_state[], or -1 outside the arena. */
int gmem_page_state(uint64_t addr)
{
	return arena && in_arena(addr, 1) ? page_state[page_of(addr)] : -1;
}

static int lazy_fault(uint64_t addr);

int gmem_fault(uint64_t addr, int exec)
{
	int prot = GX_PROT_READ | (exec ? GX_PROT_EXEC : GX_PROT_WRITE);
	uint64_t first, end, at;
	int ret = 0;

	if (!arena || !in_arena(addr, 1))
		return 0;
	if (lazy_fault(addr))
		return 1;
	at = page_of(addr);
	uint64_t t0 = host_now_ns(), t1;

	host_lock_acquire(lock);
	t1 = host_now_ns();
	if (t1 - t0 > wx_wait_max && is_wx(page_state[at]))
		wx_wait_max = t1 - t0;
	if (is_wx(page_state[at])) {
		first = at & ~(WX_UNIT / GX_PAGE - 1);
		end = first + WX_UNIT / GX_PAGE;
		if (end > arena_size / GX_PAGE)
			end = arena_size / GX_PAGE;
		ret = 1;
		for (uint64_t p = first, q; p < end; p = q) {
			uint8_t state = page_state[p];
			void *run = arena + p * GX_PAGE;
			int failed;

			for (q = p; q < end && page_state[q] == state; q++)
				;
			if (!is_wx(state))
				continue;
			if (state & PG_COMMITTED) {
				failed = host_protect(run, (q - p) * GX_PAGE, prot);
			} else {
				failed = commit_host(run, (q - p) * GX_PAGE, prot);
				if (!failed) {
					memset(&page_state[p], state | PG_COMMITTED, q - p);
					count_committed(q - p, q);
				}
			}
			if (failed && at >= p && at < q)
				ret = 0;
			else if (!failed && exec)
				host_flush_icache(run, (q - p) * GX_PAGE);
		}
		if (exec)
			wx_to_exec++;
		else
			wx_to_write++;
		t1 = host_now_ns() - t0;
		wx_ns += t1;
		if (t1 > wx_ns_max)
			wx_ns_max = t1;
	}
	host_lock_release(lock);
	return ret;
}

/* Whether memory at addr, for a given protection, is data in the sense above:
 * not code, and not part of a file's image (where a page is what its segment
 * says). */
static int is_data(uint64_t addr, int prot)
{
	return !(prot & GX_PROT_EXEC) && !image_of(addr);
}

/* Commits [addr, addr+len), reserved and not committed yet, as data the guest
 * sees with prot. Whole units where a unit is all reservation, so that the
 * pieces a guest commits one after the other are one mapping for the host. */
static int commit_data(uint64_t addr, uint64_t len, int prot)
{
	uint64_t end = addr + len;

	if (len >= (32UL << 20))
		host_log("gx: %lu MB made accessible at %#lx\n", (unsigned long)(len >> 20),
			 (unsigned long)addr);

	for (uint64_t unit = addr & ~(DATA_UNIT - 1); unit < end; unit += DATA_UNIT) {
		uint64_t from = unit > addr ? unit : addr;
		uint64_t to = unit + DATA_UNIT < end ? unit + DATA_UNIT : end;
		uint64_t asked = from, asked_end = to;
		int whole = in_arena(unit, DATA_UNIT);

		for (uint64_t a = unit; whole && a < unit + DATA_UNIT; a += GX_PAGE)
			whole = (page_state[page_of(a)] &
				 (PG_USED | PG_COMMITTED | PG_SHARED | PG_COPY | PG_HOLE)) == PG_USED;
		if (whole && !image_of(unit) && !image_of(unit + DATA_UNIT - 1)) {
			if (commit_host((void *)unit, DATA_UNIT, DATA_PROT))
				return -1;
			/* All of it is there; the guest has what it asked for. */
			memset(&page_state[page_of(unit)], PG_USED | PG_COMMITTED, DATA_UNIT / GX_PAGE);
			/* Its protection now, not at the end: what is committed
			 * and inaccessible may be taken back by sweep() when a
			 * later unit finds no memory. */
			memset(&page_state[page_of(asked)], PG_USED | PG_COMMITTED | (prot & PG_PROT),
			       (asked_end - asked) / GX_PAGE);
			count_committed(DATA_UNIT / GX_PAGE, page_of(unit) + DATA_UNIT / GX_PAGE);
			commit_mprotect += DATA_UNIT / GX_PAGE;
			continue;
		}
		/* A unit with something else in it: what is asked and, of the
		 * unit, the plain reservation on either side of it, which is
		 * likely to be asked for next. */
		while (from > unit && in_arena(from - GX_PAGE, GX_PAGE) &&
		       page_state[page_of(from - GX_PAGE)] == PG_USED && !image_of(from - GX_PAGE))
			from -= GX_PAGE;
		while (to < unit + DATA_UNIT && in_arena(to, GX_PAGE) &&
		       page_state[page_of(to)] == PG_USED && !image_of(to))
			to += GX_PAGE;
		for (uint64_t a = from; a < to;) {
			uint64_t b = a;

			if (page_state[page_of(a)] & PG_COMMITTED) {
				a += GX_PAGE;
				continue;
			}
			while (b < to && !(page_state[page_of(b)] & PG_COMMITTED))
				b += GX_PAGE;
			if (commit_host((void *)a, b - a, DATA_PROT))
				return -1;
			memset(&page_state[page_of(a)], PG_USED | PG_COMMITTED, (b - a) / GX_PAGE);
			count_committed((b - a) / GX_PAGE, page_of(b));
			commit_mprotect += (b - a) / GX_PAGE;
			a = b;
		}
		memset(&page_state[page_of(asked)], PG_USED | PG_COMMITTED | (prot & PG_PROT),
		       (asked_end - asked) / GX_PAGE);
	}
	memset(&page_state[page_of(addr)], PG_USED | PG_COMMITTED | (prot & PG_PROT), len / GX_PAGE);
	return 0;
}

static struct image *image_of(uint64_t addr)
{
	for (int i = 0; i < MAX_IMAGES; i++)
		if (images[i].end && addr >= images[i].start && addr < images[i].end)
			return &images[i];
	return NULL;
}

static uint64_t pool_size_for(uint64_t len)
{
	uint64_t size = GX_PAGE_UP(len / 128);

	return size < 16 * GX_PAGE ? 16 * GX_PAGE : size;
}

/* Records [addr, addr+len) as an image whose veneers live at pool. */
static struct image *add_image(uint64_t addr, uint64_t len, uint64_t pool, uint64_t pool_size)
{
	for (int i = 0; i < MAX_IMAGES; i++) {
		if (images[i].end)
			continue;
		/* Never writable and executable at once, which Horizon forbids:
		 * patch_syscalls() opens the pool for writing while it fills it. */
		if (commit(pool, pool_size, GX_PROT_READ | GX_PROT_EXEC))
			return NULL;
		images[i].start = addr;
		images[i].end = addr + len;
		images[i].pool = images[i].pool_next = pool;
		images[i].pool_end = pool + pool_size;
		return &images[i];
	}
	return NULL;
}

/* Finds len bytes plus a veneer pool, and records them as an image. */
static uint64_t new_image(uint64_t len)
{
	uint64_t pool = pool_size_for(len);
	uint64_t addr = find_free_aligned((len + pool) / GX_PAGE, GX_PAGE, GX_ARENA_IMAGES);

	if (!addr || !add_image(addr, len, addr + len, pool))
		return 0;
	return addr;
}

/* Makes an image of a file mapped at an address the guest chose. ld.so does
 * that for every library aligned to more than a page: it reserves anonymous
 * memory, then maps the file inside it. The pool goes in the first hole after
 * the mapping. */
static struct image *adopt_image(uint64_t addr, uint64_t len)
{
	uint64_t pool = pool_size_for(len), run = 0;

	/* After it, in the window of images when the mapping is there (the
	 * code goes there on a host that has code only there). */
	uint64_t end = page_of(addr) >= window_lo[GX_ARENA_IMAGES] && page_of(addr) < window_hi[GX_ARENA_IMAGES]
		       ? window_hi[GX_ARENA_IMAGES] : arena_size / GX_PAGE;

	for (uint64_t p = page_of(addr + len); p < end; p++) {
		run = (page_state[p] & PG_USED) ? 0 : run + 1;
		if (run == pool / GX_PAGE)
			return add_image(addr, len, (uint64_t)arena + (p + 1) * GX_PAGE - pool, pool);
	}
	return NULL;
}

/*
 * Fixes to programs, for a host without shared memory (the Switch 2), where
 * every mapping of a shared file is at the same address (map_shared()). Each
 * is a word at an offset of a file, changed only if it and the words around
 * it are what this build of the program has there.
 *
 * Chromium's base::SharedMemoryTracker counts mappings by address: the second
 * mapping of a region found its address already counted, and the second
 * unmapping found it gone and stopped the browser (CHECK(it !=
 * usages_.end()) in DecrementMemoryUsage, a brk). The brk becomes a branch to
 * the function's own way out, which unlocks its mutex: an unmapping it does
 * not know of is let go.
 */
/*
 * Also, on any host: Chromium (from 151) leaves full screen when the bubble
 * saying how to leave it is not seen presented within 1.5 s
 * (ExclusiveAccessBubbleViews::Show() arms presentation_watchdog_timer_, of
 * exclusive_access_bubble_views.cc line 475; only OnFirstPresentation stops
 * it). Under gx the bubble's window never is (F11 and a video's full screen
 * fell back after 1.5 s): its test for a headless browser, which arms none,
 * is made to say yes there, and the timer is never armed. The bubble itself
 * is still shown.
 *
 * Each fix is at its own offset in each build: the builds of Debian's chromium
 * (arm64) it knows, in offsets[] (156.0.8078.73-1~deb12u1, then .79). A new
 * build wants its offsets added (the words around them are the same):
 * otherwise the browser stops on the Switch 2 at the first unmapping.
 */
static const struct program_fix {
	const char *path;
	uint64_t offsets[4];      /* in the file, one per build; 0 ends */
	uint32_t before[8];       /* the words up to it, the last being it */
	int any_branch;           /* the one of them that is a b of any offset, or -1 */
	uint32_t word;            /* what it becomes */
	uint32_t after[4];        /* the words after it, if needed to tell it apart; 0 ends */
} program_fixes[] = {
	{ "/usr/lib/chromium/chromium", { 0x94ac238, 0x946bd68 },
	  { 0x91002260u /* add x0, x19, #0x8 */, 0xa9424ff4u, 0xf9400bf5u, 0xa8c37bfdu,
	    0xd50323bfu /* autiasp */, 0x14000000u /* b ... (any) */, 0xd4200020u /* brk #1 */,
	    0xd4200000u /* brk #0 */ },
	  5, 0x17fffff9u /* b -0x1c: to the add x0, x19, #0x8 */ },
	{ "/usr/lib/chromium/chromium", { 0x8bd3370, 0x8b930d4 },
	  { 0xf9403508u, 0xd63f0100u, 0xf9408660u /* ldr x0, [x19, #264] */, 0xf9400008u,
	    0xf9402d08u, 0xd63f0100u /* blr x8 */, 0x979e29f4u /* bl: headless? */,
	    0x370005c0u /* tbnz w0, #0, +0xb8: no watchdog */ },
	  -1, 0x1400002eu /* b +0xb8: never a watchdog */ },
	/* Firefox (Debian's firefox-esr 153.7.0esr-1~deb12u1, arm64) takes a
	 * touch only in a window it has registered for them
	 * (nsWindow::OnTouchEvent: if (!mHandleTouchEvent) return FALSE, set by
	 * RegisterTouchWindow()), which nothing does under GTK here: every
	 * touch of the screen came to its window and was dropped. The test of
	 * the bit (4 of the word at 712) becomes a branch to the handling: the
	 * pages have their touches, and the browser pans and pinches them. */
	{ "/usr/lib/firefox-esr/libxul.so", { 0x684f4c4 },
	  { 0xc8dffed5u, 0xb4003395u, 0xb4000095u, 0xb9400aa8u, 0x7100111fu, 0x5400340au,
	    0xb942ca68u /* ldr w8, [x19, #712] */, 0x372001e8u /* tbnz w8, #4, +0x3c: registered */ },
	  -1, 0x1400000fu /* b +0x3c: as if it were */ },
#if defined(__SWITCH2__) && !defined(GX_RO_MEMORY)
	/* A stock kaiHEN: code can only be in the window of the images (1.25
	 * GB), where SpiderMonkey's 2 GB for its code cannot fit. Its limit
	 * (ProcessExecutableMemory: init, allocate, deallocate,
	 * CanLikelyAllocateMoreExecutableMemory) goes from 0x7fc0 pages of
	 * 64 KB to 0x700: 112 MB (a branch reaches all of it from the island). */
	{ "/usr/lib/firefox-esr/libxul.so", { 0x76bffb4 },
	  { 0xca080148u, 0xf94022aau, 0x0b09010bu, 0xa904a2a9u, 0x9240016bu, 0x8b0a016bu, 0x54000122u, 0x528ff808u },
	  -1, 0x52800008u | (GX_FF_JIT_MB * 16u << 5) },
	{ "/usr/lib/firefox-esr/libxul.so", { 0x76bffdc },
	  { 0xeb08017fu, 0x9a8b83f9u, 0x948f44b6u, 0xaa1903f8u, 0x1400002bu, 0xaa1f03e9u, 0x910182a8u, 0x528ff80au },
	  -1, 0x5280000au | (GX_FF_JIT_MB * 16u << 5) },
	{ "/usr/lib/firefox-esr/libxul.so", { 0x76c03e0 },
	  { 0x940b9dceu, 0xaa0003f4u, 0x97fa9ff0u, 0xcb0003e8u, 0xb0fc57a6u, 0x910cd4c6u, 0x8a544900u, 0x52aff801u },
	  -1, 0x52a00001u | (GX_FF_JIT_MB * 16u << 5) },
	{ "/usr/lib/firefox-esr/libxul.so", { 0x76c0208 },
	  { 0x948f45b9u, 0xf81d0ffeu, 0xa90157f6u, 0xa9024ff4u, 0xf9400016u, 0xeb0102dfu, 0x54000748u, 0x52aff808u },
	  -1, 0x52a00008u | (GX_FF_JIT_MB * 16u << 5) },
	{ "/usr/lib/firefox-esr/libxul.so", { 0x76c0530 },
	  { 0x390c411fu, 0xa8c14ffeu, 0xd65f03c0u, 0xf0015748u, 0x910bc108u, 0x52800029u, 0xc8dffd08u, 0x72aff809u },
	  -1, 0x72a00009u | (GX_FF_JIT_MB * 16u << 5) },
	/* A page that asks to be isolated (COOP and COEP: Cloudflare's checks,
	 * games with SharedArrayBuffer) has a process of its own in Firefox, of
	 * the type "webCOOP+COEP=...", which there is no room for here: it loaded
	 * forever. It stays in the pages' process (the choice of 2, isolated,
	 * becomes 0, "web"), and is isolated there (the last thing
	 * BrowsingContext::CrossOriginIsolated() looks at is the process's type;
	 * the page's own headers it has looked at before). The processes are all
	 * in one address space here: another one would protect nothing. */
	{ "/usr/lib/firefox-esr/libxul.so", { 0x6370e1c },
	  { 0xd63f0100u, 0x3943a3e1u, 0xaa1303e0u, 0x94000512u, 0x394303e8u, 0x12000009u, 0x7100011fu, 0x52800048u },
	  -1, 0x52800008u /* mov w8, #0 */ },
	{ "/usr/lib/firefox-esr/libxul.so", { 0x6d9784c },
	  { 0xd28001a9u, 0xf0fc9968u, 0x91132108u, 0xf2c00429u, 0x910023e1u, 0xf2e00049u, 0xa900a7e8u, 0x972eedfcu },
	  -1, 0x52800020u /* mov w0, #1 */,
	  /* (three other preferences of 13 letters are read the same way) */
	  { 0x14000002u /* b +8 */, 0x2a1f03e0u /* mov w0, wzr */ } },
	/* And its pages of code one after the other: it leaves one out at
	 * random now and then (and x11, x11, #1, added to its cursor), and RO's
	 * 512 mappings, which neighbours can share, went on pieces of 64 KB.
	 * Only with GX_JIT_CONTIGUOUS (28 Nov: with it, a page with much
	 * JavaScript ended the whole program as its code went on). */
	{ "/usr/lib/firefox-esr/libxul.so#contiguous", { 0x76bffa8 },
	  { 0xd35afd2au, 0xca48454au, 0xca080128u, 0xca080148u, 0xf94022aau, 0x0b09010bu, 0xa904a2a9u, 0x9240016bu },
	  -1, 0xd280000bu /* mov x11, #0 */ },
#endif
};

/* Firefox's files, from Debian's firefox-esr or from Mozilla's own build
 * (/usr/lib/firefox): the same fixes. */
static int fix_path_is(const char *fix, const char *path)
{
	static const char esr[] = "/usr/lib/firefox-esr/", rel[] = "/usr/lib/firefox/";

	if (!strcmp(fix, path))
		return 1;
	return !strncmp(fix, esr, sizeof(esr) - 1) && !strncmp(path, rel, sizeof(rel) - 1) &&
	       !strcmp(fix + sizeof(esr) - 1, path + sizeof(rel) - 1);
}

/* A word of a fix's site, without what differs from a build to the next: the
 * offsets of branches and calls (b, bl), of adrp and adr, and the low part of
 * an address added after an adrp (add #imm). */
static uint32_t fix_mask(uint32_t w)
{
	if ((w & 0x7C000000u) == 0x14000000u)       /* b, bl */
		return w & 0xFC000000u;
	if ((w & 0x1F000000u) == 0x10000000u)       /* adr, adrp */
		return w & 0x9F00001Fu;
	if ((w & 0xFF800000u) == 0x91000000u)       /* add xd, xn, #imm */
		return w & 0xFFC003FFu;
	if ((w & 0x7E000000u) == 0x36000000u)       /* tbz, tbnz */
		return w & 0xFFF8001Fu;
	if ((w & 0x7E000000u) == 0x34000000u)       /* cbz, cbnz */
		return w & 0xFF00001Fu;
	if ((w & 0xFF000010u) == 0x54000000u)       /* b.cond */
		return w & 0xFF00001Fu;
	return w;
}

/* Where a conditional branch goes, in words from it (tbz, tbnz, cbz, cbnz,
 * b.cond); 0 if it is none. */
static int64_t fix_cond_target(uint32_t w)
{
	if ((w & 0x7E000000u) == 0x36000000u)
		return (int64_t)((int32_t)(w << 13) >> 18);
	if ((w & 0x7E000000u) == 0x34000000u || (w & 0xFF000010u) == 0x54000000u)
		return (int64_t)((int32_t)(w << 8) >> 13);
	return 0;
}

/* A build none of a fix's offsets[] knows: its site looked for in the code
 * mapped, by its words without what moves (fix_mask()). Only a site found
 * once is fixed; its offset is said, to be added to offsets[]. */
static int fix_by_search(const struct program_fix *f, size_t i, const char *path, uint64_t addr,
			 uint64_t off, uint64_t len)
{
	const uint32_t *code = (const uint32_t *)addr;
	uint32_t want[8], last;
	uint64_t n = len / 4, found = 0, count = 0, t0 = host_now_ns();

	for (int k = 0; k < 8; k++)
		want[k] = k == f->any_branch ? 0x14000000u : fix_mask(f->before[k]);
	last = want[7];
	for (uint64_t j = 7; j < n; j++) {
		int k;

		if (fix_mask(code[j]) != last && code[j] != f->word)
			continue;
		for (k = 0; k < 7; k++)
			if ((k == f->any_branch ? code[j - 7 + k] & 0xFC000000u : fix_mask(code[j - 7 + k])) != want[k])
				break;
		for (int a = 0; k == 7 && a < 4 && f->after[a]; a++)
			if (j + 1 + a >= n || fix_mask(code[j + 1 + a]) != fix_mask(f->after[a]))
				k = 0;
		if (k == 7 && ++count == 1)
			found = j;
	}
	if (count != 1) {
		host_log("gx: %s: the site of fix %zu found %lu times (%lu ms); left as it is\n", path, i,
			 (unsigned long)count, (unsigned long)((host_now_ns() - t0) / 1000000));
		return 0;
	}
	{
		uint32_t *site = (uint32_t *)addr + found, word = f->word;
		int64_t to = fix_cond_target(*site);

		/* A branch made unconditional: to where this build's goes. */
		if ((word & 0xFC000000u) == 0x14000000u && to)
			word = 0x14000000u | ((uint32_t)to & 0x03FFFFFFu);
		*site = word;
	}
	host_log("gx: %s fixed at %#lx (fix %zu, found in %lu ms: add it to its offsets)\n", path,
		 (unsigned long)(off + found * 4), i, (unsigned long)((host_now_ns() - t0) / 1000000));
	return 1;
}

static void fix_program(const char *path, uint64_t addr, uint64_t off, uint64_t len)
{
	for (size_t i = 0; i < sizeof(program_fixes) / sizeof(program_fixes[0]); i++) {
		const struct program_fix *f = &program_fixes[i];
		int seen = 0, done = 0;

		if (!strcmp(f->path, "/usr/lib/firefox-esr/libxul.so#contiguous")) {
			if (!fix_path_is("/usr/lib/firefox-esr/libxul.so", path) || !getenv("GX_JIT_CONTIGUOUS"))
				continue;
		} else if (!fix_path_is(f->path, path))
			continue;
		for (int b = 0; b < 4 && f->offsets[b] && !done; b++) {
			uint64_t at = f->offsets[b];
			uint32_t *site;
			int same = 1;

			if (at < off + 7 * 4 || at + 4 > off + len)
				continue;
			seen = 1;
			site = (uint32_t *)(addr + (at - off));
			for (int k = 0; k < 8; k++) {
				uint32_t w = site[k - 7];

				/* The tail call's offset is the program's own. */
				if (k == f->any_branch ? (w & 0xFC000000u) != 0x14000000u :
				    w != f->before[k] && !(k == 7 && w == f->word))   /* fixed: a copy of a fixed one */
					same = 0;
			}
			if (!same)
				continue;
			*site = f->word;
			done = 1;
			host_log("gx: %s fixed at %#lx (fix %zu)\n", path, (unsigned long)at, i);
		}
		/* An offset of a build known, not this one's: looked for. A
		 * library mapped in pieces is looked for in its code alone
		 * (this is it). */
		if (!done && (seen || !strcmp(f->path, path) || fix_path_is(f->path, path)))
			fix_by_search(f, i, path, addr, off, len);
	}
}

/* Replaces each svc #0 in [addr, addr+len) by a branch to a veneer. The pool
 * is not executable while veneers are added to it: that is safe as long as an
 * image is mapped entirely before any of it runs, which is what ld.so does. */
static int patch_syscalls(uint64_t addr, uint64_t len)
{
	struct image *img = image_of(addr);
	uint32_t *code = (uint32_t *)addr;
	int patched = 0, ret = 0;

	for (uint64_t k = 0; k < len / 4; k++) {
		uint64_t site = addr + k * 4;
		uint32_t *v;
		int64_t to_veneer, back;

#ifdef __SWITCH2__
		/* mrs xN, cntvct_el0, which Horizon traps, becomes mrs xN,
		 * cntpct_el0, which it lets programs read: the two count the
		 * same. On the Switch 1 the trap is emulated (nx/exception.S);
		 * on the Switch 2 no fault reaches gx, and the first read
		 * ended the process (Chromium reads it for its clocks). */
		if ((code[k] & 0xFFFFFFE0u) == 0xD53BE040u) {
			code[k] = 0xD53BE020u | (code[k] & 31);
			counter_reads_patched++;
			continue;
		}
#endif
		if (code[k] != SVC0)
			continue;
		if (!img)
			img = adopt_image(addr, len);
		if (!img || img->pool_next + VENEER_SIZE > img->pool_end) {
			host_log("gx: no veneer left for the svc at %#lx\n", (unsigned long)site);
			ret = -1;
			break;
		}
		if (!patched) {
			uint64_t t = host_now_ns();
			int bad = host_protect((void *)img->pool, img->pool_end - img->pool,
					       GX_PROT_READ | GX_PROT_WRITE);

			pool_protect_ns += host_now_ns() - t;
			pools_opened++;
			if (bad) {
				host_log("gx: cannot open the veneer pool at %#lx\n",
					 (unsigned long)img->pool);
				return -1;
			}
		}
		v = (uint32_t *)img->pool_next;
		to_veneer = (int64_t)(img->pool_next - site);
		back = (int64_t)(site + 4 - (img->pool_next + 5 * 4));
		if (to_veneer >= BRANCH_RANGE || back <= -BRANCH_RANGE) {
			host_log("gx: the svc at %#lx is too far from its veneer pool\n",
				 (unsigned long)site);
			ret = -1;
			break;
		}
		v[0] = 0xA9BF47F0u; /* stp x16, x17, [sp, #-16]! */
		v[1] = 0x10000070u; /* adr x16, exit */
		v[2] = 0x58000091u; /* ldr x17, trampoline */
		v[3] = 0xD61F0220u; /* br  x17 */
		v[4] = 0xA8C147F0u; /* exit: ldp x16, x17, [sp], #16 */
		v[5] = 0x14000000u | (((uint32_t)(back >> 2)) & 0x03FFFFFFu);
		*(uint64_t *)&v[6] = (uint64_t)gx_svc_trampoline;
		code[k] = 0x14000000u | (((uint32_t)(to_veneer >> 2)) & 0x03FFFFFFu);
		img->pool_next += VENEER_SIZE;
		patched++;
	}
	if (patched) {
		uint64_t t = host_now_ns();
		int bad = host_protect((void *)img->pool, img->pool_end - img->pool,
				       GX_PROT_READ | GX_PROT_EXEC);

		pool_protect_ns += host_now_ns() - t;
		if (bad) {
			host_log("gx: cannot close the veneer pool at %#lx\n",
				 (unsigned long)img->pool);
			return -1;
		}
		host_flush_icache((void *)img->pool, img->pool_next - img->pool);
	}
	return ret ? ret : patched;
}

static long read_file(int fd, uint64_t off, uint8_t *dst, uint64_t len)
{
	uint64_t done = 0;

	while (done < len) {
		long n = lkl_sys_pread64(fd, (char *)dst + done, len - done, off + done);

		if (n < 0)
			return n;
		if (n == 0)
			break;
		done += n;
	}
	return 0;
}

/* Takes one mapping of a chunk out of the arena. */
static void unmap_chunk(struct chunk *c, uint64_t base)
{
	host_shared_unmap(c->handle, (void *)base, c->size);
	memset(&page_state[page_of(base)], 0, c->size / GX_PAGE);
	freed_from(page_of(base));
}

/* Where a mapping of a chunk goes. On a 2 MB boundary when the chunk is that
 * large: the host's kernel can then map it in 2 MB pieces instead of pages,
 * and its page tables are a resource that runs out (on Horizon, a few hundred
 * mappings of 16 MB made of pages take them all, and the next one fails). */
static uint64_t find_chunk_place(uint64_t size)
{
	/* Not where the smaller mappings go first (find_free_aligned()):
	 * some of those places are not for shared memory on Horizon (0xd401,
	 * eight times over, and the browser stopped). */
	return find_free_aligned_plain(size / GX_PAGE, size >= (2UL << 20) ? 2UL << 20 : GX_PAGE, GX_ARENA_DATA);
}

/* A mapping of a chunk where there is room for it: 0, or where. A place the
 * host refuses is never offered again (it was, every time: the first free
 * one, 148 refusals in a row, and the browser stopped), and the next tried. */
static uint64_t map_chunk(int handle, uint64_t size, int prot)
{
	for (int tries = 0; tries < 8; tries++) {
		uint64_t base = find_chunk_place(size);

		if (!base)
			return 0;
		if (!host_shared_map(handle, (void *)base, size, prot))
			return base;
		memset(&page_state[page_of(base)], PG_USED | PG_HOLE, size / GX_PAGE);
	}
	return 0;
}

/* Gets a chunk of the host's shared memory, mapped for ourselves. */
static struct chunk *new_chunk(uint64_t size, int pooled)
{
	struct chunk *c = NULL;

	for (int i = 0; i < MAX_CHUNKS && !c; i++)
		if (!chunks[i].size)
			c = &chunks[i];
	if (!c)
		return NULL;
	c->handle = host_shared_new(size);
	if (c->handle < 0)
		return NULL;
	c->addr = map_chunk(c->handle, size, GX_PROT_READ | GX_PROT_WRITE);
	if (!c->addr) {
		host_shared_free(c->handle);
		return NULL;
	}
	memset(&page_state[page_of(c->addr)], PG_USED | PG_COMMITTED | GX_PROT_READ | GX_PROT_WRITE,
	       size / GX_PAGE);
	count_committed(size / GX_PAGE, page_of(c->addr) + size / GX_PAGE);
	if (++chunk_count > chunk_peak)
		chunk_peak = chunk_count;
	c->size = size;
	c->pooled = pooled;
	c->used = 0;
	if (pooled)
		memset(chunk_pages[c - chunks], 0, CHUNK_MAX_PAGES);
	return c;
}

/* Finds the memory of a shared file: a place in a chunk that small files
 * share, or a chunk of its own. Returns 0 if the host has none to give. */
static int alloc_shared(struct shared *s)
{
	uint64_t chunk_size = host_shared_chunk(), pages = s->size / GX_PAGE;
	struct chunk *c;

	if (chunk_size > CHUNK_MAX_PAGES * GX_PAGE)
		chunk_size = CHUNK_MAX_PAGES * GX_PAGE;
	if (!chunk_size || s->size > chunk_size / 4) {
		c = new_chunk(s->size, 0);
		if (!c)
			return 0;
		c->used = pages;
		s->chunk = c;
		s->off = 0;
		return 1;
	}
	for (int pass = 0; pass < 2; pass++) {
		for (int i = 0; i < MAX_CHUNKS; i++) {
			uint8_t *used = chunk_pages[i];
			uint64_t run = 0;

			c = &chunks[i];
			if (!c->size || !c->pooled)
				continue;
			for (uint64_t p = 0; p < c->size / GX_PAGE; p++) {
				run = used[p] ? 0 : run + 1;
				if (run < pages)
					continue;
				memset(&used[p + 1 - pages], 1, pages);
				c->used += pages;
				s->chunk = c;
				s->off = (p + 1 - pages) * GX_PAGE;
				/* The last file that was here left its contents. */
				memset((void *)(c->addr + s->off), 0, s->size);
				return 1;
			}
		}
		if (pass || !new_chunk(chunk_size, 1))
			break;
	}
	return 0;
}

static void free_shared(struct shared *s)
{
	struct chunk *c = s->chunk;

	if (c->pooled)
		memset(&chunk_pages[c - chunks][s->off / GX_PAGE], 0, s->size / GX_PAGE);
	c->used -= s->size / GX_PAGE;
	if (c->used)
		return;
	unmap_chunk(c, c->addr);
	count_committed(-(int64_t)(c->size / GX_PAGE), 0);
	host_shared_free(c->handle);
	chunk_count--;
	memset(c, 0, sizeof(*c));
}

static int kept_count;

/* Whether a file is of the kernel's memory filesystem, where a file that has
 * no page is a file that was never written. */
int gmem_in_memory_fs(int fd)
{
	struct lkl_statfs fs;
	long params[6] = { fd, (long)&fs };

	return !lkl_syscall(__lkl__NR_fstatfs, params) && (long)fs.f_type == RAMFS_MAGIC;
}

/*
 * A shared file's descriptor of ours (struct shared, fd) is in gx's own files,
 * the first process's, whatever process maps the file: it is used from the
 * thread of whichever process unmaps it last, and closed there, which with
 * the number of the process that mapped it first closed something else of
 * another (the browser's epoll, its Wayland connection: lkl/kernel/syscalls.c,
 * LKL_GX_TO_FIRST and LKL_GX_IN_FIRST).
 */
#define LKL_GX_TO_FIRST 0x47580011
#define LKL_GX_IN_FIRST 0x47580012

static long in_first(long no, long a0, long a1, long a2, long a3)
{
	long args[6] = { a0, a1, a2, a3 }, params[6] = { no, (long)args };

	return lkl_syscall(LKL_GX_IN_FIRST, params);
}

static int to_first(int fd)
{
	long params[6] = { fd };

	return (int)lkl_syscall(LKL_GX_TO_FIRST, params);
}

static int memory_fs_first(int fd)
{
	struct lkl_statfs fs;

	return !in_first(__lkl__NR_fstatfs, fd, (long)&fs, 0, 0) && (long)fs.f_type == RAMFS_MAGIC;
}

/* Opens the file behind a guest descriptor for ourselves, in our files.
 * The caller's descriptor: /proc/thread-self (/proc/self is the first
 * process's, every task being a thread of it). */
static int open_again(int fd)
{
	char path[40] = "/proc/thread-self/fd/";
	int at = strlen(path), ours, first;

	for (int digit = 100000; digit; digit /= 10)
		if (fd >= digit || digit == 1)
			path[at++] = '0' + fd / digit % 10;
	path[at] = 0;
	ours = lkl_sys_open(path, LKL_O_RDWR, 0);
	if (ours < 0)
		ours = lkl_sys_open(path, LKL_O_RDONLY, 0);
	if (ours < 0)
		return ours;
	first = to_first(ours);
	lkl_sys_close(ours);
	return first;
}

/* Whether nothing can map the file again: it has no name, and nobody but us
 * has it open, not even in a message on its way between two sockets. The
 * kernel grants a write lease on exactly that condition. */
static int is_dead(const struct shared *s)
{
	struct lkl_stat st;

	return s->own && !in_first(__lkl__NR_fstat, s->fd, (long)&st, 0, 0) && !st.st_nlink &&
	       !in_first(__lkl__NR_fcntl, s->fd, LKL_F_SETLEASE, LKL_F_WRLCK, 0);
}

/* Fills the copy from the file, without making the kernel read holes: a file
 * of memory that was only sized, as shared memory is before it is mapped, is
 * all zeroes but for the page its last byte made (see ftruncate in gsys.c). */
static void load_shared(const struct shared *s, int fd, const struct lkl_stat *st)
{
	if (gmem_in_memory_fs(fd)) {
		uint64_t last = GX_PAGE_DOWN(st->st_size - 1);
		struct lkl_stat after;

		if (!st->st_blocks)
			return;
		/* That page alone: nothing else is. Every hole read is a page
		 * the kernel gives the file for good, and read whole, the
		 * shared memory Discord's login page makes (dozens of 2 MB,
		 * each a page in it) filled the kernel's 192 MB: it panicked.
		 * (Not with RWF_NOWAIT, which the memory filesystem refuses,
		 * nor page by page: its read-ahead makes the holes pages.) If
		 * the page was not the one there (the file has one more), the
		 * whole file after all. */
		if ((uint64_t)st->st_blocks * 512 <= GX_PAGE && (uint64_t)st->st_size > GX_PAGE &&
		    lkl_sys_pread64(fd, (char *)s->addr + last, st->st_size - last, last) ==
			    (long)(st->st_size - last) &&
		    !lkl_sys_fstat(fd, &after) && after.st_blocks == st->st_blocks)
			return;
	}
	read_file(fd, 0, (uint8_t *)s->addr, st->st_size);
}

static uint64_t kernel_free(void);

/* Gives up the copy of a shared file: its contents go back to the file. */
static void close_shared(struct shared *s)
{
	struct lkl_stat st;

	if (s->kept)
		kept_count--;

	if (s->fd >= 0) {
		if (s->written && !in_first(__lkl__NR_fstat, s->fd, (long)&st, 0, 0)) {
			uint64_t len = (uint64_t)st.st_size < s->size ? (uint64_t)st.st_size : s->size;

			if (gx_trace || getenv("GX_SHARED_LOG"))
				host_log("gx: shared file of %lu KB back to the file (kernel free %lu MB, %d kept, chunk %d)\n",
					 (unsigned long)(len >> 10), (unsigned long)(kernel_free() >> 20), kept_count,
					 !!s->chunk);

			/* To the memory filesystem, the pages that are not all
			 * zeroes, and no others: each page written there is the
			 * kernel's for good, and shared memory is mostly
			 * zeroes. Only while the file has none but the page of
			 * its last byte (ftruncate in gsys.c): the rest are
			 * holes, which read as zeroes. */
			int sparse = memory_fs_first(s->fd) && (uint64_t)st.st_blocks * 512 <= GX_PAGE;
			uint64_t last_page = GX_PAGE_DOWN(len - 1);

			for (uint64_t done = 0; done < len;) {
				uint64_t run = len - done;
				long n;

				if (sparse) {
					const uint64_t *w = (const uint64_t *)(s->addr + done);
					uint64_t page = len - done < GX_PAGE ? len - done : GX_PAGE, i = 0;

					while (i < page / 8 && !w[i])
						i++;
					if (i == page / 8 && done != last_page) {
						done += GX_PAGE;
						continue;
					}
					run = page;
				}
				n = in_first(__lkl__NR_pwrite64, s->fd, (long)((char *)s->addr + done), (long)run,
					     (long)done);
				if (n <= 0)
					break;
				done += n;
			}
		}
		in_first(__lkl__NR_close, s->fd, 0, 0, 0);
	}
	if (s->chunk)
		free_shared(s);
	else
		release(s->addr, s->size);
	memset(s, 0, sizeof(*s));
}

/* Forgets a shared file that is dead: nothing of it is worth writing. */
static void discard_shared(struct shared *s)
{
	in_first(__lkl__NR_close, s->fd, 0, 0, 0);
	kept_count--;
	if (s->chunk)
		free_shared(s);
	else
		release(s->addr, s->size);
	memset(s, 0, sizeof(*s));
}

/* Shared memory of a host that has none (the Switch 2): a file of the memory
 * filesystem without a name, whose one copy is ours (every view at its
 * address). Given back at its last view, every page of it written there
 * would be the kernel's for good (the memory filesystem drops none), and the
 * kernel has 192 MB. It stays ours instead, as pooled chunks do, until it is
 * dead or the table is nearly full. */
static int keep_unshared(const struct shared *s)
{
	struct lkl_stat st;

	return !s->chunk && s->own && !in_first(__lkl__NR_fstat, s->fd, (long)&st, 0, 0) && !st.st_nlink &&
	       memory_fs_first(s->fd);
}

/* What the kernel has free (not counting what it could drop of its caches). */
static uint64_t kernel_free(void)
{
	struct lkl_sysinfo info;
	long params[6] = { (long)&info };

	if (lkl_syscall(__lkl__NR_sysinfo, params))
		return ~0ULL;
	return (uint64_t)info.freeram * (info.mem_unit ? info.mem_unit : 1);
}

#define KERNEL_RESERVE (64UL << 20)

/* The files without a view are too many: the dead go, then the oldest in the
 * table until half are left. A small file of the memory filesystem that was
 * written stays a copy of ours, though, while the kernel is short: given
 * back, its contents would be the kernel's, every page of it (the memory
 * filesystem drops none), and a page that loads many at once (GitHub's) had
 * half of them given back together, which filled the kernel's 188 MB in three
 * seconds; it panicked. Our memory has room. Not so the host's shared memory
 * objects, which large files take one each: those go back all the same, and
 * so does everything once four times as many are kept. */
static void collect_shared(void)
{
	for (int i = 0; i < MAX_SHARED; i++)
		if (shared[i].kept && is_dead(&shared[i]))
			discard_shared(&shared[i]);
	for (int i = 0; i < MAX_SHARED && kept_count > KEEP_MAX / 2; i++) {
		struct shared *s = &shared[i];

		if (!s->kept)
			continue;
		if (s->written && s->chunk && s->chunk->pooled && kept_count < KEEP_MAX * 4 &&
		    kernel_free() < s->size + KERNEL_RESERVE && memory_fs_first(s->fd))
			continue;
		/* Ours without the host's objects to run out of: only the table's
		 * room limits them (see keep_unshared()). */
		if (s->written && !s->chunk && kept_count < MAX_SHARED - 32)
			continue;
		close_shared(s);
	}
}

/* The last view of a shared file is gone. The copy stays for a while: shared
 * memory is often unmapped by who filled it before who reads it maps it, and
 * writing it to the file and reading it back each time is most of the cost
 * of a picture going from one thread of Chromium to another. */
static void retire_shared(struct shared *s)
{
	if ((!s->chunk && !keep_unshared(s)) || !s->own) {
		close_shared(s);
		return;
	}
	s->kept = 1;
	if (++kept_count > KEEP_MAX)
		collect_shared();
}

uint8_t *gmem_shared_peek(int fd, uint64_t *size)
{
	struct lkl_stat st;
	uint8_t *found = NULL;

	if (lkl_sys_fstat(fd, &st))
		return NULL;
	host_lock_acquire(lock);
	for (int i = 0; i < MAX_SHARED && !found; i++) {
		if ((shared[i].views || shared[i].kept) && shared[i].dev == st.st_dev &&
		    shared[i].ino == st.st_ino) {
			found = (uint8_t *)shared[i].addr;
			*size = shared[i].size;
		}
	}
	host_lock_release(lock);
	return found;
}

/* How much of the arena a view takes: all of its file's chunk. */
static uint64_t view_span(const struct view *v)
{
	return v->object->chunk ? v->object->chunk->size : v->object->size;
}

/* Unmaps [addr, addr+size), which may hold views of shared files. */
/*
 * A library's mapping read in part (do_mmap()). ld.so maps a library whole,
 * with its first segment's protection, then lays the other segments over the
 * rest (mmap MAP_FIXED) and takes the access away from the holes between
 * (mprotect PROT_NONE): of the 161 MB of Firefox's libxul so mapped, the first
 * 48 MB stay; the 113 MB after were read (two seconds, in every process) to
 * be thrown away. So only the first segment is read; the rest of the range is
 * pending: what is laid over it, unmapped or made inaccessible is no longer
 * to be read, and whatever is left when the thread that mapped it makes
 * another call (gmem_pending_flush(), from dispatch()) is read then, before
 * that call. Nothing can look at the pages unread without a syscall first
 * but the thread itself, which ld.so does not. With the lock held.
 */
#define MAX_PENDING 64
static struct pending {
	uint64_t start, end;    /* of the guest's memory; end 0: a free slot */
	uint64_t file_off;      /* of start */
	int fd;
	const void *who;        /* the thread that mapped it */
} pending[MAX_PENDING];
volatile int gmem_pending;   /* how many slots are in use: dispatch() looks */

static long read_file(int fd, uint64_t off, uint8_t *dst, uint64_t len);

/* A free slot, or -1. */
static int pending_slot(void)
{
	for (int i = 0; i < MAX_PENDING; i++)
		if (!pending[i].end)
			return i;
	return -1;
}

/* Reads slot i's pages and frees it. */
static void pending_fill(int i)
{
	struct pending *pd = &pending[i];
	int prot = page_state[page_of(pd->start)] & PG_PROT;

	if (read_file(pd->fd, pd->file_off, (uint8_t *)pd->start, pd->end - pd->start) < 0)
		host_log("gx: a library's pages %#lx-%#lx could not be read\n", (unsigned long)pd->start,
			 (unsigned long)pd->end);
	if (prot != (GX_PROT_READ | GX_PROT_WRITE)) {
		uint64_t a = pd->start & ~(GX_PAGE - 1);

		host_protect((void *)a, GX_PAGE_UP(pd->end) - a, prot);
	}
	pd->end = 0;
	gmem_pending--;
}

/* Adds [start, end) of slot model's file as pending, or reads it now if there
 * is no slot for it. */
static void pending_add(const struct pending *model, uint64_t start, uint64_t end)
{
	int j = pending_slot();

	if (start >= end)
		return;
	if (j < 0) {
		struct pending tmp = *model;

		tmp.file_off = model->file_off + (start - model->start);
		tmp.start = start;
		tmp.end = end;
		read_file(tmp.fd, tmp.file_off, (uint8_t *)start, end - start);
		return;
	}
	pending[j] = *model;
	pending[j].file_off = model->file_off + (start - model->start);
	pending[j].start = start;
	pending[j].end = end;
	gmem_pending++;
}

/* [addr, addr+size) is no longer to be read: laid over, unmapped, or without
 * access. fill: it is to be read now instead (an access given back). */
static void pending_cut(uint64_t addr, uint64_t size, int fill)
{
	uint64_t a = addr, b = addr + size;

	for (int i = 0; i < MAX_PENDING && gmem_pending; i++) {
		struct pending keep = pending[i];
		uint64_t s, e;

		if (!keep.end || keep.end <= a || b <= keep.start)
			continue;
		s = keep.start > a ? keep.start : a;
		e = keep.end < b ? keep.end : b;
		/* The slot becomes the overlap: read, or dropped. */
		pending[i].file_off = keep.file_off + (s - keep.start);
		pending[i].start = s;
		pending[i].end = e;
		if (fill) {
			pending_fill(i);
		} else {
			pending[i].end = 0;
			gmem_pending--;
		}
		/* What was before and after it stays pending. */
		pending_add(&keep, keep.start, s);
		pending_add(&keep, e, keep.end);
	}
}

void gmem_pending_flush(const void *who)
{
	host_lock_acquire(lock);
	for (int i = 0; i < MAX_PENDING && gmem_pending; i++)
		if (pending[i].end && pending[i].who == who)
			pending_fill(i);
	host_lock_release(lock);
}

/*
 * How much of a mapping of a whole file to read now: if it is an ELF file
 * mapped from its start, its first segment only (see above); len otherwise.
 * first: its first page, read.
 */
static uint64_t first_segment(const uint8_t *first, uint64_t len)
{
	uint64_t phoff, filesz, offset;
	uint16_t phentsize, phnum;
	uint32_t type;

	if (memcmp(first, "\177ELF", 4) || first[4] != 2 /* 64 bits */)
		return len;
	memcpy(&phoff, first + 0x20, 8);
	memcpy(&phentsize, first + 0x36, 2);
	memcpy(&phnum, first + 0x38, 2);
	if (phentsize != 56 || phoff + (uint64_t)phnum * 56 > GX_PAGE)
		return len;
	for (int i = 0; i < phnum; i++) {
		const uint8_t *ph = first + phoff + i * 56;

		memcpy(&type, ph, 4);
		if (type != 1)    /* PT_LOAD */
			continue;
		memcpy(&offset, ph + 8, 8);
		memcpy(&filesz, ph + 32, 8);
		if (offset)
			return len;
		filesz = GX_PAGE_UP(filesz);
		return filesz < len ? filesz : len;
	}
	return len;
}

/*
 * The same part of the same file, mapped again: every process of a browser
 * maps its libraries, Firefox's libxul 154 MB of them, read from the card in
 * three seconds each time (the kernel's cache is too small to keep them). All
 * the processes are in this one address space: a mapping of it that another
 * process has, not writable and still there, is copied instead (tens of ms).
 * Code was patched where it was (patch_syscalls()): each svc #0 a branch to
 * its image's veneer pool, which nothing of a program's own branches to; the
 * copy has those made svc #0 again and is patched where it is. (cntvct_el0
 * made cntpct_el0 stays so: patching it again changes nothing.) With the lock
 * held: a mapping is not let go while it is copied.
 */
/* From 1 MB: the libraries of 1 to 8 MB that each new tab's process maps
 * (67 of them, 2.6 s, when it was 8 MB). */
#define FILE_COPY_MIN (1UL << 20)
#define MAX_FILE_COPIES 128
static struct file_copy {
	uint64_t dev, ino, mtime_ns, off;   /* the file and where in it */
	uint64_t src, len;                  /* where the guest has it as read; len 0: free */
	int exec;
} file_copies[MAX_FILE_COPIES];
static uint64_t file_copied_bytes, file_copy_ns;

static int file_key(int fd, struct lkl_stat *st)
{
	return lkl_sys_fstat(fd, st) == 0;
}

/* Forgets what overlaps [addr, addr+size). */
static void file_copies_forget(uint64_t addr, uint64_t size)
{
	for (int i = 0; i < MAX_FILE_COPIES; i++)
		if (file_copies[i].len && file_copies[i].src < addr + size && addr < file_copies[i].src + file_copies[i].len)
			file_copies[i].len = 0;
}

/* How many bytes of the file from off are had at *src, 0 if none. */
static uint64_t file_copy_find(const struct lkl_stat *st, uint64_t off, int exec, uint64_t *src)
{
	uint64_t mtime = (uint64_t)st->st_size;   /* with the inode: the same file (the root is read-only) */

	for (int i = 0; i < MAX_FILE_COPIES; i++) {
		struct file_copy *c = &file_copies[i];

		if (c->len && c->dev == (uint64_t)st->st_dev && c->ino == (uint64_t)st->st_ino &&
		    c->mtime_ns == mtime && c->off == off && c->exec == exec) {
			*src = c->src;
			return c->len;
		}
	}
	return 0;
}

static void file_copy_keep(const struct lkl_stat *st, uint64_t off, int exec, uint64_t src, uint64_t len)
{
	uint64_t mtime = (uint64_t)st->st_size;   /* with the inode: the same file (the root is read-only) */
	uint64_t ignored;
	int free_slot = -1;

	if (file_copy_find(st, off, exec, &ignored))
		return;
	for (int i = 0; i < MAX_FILE_COPIES && free_slot < 0; i++)
		if (!file_copies[i].len)
			free_slot = i;
	if (free_slot < 0)
		return;
	file_copies[free_slot] = (struct file_copy){ (uint64_t)st->st_dev, (uint64_t)st->st_ino, mtime, off, src, len, exec };
}

/* The copy of code at dst from src: svc #0 again where src had them patched. */
static void unpatch_copy(uint64_t dst, uint64_t src, uint64_t len)
{
	struct image *img = image_of(src);
	uint32_t *code = (uint32_t *)dst;

	if (!img || img->pool_next == img->pool)
		return;
	for (uint64_t k = 0; k < len / 4; k++) {
		uint32_t w = code[k];
		int64_t simm;
		uint64_t target;

		if ((w & 0xFC000000u) != 0x14000000u)
			continue;
		simm = (int64_t)((w & 0x03FFFFFFu) << 6) >> 6;
		target = src + k * 4 + (uint64_t)(simm * 4);
		if (target >= img->pool && target < img->pool_next)
			code[k] = SVC0;
	}
}

static void unmap_range(uint64_t addr, uint64_t size)
{
	file_copies_forget(addr, size);
	if (gmem_pending)
		pending_cut(addr, size, 0);
	uint64_t end = addr + size;

	while (addr < end) {
		uint8_t kind = page_state[page_of(addr)] & (PG_SHARED | PG_COPY | PG_HOLE);
		uint64_t run = GX_PAGE;
		struct view *v = NULL;

		while (addr + run < end &&
		       (page_state[page_of(addr + run)] & (PG_SHARED | PG_COPY | PG_HOLE)) == kind)
			run += GX_PAGE;
		if (kind & PG_HOLE) {
			addr += run;   /* never the guest's */
			continue;
		}
		if (!kind) {
			release(addr, run);
			addr += run;
			continue;
		}
		for (int i = 0; i < MAX_VIEWS && !v; i++)
			if (views[i].pages && addr >= views[i].base &&
			    addr < views[i].base + view_span(&views[i]))
				v = &views[i];
		if (!v) {
			addr += GX_PAGE;   /* not the guest's to unmap */
			continue;
		}
		if (run > v->base + view_span(v) - addr)
			run = v->base + view_span(v) - addr;
		/* The mapping goes when the guest has unmapped as much as it
		 * was given, in however many pieces. */
		v->pages -= run / GX_PAGE < v->pages ? run / GX_PAGE : v->pages;
		if (!v->pages) {
			struct shared *s = v->object;

			if (kind == PG_SHARED)
				unmap_chunk(s->chunk, v->base);
			if (!--s->views)
				retire_shared(s);
		}
		addr += run;
	}
}

/* A shared mapping of a regular file. Returns 0 if this one cannot be shared
 * (not a regular file, a file that outgrew its copy...) and is to be mapped
 * as a private copy instead. */
static long map_shared(uint64_t len, int prot, int fd, uint64_t off)
{
	uint64_t size = GX_PAGE_UP(len), base = 0;
	struct shared *s = NULL, *slot = NULL;
	struct view *v = NULL;
	struct lkl_stat st;

	if (lkl_sys_fstat(fd, &st) || (st.st_mode & LKL_S_IFMT) != LKL_S_IFREG)
		return 0;
	/* A view is a copy of the file, and what write() puts in the file later
	 * does not show in it. Whoever maps a file it can write, in a view it
	 * cannot write through, means to see those writes (SQLite does, with
	 * its databases): better no view than one that lies, and such programs
	 * read the file instead when there is none. A file without a name is
	 * shared memory, which nobody writes to with write(). */
	if (!(prot & GX_PROT_WRITE) && st.st_nlink > 0 &&
	    (lkl_sys_fcntl(fd, LKL_F_GETFL, 0) & LKL_O_ACCMODE) == LKL_O_RDWR)
		return -19;   /* ENODEV */
	for (int i = 0; i < MAX_VIEWS && !v; i++)
		if (!views[i].pages)
			v = &views[i];
	for (int i = 0; i < MAX_SHARED; i++) {
		if (!shared[i].views && !shared[i].kept) {
			if (!slot)
				slot = &shared[i];
		} else if (shared[i].dev == st.st_dev && shared[i].ino == st.st_ino) {
			s = &shared[i];
		}
	}
	if (s && s->kept && off + size > s->size) {
		/* It grew since: start again from the file. */
		close_shared(s);
		slot = s;
		s = NULL;
	}
	if (!v || (!s && !slot))
		return 0;

	if (!s) {
		s = slot;
		memset(s, 0, sizeof(*s));
		s->size = GX_PAGE_UP((uint64_t)st.st_size > off + len ? (uint64_t)st.st_size : off + len);
		if (alloc_shared(s)) {
			s->addr = s->chunk->addr + s->off;
		} else {
			/* No such memory on this host, or no more of it: one
			 * plain copy, which every view will be. Programs that
			 * tell their mappings apart by address (Chromium) do
			 * not survive it for long. */
			static int warned;

			if (!warned++)
				host_log("gx: no shared memory for a file of %lu KB: its mappings "
					 "will all be at one address\n", (unsigned long)(s->size >> 10));
			s->chunk = NULL;
			s->addr = find_free(s->size / GX_PAGE);
			if (!s->addr || commit(s->addr, s->size, GX_PROT_READ | GX_PROT_WRITE))
				return -GX_ENOMEM;
			memset(&page_state[page_of(s->addr)],
			       PG_USED | PG_COMMITTED | PG_COPY | GX_PROT_READ | GX_PROT_WRITE,
			       s->size / GX_PAGE);
		}
		load_shared(s, fd, &st);
		s->dev = st.st_dev;
		s->ino = st.st_ino;
		s->fd = open_again(fd);
		s->own = s->fd >= 0;
		if (!s->own)
			s->fd = to_first(fd);
		s->views = 1;   /* held until this view exists or fails */
	} else {
		if (s->kept) {
			s->kept = 0;
			kept_count--;
		}
		s->views++;
	}

	if (off + size > s->size) {
		host_log("gx: a shared file grew under its mappings; mapping a copy\n");
	} else if (!s->chunk) {
		base = s->addr;
		v->addr = base + off;
	} else {
		base = map_chunk(s->chunk->handle, s->chunk->size, prot);
		if (base)
			memset(&page_state[page_of(base)],
			       PG_USED | PG_COMMITTED | PG_SHARED | (prot & PG_PROT),
			       s->chunk->size / GX_PAGE);
		v->addr = base + s->off + off;
	}
	if (!base) {
		if (!--s->views)
			close_shared(s);
		return 0;
	}
	v->base = base;
	v->pages = size / GX_PAGE;
	v->object = s;
	s->written |= prot & GX_PROT_WRITE;
	return (long)v->addr;
}

/* ---------- files mapped without being read ---------- */

/*
 * A program's code and constants are mapped whole and read whole (do_mmap()):
 * a browser's are 256 MB, read in six seconds, of which it runs through a
 * part; and every process of a browser has its copy, in the one memory there
 * is for all of them (three processes had no room left for a fourth). So a
 * large mapping of a file that the guest cannot write to is not read: its
 * pages are the guest's with their protection and nothing there (PG_USED,
 * a protection, not PG_COMMITTED), and the first access to one, a fault,
 * brings a piece of the file in (gmem_fault()).
 *
 * That is in whatever thread touched the page, wherever it was: in the guest's
 * code, in the kernel copying a name out of the program's constants with its
 * processor in hand, in gx. So nothing of it asks the kernel: the file's
 * place on its disk is asked for when it is mapped (FIEMAP), and the pieces
 * are read from the host's file of the disk (host_image_read()), which only
 * a disk that does not change allows: the root's, read-only. Nor does it
 * take the lock of the address space, which is held across questions to the
 * kernel elsewhere: its own, and the one of the veneers.
 */
#define LAZY_UNIT (1UL << 20)
#define LAZY_MIN (4UL << 20)
#define MAX_LAZY 64
#define MAX_EXTENTS 512

struct extent {
	uint64_t logical, physical, length;
};

struct lazy {
	uint64_t addr, size;      /* size 0: free */
	uint64_t off, len;        /* of the file, at addr */
	int prot;
	int extents;
	struct extent *extent;
};

static struct lazy lazy[MAX_LAZY];
static struct host_lock *lazy_lock, *patch_lock;
/* Off: a browser runs through four fifths of its code wherever it is cut
 * (210 of 256 MB by pieces of 1 MB, 197 by 64 KB, which cost the host more
 * records than it has), so nothing is gained, and with several processes the
 * program was ended by the system in the middle of such a read, for a reason
 * not found. GX_LAZY=1 in the environment turns it on. */
static int lazy_off = 1;

static struct lazy *lazy_of(uint64_t addr)
{
	for (int i = 0; i < MAX_LAZY; i++)
		if (lazy[i].size && addr >= lazy[i].addr && addr - lazy[i].addr < lazy[i].size)
			return &lazy[i];
	return NULL;
}

static int is_lazy(const struct lazy *z, uint64_t page)
{
	return page_state[page] == (PG_USED | (z->prot & PG_PROT));
}

/* len bytes of the file at off, from its disk; what the file has no blocks
 * for stays as it is (zeroes). */
static int lazy_read(const struct lazy *z, uint64_t off, uint8_t *dst, uint64_t len)
{
	for (int i = 0; i < z->extents; i++) {
		const struct extent *e = &z->extent[i];
		uint64_t from = off > e->logical ? off : e->logical;
		uint64_t to = off + len < e->logical + e->length ? off + len : e->logical + e->length;

		if (from < to && host_image_read(e->physical + (from - e->logical), dst + (from - off), to - from))
			return -1;
	}
	return 0;
}

/* The piece of z around addr comes in. Under lazy_lock. */
static int lazy_load(struct lazy *z, uint64_t addr)
{
	uint64_t unit = addr & ~(LAZY_UNIT - 1), t0 = host_now_ns();
	uint64_t from = unit > z->addr ? unit : z->addr;
	uint64_t to = unit + LAZY_UNIT < z->addr + z->size ? unit + LAZY_UNIT : z->addr + z->size;

	for (uint64_t p = page_of(from), q; p < page_of(to); p = q) {
		uint64_t run = (uint64_t)arena + p * GX_PAGE, n, in_file;

		for (q = p; q < page_of(to) && is_lazy(z, q); q++)
			;
		if (q == p) {
			q++;   /* there already, or gone */
			continue;
		}
		n = (q - p) * GX_PAGE;
		if (commit_host((void *)run, n, GX_PROT_READ | GX_PROT_WRITE))
			return -1;
		in_file = run - z->addr < z->len ? z->len - (run - z->addr) : 0;
		if (in_file > n)
			in_file = n;
		if (in_file && lazy_read(z, z->off + (run - z->addr), (uint8_t *)run, in_file)) {
			host_decommit((void *)run, n);
			return -1;
		}
		if (z->prot & GX_PROT_EXEC) {
			int bad;

			host_lock_acquire(patch_lock);
			bad = patch_syscalls(run, n) < 0;
			host_lock_release(patch_lock);
			if (bad) {
				host_decommit((void *)run, n);
				return -1;
			}
		}
		if (host_protect((void *)run, n, z->prot)) {
			host_decommit((void *)run, n);
			return -1;
		}
		if (z->prot & GX_PROT_EXEC)
			host_flush_icache((void *)run, n);
		memset(&page_state[p], PG_USED | PG_COMMITTED | (z->prot & PG_PROT), q - p);
		count_committed(q - p, q);
		lazy_loaded += n;
	}
	lazy_ns += host_now_ns() - t0;
	return 0;
}

/* For gmem_fault(): whether the page at addr was one of these, and is there
 * now. */
static int lazy_fault(uint64_t addr)
{
	struct lazy *z = lazy_of(addr);
	int ret = 0;

	/* Only a page that is not there: one that is and refuses the access
	 * is another matter (the guest made it writable, or should not have
	 * touched it). */
	if (!z || !lazy_lock || !is_lazy(z, page_of(addr)))
		return 0;
	host_lock_acquire(lazy_lock);
	z = lazy_of(addr);
	if (z && page_state[page_of(addr)] == (PG_USED | PG_COMMITTED | (z->prot & PG_PROT)))
		ret = 1;   /* another thread brought it in meanwhile */
	else if (z && is_lazy(z, page_of(addr)))
		ret = !lazy_load(z, addr);
	host_lock_release(lazy_lock);
	return ret;
}

/* Before the protection of [addr, addr+size) changes: what of it was not
 * read is, so that it is the file's when it is next looked at. With the lock
 * of the address space held. */
static int lazy_settle(uint64_t addr, uint64_t size)
{
	int ret = 0;

	if (!lazy_lock)
		return 0;
	for (uint64_t at = addr; at < addr + size && !ret; at += GX_PAGE) {
		struct lazy *z = lazy_of(at);

		if (!z || !is_lazy(z, page_of(at)))
			continue;
		host_lock_acquire(lazy_lock);
		ret = lazy_load(z, at);
		host_lock_release(lazy_lock);
	}
	return ret;
}

/* What was mapped lazily in [addr, addr+size) is forgotten. */
static void lazy_forget(uint64_t addr, uint64_t size)
{
	if (!lazy_lock)
		return;
	host_lock_acquire(lazy_lock);
	for (int i = 0; i < MAX_LAZY; i++) {
		if (lazy[i].size && lazy[i].addr >= addr && lazy[i].addr + lazy[i].size <= addr + size) {
			free(lazy[i].extent);
			lazy[i].size = 0;
		}
	}
	host_lock_release(lazy_lock);
}

/*
 * Whether [addr, addr+size), len bytes of the file fd from off, is mapped
 * this way; do_mmap() reads it otherwise. With the lock of the address space
 * held, and the range the guest's to map.
 */
static int lazy_map(uint64_t addr, uint64_t size, uint64_t len, int prot, int fd, uint64_t off)
{
	static struct {
		uint64_t start, length;
		uint32_t flags, mapped, count, reserved;
		struct {
			uint64_t logical, physical, length, reserved64[2];
			uint32_t flags, reserved[3];
		} extent[MAX_EXTENTS];
	} map;   /* struct fiemap */
	static long root_dev = -1;
	static uint8_t ours[GX_PAGE], kernels[GX_PAGE];
	struct lkl_stat st;
	struct lazy *z = NULL, probe;
	uint64_t check;

	if (lazy_off && getenv("GX_LAZY"))
		lazy_off = 0;
	if (lazy_off || size < LAZY_MIN || (prot & GX_PROT_WRITE) || !(prot & PG_PROT) || (off & (GX_PAGE - 1)) ||
	    host_image_read(0, NULL, 0))
		return 0;
	if (root_dev < 0) {
		int root = lkl_sys_open("/", LKL_O_RDONLY | LKL_O_DIRECTORY, 0);

		if (root >= 0 && !lkl_sys_fstat(root, &st))
			root_dev = (long)st.st_dev;
		if (root >= 0)
			lkl_sys_close(root);
	}
	if (root_dev < 0 || lkl_sys_fstat(fd, &st) || (long)st.st_dev != root_dev)
		return 0;
	if (off + len > (uint64_t)st.st_size)
		len = off < (uint64_t)st.st_size ? st.st_size - off : 0;
	memset(&map, 0, 32);
	map.start = off;
	map.length = len;
	map.count = MAX_EXTENTS;
	if (lkl_sys_ioctl(fd, 0xC020660B /* FS_IOC_FIEMAP */, (long)&map) || !map.mapped || map.mapped >= MAX_EXTENTS)
		return 0;
	memset(&probe, 0, sizeof(probe));
	probe.extent = malloc(map.mapped * sizeof(struct extent));
	if (!probe.extent)
		return 0;
	for (uint32_t i = 0; i < map.mapped; i++) {
		/* Not known, not written yet, packed, in the inode, not whole
		 * blocks: none of that is read from the disk as it is. */
		if (map.extent[i].flags & 0xf8e) {
			free(probe.extent);
			return 0;
		}
		probe.extent[i].logical = map.extent[i].logical;
		probe.extent[i].physical = map.extent[i].physical;
		probe.extent[i].length = map.extent[i].length;
	}
	probe.extents = map.mapped;
	/* The same bytes as the kernel gives, at both ends: else the disk is
	 * not what it is taken for. */
	for (int end = 0; end < 2; end++) {
		uint64_t n = len < GX_PAGE ? len : GX_PAGE;

		check = end && len > GX_PAGE ? (len - 1) & ~(GX_PAGE - 1) : 0;
		if (check + n > len)
			n = len - check;
		memset(ours, 0, sizeof(ours));
		memset(kernels, 0, sizeof(kernels));
		if (lazy_read(&probe, off + check, ours, n) || read_file(fd, off + check, kernels, n) < 0 ||
		    memcmp(ours, kernels, n)) {
			host_log("gx: file %d is not on its disk where the kernel says: read whole\n", fd);
			free(probe.extent);
			lazy_off = 1;
			return 0;
		}
	}
	if (!lazy_lock) {
		lazy_lock = host_lock_new();
		patch_lock = host_lock_new();
	}
	host_lock_acquire(lazy_lock);
	for (int i = 0; i < MAX_LAZY; i++) {
		/* What was there before is gone: unmapped, or of a process
		 * that ended. */
		if (lazy[i].size && lazy[i].addr < addr + size && addr < lazy[i].addr + lazy[i].size) {
			free(lazy[i].extent);
			lazy[i].size = 0;
		}
		if (!lazy[i].size && !z)
			z = &lazy[i];
	}
	if (z) {
		probe.addr = addr;
		probe.off = off;
		probe.len = len;
		probe.prot = prot;
		memset(&page_state[page_of(addr)], PG_USED | (prot & PG_PROT), size / GX_PAGE);
		probe.size = size;
		*z = probe;
		lazy_mapped += size;
	}
	host_lock_release(lazy_lock);
	if (!z)
		free(probe.extent);
	return z != NULL;
}

static long do_mmap(uint64_t addr, uint64_t len, int prot, int flags, int fd, uint64_t off, const void *who)
{
	uint64_t size = GX_PAGE_UP(len);
	uint64_t now = len;   /* what is read now (see pending) */
	struct lkl_stat key;
	int keyed = 0;
	int anonymous = (flags & GX_MAP_ANONYMOUS) || fd < 0;
	long ret;

	if (!len)
		return -GX_EINVAL;

	if (!anonymous && (flags & GX_MAP_SHARED) &&
	    !(flags & (GX_MAP_FIXED | GX_MAP_FIXED_NOREPLACE)) && !(prot & GX_PROT_EXEC) &&
	    !(off & (GX_PAGE - 1))) {
		ret = map_shared(len, prot, fd, off);
		if (ret)
			return ret;
	}

	/*
	 * Anonymous private memory over data that is there already (a guard
	 * page made in the middle of what was just mapped, as Firefox's
	 * JavaScript engine does for every megabyte it takes): the same
	 * pages, cleared, with the guest's new idea of their protection, which
	 * is all data's protection is here. Given back to the host and taken
	 * again, the pages were cut out of the kernel's mapping of the data
	 * around them, which it takes away for a moment to do so: another
	 * thread at work there faulted, and on the Switch 2 the browser ended
	 * without a word. GX_FIXED_REMAP: as before.
	 */
	if ((flags & GX_MAP_FIXED) && anonymous && !(flags & GX_MAP_SHARED) && !(addr & (GX_PAGE - 1)) &&
	    in_arena(addr, size) && !(prot & GX_PROT_EXEC) && !getenv("GX_FIXED_REMAP")) {
		int same = 1;

		for (uint64_t p = page_of(addr); p < page_of(addr) + size / GX_PAGE && same; p++) {
			uint8_t st = page_state[p];

			/* Writable now, so writable for the host too: cleared here
			 * safely (a library's read-only data, cleared, ended the
			 * browser at its start). */
			same = (st & (PG_USED | PG_COMMITTED)) == (PG_USED | PG_COMMITTED) &&
			       (st & GX_PROT_WRITE) &&
			       !(st & (PG_SHARED | PG_COPY | PG_HOLE | GX_PROT_EXEC)) &&
			       is_data((uint64_t)arena + p * GX_PAGE, 0);
		}
		if (same) {
			static unsigned kept;

			file_copies_forget(addr, size);
			if (gmem_pending)
				pending_cut(addr, size, 0);
			memset((void *)addr, 0, size);
			memset(&page_state[page_of(addr)], PG_USED | PG_COMMITTED | (prot & PG_PROT), size / GX_PAGE);
			if (!kept++)
				host_log("gx: data mapped again in place, not given back and taken again\n");
			return (long)addr;
		}
	}

	if (flags & (GX_MAP_FIXED | GX_MAP_FIXED_NOREPLACE)) {
		if ((addr & (GX_PAGE - 1)) || !in_arena(addr, size))
			return -GX_ENOMEM;
		for (uint64_t p = page_of(addr); p < page_of(addr) + size / GX_PAGE; p++)
			if (page_state[p] & PG_HOLE)
				return -GX_ENOMEM;
		if (flags & GX_MAP_FIXED_NOREPLACE) {
			for (uint64_t p = page_of(addr); p < page_of(addr) + size / GX_PAGE; p++)
				if (page_state[p] & PG_USED)
					return -17; /* EEXIST */
		}
		unmap_range(addr, size);
		own(page_of(addr), size / GX_PAGE);
	} else {
		/* A file only to be read, mapped by the program and not by ld.so
		 * (Firefox's omni.ja: 100 MB in each process), is data: where
		 * code has a small window of its own (a stock kaiHEN), it took
		 * the room of the next tab's libraries, and of the video codecs. */
		if (!anonymous && !same_windows() && !(prot & GX_PROT_EXEC) && !(flags & GX_MAP_SHARED) &&
		    cur_from_loader == 0)
			addr = find_free_aligned(size / GX_PAGE, GX_PAGE, GX_ARENA_DATA);
		else
			addr = anonymous ? find_free_anonymous(size, prot) : new_image(size);
		if (!addr)
			return -GX_ENOMEM;
	}

	if (anonymous && (prot & PG_PROT) == WX_PROT) {
		/* Nothing of it is there until it is touched: see gmem_fault(). */
		if (commit(addr, size, 0))
			return -GX_ENOMEM;
		memset(&page_state[page_of(addr)], PG_USED | WX_PROT, size / GX_PAGE);
		return (long)addr;
	}
	if (anonymous) {
		/* Data is the host's to read and write whatever the guest says. */
		if ((prot & PG_PROT) && is_data(addr, prot)) {
			int bad;

			/* Outside the data window, this is a JIT's code to be
			 * (see host_nx.c, pool_take_skewed()). */
			gx_commit_anon = 1;
			bad = commit_host((void *)addr, size, DATA_PROT);
			gx_commit_anon = 0;
			if (bad)
				return -GX_ENOMEM;
			count_committed(size / GX_PAGE, page_of(addr) + size / GX_PAGE);
			commit_mmap += size / GX_PAGE;
			memset(&page_state[page_of(addr)], PG_USED | PG_COMMITTED | (prot & PG_PROT),
			       size / GX_PAGE);
			return (long)addr;
		}
		{
			int bad;

			gx_commit_anon = 1;
			bad = commit(addr, size, prot);
			gx_commit_anon = 0;
			return bad ? -GX_ENOMEM : (long)addr;
		}
	}

	if (lazy_map(addr, size, len, prot, fd, off)) {
		if (prot & GX_PROT_EXEC) {
			/* Its veneers' place while it is all free of code. */
			if (!image_of(addr))
				adopt_image(addr, size);
			host_log("gx: code of file %d at %#lx-%#lx (file offset %#lx), read as it runs\n", fd,
				 (unsigned long)addr, (unsigned long)(addr + size), (unsigned long)off);
		}
		return (long)addr;
	}
	if (commit(addr, size, GX_PROT_READ | GX_PROT_WRITE))
		return -GX_ENOMEM;
	{
		uint64_t t0 = host_now_ns();
		/* Read in large pieces, then let go of the kernel's copy: what
		 * is mapped is a copy of ours, and the kernel's memory is small
		 * (a browser's 300 MB of code filled it and it had to fight for
		 * every page it needed after). */
		long advice[6] = { fd, (long)off, (long)len, 2 /* POSIX_FADV_SEQUENTIAL */ };
		uint64_t copied = 0;

		/* Without the lock while the card is read: the range is ours
		 * already, committed, and its address not given yet; with the
		 * lock, every other thread's mmap, mprotect and turn of a page
		 * of compiled code waited for the read (88 ms seen, seconds
		 * for the browser's own code at start). */
		/* GX_NO_PENDING, GX_NO_FILECOPY: either of these turned off (trials). */
		int whole_lib = who && !off && len >= (16UL << 20) && !(prot & (GX_PROT_WRITE | GX_PROT_EXEC)) &&
				!(flags & GX_MAP_SHARED) && !getenv("GX_NO_PENDING");
		int copyable = len >= FILE_COPY_MIN && !(prot & GX_PROT_WRITE) && !(flags & GX_MAP_SHARED) &&
			       !getenv("GX_NO_FILECOPY");
		uint64_t had = 0, src = 0;

		/* Another process's, if it has it (see file_copies). */
		if (copyable && (keyed = file_key(fd, &key))) {
			had = file_copy_find(&key, off, !!(prot & GX_PROT_EXEC), &src);
			if (had) {
				uint64_t t1 = host_now_ns();

				if (whole_lib)
					now = first_segment((const uint8_t *)src, len);
				copied = had < now ? had : now;
				memcpy((void *)addr, (const void *)src, copied);
				if (prot & GX_PROT_EXEC)
					unpatch_copy(addr, src, copied);
				file_copied_bytes += copied;
				file_copy_ns += host_now_ns() - t1;
			}
		}
		host_lock_release(lock);
		if (copied < now) {
			if (len >= (1UL << 20))
				lkl_syscall(__lkl__NR_fadvise64, advice);
			/* A library mapped whole by ld.so: its first segment now. */
			if (whole_lib && !copied) {
				ret = read_file(fd, 0, (uint8_t *)addr, GX_PAGE);
				if (!ret)
					now = first_segment((const uint8_t *)addr, len);
			}
			ret = read_file(fd, off + copied, (uint8_t *)addr + copied, now - copied);
		} else {
			ret = 0;
		}
		if (len >= (1UL << 20)) {
			advice[3] = 4;   /* POSIX_FADV_DONTNEED */
			lkl_syscall(__lkl__NR_fadvise64, advice);
		}
		host_lock_acquire(lock);
		file_read_ns += host_now_ns() - t0;
		file_read_bytes += len;
		if (len >= (8UL << 20))
			host_log("gx: mmap of %lu MB of file %d at %#lx (prot %d, flags %#x, %lu MB read, %lu copied): %lu ms\n",
				 (unsigned long)(len >> 20), fd, (unsigned long)off, prot, flags,
				 (unsigned long)((now - copied) >> 20), (unsigned long)(copied >> 20),
				 (unsigned long)((host_now_ns() - t0) / 1000000));
	}
	if (ret < 0) {
		release(addr, size);
		return ret;
	}
	if (keyed && len >= FILE_COPY_MIN && !(prot & GX_PROT_WRITE) && !(flags & GX_MAP_SHARED))
		file_copy_keep(&key, off, !!(prot & GX_PROT_EXEC), addr, now);
	if (now < len) {
		struct pending model = { addr + now, addr + len, now, fd, who };

		pending_add(&model, addr + now, addr + len);
	}
	if (prot & GX_PROT_EXEC) {
		uint64_t t0 = host_now_ns();
		char link[32], path[160];
		long n;

		/* Which file the code is from: what a crash or a profile gives
		 * is an address, and this is how to tell which library it is in. */
		/* thread-self: /proc/self is the browser's table for every
		 * process of gx's (-P), and a child's program was taken for
		 * another file of the browser, and left without its fixes
		 * (fix_program(): its SharedMemoryTracker's CHECK stopped it). */
		snprintf(link, sizeof(link), "/proc/thread-self/fd/%d", fd);
		{
			long args[6] = { LKL_AT_FDCWD, (long)link, (long)path, sizeof(path) - 1 };

			n = lkl_syscall(__lkl__NR_readlinkat, args);
		}
		path[n > 0 ? n : 0] = 0;
		host_log("gx: code of %s at %#lx-%#lx (file offset %#lx)\n", n > 0 ? path : "?",
			 (unsigned long)addr, (unsigned long)(addr + size), (unsigned long)off);

		if (patch_lock)
			host_lock_acquire(patch_lock);
		n = patch_syscalls(addr, size);
		if (patch_lock)
			host_lock_release(patch_lock);
		if (n < 0) {
			release(addr, size);
			return -GX_ENOMEM;
		}
		if (n > 0)
			fix_program(path, addr, off, len);
		patch_ns += host_now_ns() - t0;
		if (size >= (8UL << 20))
			host_log("gx: %lu MB of code patched in %lu ms\n", (unsigned long)(size >> 20),
				 (unsigned long)((host_now_ns() - t0) / 1000000));
		host_flush_icache((void *)addr, size);
	}
	if (prot != (GX_PROT_READ | GX_PROT_WRITE)) {
		if (prot & PG_PROT) {
			/* Pending pages stay writable for their read (pending_fill()). */
			if (host_protect((void *)addr, now < len ? GX_PAGE_UP(now) : size, prot)) {
				release(addr, size);
				return -GX_ENOMEM;
			}
			memset(&page_state[page_of(addr)],
			       PG_USED | PG_COMMITTED | (prot & PG_PROT), size / GX_PAGE);
		} else {
			release(addr, size);
			commit(addr, size, 0);
		}
	}
	return (long)addr;
}

/*
 * What is where, for /proc/self/maps (the kernel's knows nothing of this
 * memory): the files a process mapped, noted as it does, the later over the
 * earlier. What is there and how it may be used is the pages' own state.
 */
#define MAPS 2048
static struct map_note {
	uint64_t lo, hi, off, dev, ino;
	int owner;                /* a process, + 1; 0: free */
	unsigned serial;
	char *path;               /* NULL: no file */
} map_notes[MAPS];
static uint8_t maps_noted[64];

void gmem_maps_note(int process, int on)
{
	if (process < 0 || process >= (int)sizeof(maps_noted))
		return;
	host_lock_acquire(lock);
	maps_noted[process] = on;
	for (int i = 0; i < MAPS; i++)
		if (map_notes[i].owner == process + 1) {
			free(map_notes[i].path);
			memset(&map_notes[i], 0, sizeof(map_notes[i]));
		}
	host_lock_release(lock);
}

/* Under the lock. */
static void maps_add(uint64_t addr, uint64_t size, int fd, uint64_t off)
{
	static unsigned serial;
	struct map_note *m = NULL;

	if (cur_owner >= sizeof(maps_noted) || !maps_noted[cur_owner])
		return;
	/* One that this covers whole is no more. */
	for (int i = 0; i < MAPS; i++) {
		struct map_note *o = &map_notes[i];

		if (o->owner == cur_owner + 1 && o->lo >= addr && o->hi <= addr + size) {
			free(o->path);
			memset(o, 0, sizeof(*o));
		}
		if (!o->owner && !m)
			m = o;
	}
	if (!m)
		return;
	m->lo = addr;
	m->hi = addr + size;
	m->owner = cur_owner + 1;
	m->serial = ++serial;
	if (fd >= 0) {
		char link[64], path[512];
		long args[6] = { LKL_AT_FDCWD, (long)link, (long)path, sizeof(path) - 1 };
		struct lkl_stat st;
		long n;

		snprintf(link, sizeof(link), "/proc/thread-self/fd/%d", fd);
		n = lkl_syscall(__lkl__NR_readlinkat, args);
		path[n > 0 ? n : 0] = 0;
		m->path = strdup(path);
		m->off = off;
		if (!lkl_sys_fstat(fd, &st)) {
			m->dev = st.st_dev;
			m->ino = st.st_ino;
		}
	}
}

static const struct map_note *maps_at(int process, uint64_t addr, uint64_t *until)
{
	const struct map_note *best = NULL;

	for (int i = 0; i < MAPS; i++) {
		const struct map_note *m = &map_notes[i];

		if (m->owner != process + 1)
			continue;
		if (addr >= m->lo && addr < m->hi) {
			if (!best || m->serial > best->serial)
				best = m;
		}
	}
	if (best && best->hi < *until)
		*until = best->hi;
	/* Where a later one begins, this one ends. */
	for (int i = 0; i < MAPS; i++) {
		const struct map_note *m = &map_notes[i];

		if (m->owner == process + 1 && m->lo > addr && m->lo < *until)
			*until = m->lo;
	}
	return best;
}

void gmem_maps(int process, uint64_t stack_lo, uint64_t stack_hi,
	       void (*line)(void *arg, const char *text, int len), void *arg)
{
	char text[700];
	uint64_t said = 0;        /* pages up to here are */

	host_lock_acquire(lock);
	for (uint64_t b = 0; b < arena_size / GX_PAGE / BLOCK_PAGES; b++) {
		if (block_owner[b] != process + 1)
			continue;
		for (uint64_t p = b * BLOCK_PAGES; p < (b + 1) * BLOCK_PAGES;) {
			uint8_t state = page_state[p] & (PG_USED | PG_HOLE | PG_SHARED | PG_PROT);
			uint64_t q = p + 1, lo, hi, end;
			const struct map_note *m;

			if (p < said || !(state & PG_USED) || (state & PG_HOLE)) {
				p = p < said ? said : p + 1;
				continue;
			}
			/* On into the blocks of the same process that follow. */
			while (q < arena_size / GX_PAGE && block_owner[q / BLOCK_PAGES] == process + 1 &&
			       (page_state[q] & (PG_USED | PG_HOLE | PG_SHARED | PG_PROT)) == state)
				q++;
			lo = (uint64_t)arena + p * GX_PAGE;
			hi = (uint64_t)arena + q * GX_PAGE;
			while (lo < hi) {
				int n, in_stack = lo >= stack_lo && lo < stack_hi;

				end = hi;
				if (in_stack && stack_hi < end)
					end = stack_hi;
				if (lo < stack_lo && stack_lo < end)
					end = stack_lo;
				m = maps_at(process, lo, &end);
				n = snprintf(text, sizeof(text), "%lx-%lx %c%c%c%c %08lx %02x:%02x %lu ",
					     (unsigned long)lo, (unsigned long)end,
					     (state & GX_PROT_READ) ? 'r' : '-', (state & GX_PROT_WRITE) ? 'w' : '-',
					     (state & GX_PROT_EXEC) ? 'x' : '-', (state & PG_SHARED) ? 's' : 'p',
					     m && m->path ? (unsigned long)(m->off + (lo - m->lo)) : 0UL,
					     m && m->path ? (unsigned)((m->dev >> 8) & 0xfff) : 0,
					     m && m->path ? (unsigned)(m->dev & 0xff) : 0,
					     m && m->path ? (unsigned long)m->ino : 0UL);
				if (in_stack || (m && m->path)) {
					while (n < 73)
						text[n++] = ' ';
					n += snprintf(text + n, sizeof(text) - n, "%s", in_stack ? "[stack]" : m->path);
				}
				text[n++] = '\n';
				line(arg, text, n);
				lo = end;
			}
			p = said = q;
		}
	}
	host_lock_release(lock);
}

/*
 * Halves of reservations given only in name. Each sandbox of Firefox's
 * libraries (RLBox, wasm2c: expat, woff2, graphite...) reserves 16 GB, nothing
 * to be read or written, to keep the 8 GB of it at a multiple of 8 GB and give
 * the rest back at once. All of gx's processes share one window, and a game
 * that lends a process with 63 GB of addresses for the data (Switch 1 games)
 * left no 16 GB in one piece after a few: the tab asking ended ("Your tab just
 * crashed"). Refused, such a reservation is given its first half, at a
 * multiple of its size, and the second is the process's in name only: given
 * back, nothing is done; touched (mprotect, a fixed mapping), refused.
 */
#define PHANTOMS 32
static struct { uint64_t start, end; uint8_t owner; } phantom[PHANTOMS];

static int in_phantom(uint64_t addr, uint64_t size)
{
	for (int i = 0; i < PHANTOMS; i++)
		if (phantom[i].end && phantom[i].owner == cur_owner &&
		    addr < phantom[i].end && addr + size > phantom[i].start)
			return i;
	return -1;
}

/* Firefox runs (gelf.c): a sandbox's 16 GB refused is not the end of a tab (gsys.c). */
int gmem_firefox;

long gmem_mmap(uint64_t addr, uint64_t len, int prot, int flags, int fd, uint64_t off)
{
	return gmem_mmap_by(addr, len, prot, flags, fd, off, NULL);
}

/* who: the guest's thread that asks, for what may be read later (pending). */
long gmem_mmap_by(uint64_t addr, uint64_t len, int prot, int flags, int fd, uint64_t off, const void *who)
{
	long ret;

	host_lock_acquire(lock);
	if ((flags & (GX_MAP_FIXED | GX_MAP_FIXED_NOREPLACE)) && in_phantom(addr, GX_PAGE_UP(len)) >= 0) {
		host_log("gx: a fixed mapping at %#lx, in a reservation given in name only: refused\n",
			 (unsigned long)addr);
		host_lock_release(lock);
		return -GX_ENOMEM;
	}
	ret = do_mmap(addr, len, prot, flags, fd, off, who);
	/* The place chosen had the kernel's own things in it (gx's window is
	 * also where the system maps memory of its own, outside gx's knowledge,
	 * as time goes on): marked a hole, and another place taken. Refused,
	 * the browser ended. */
	for (int tries = 0; ret == -GX_ENOMEM && gx_foreign_seen && tries < 4 &&
			    !(flags & (GX_MAP_FIXED | GX_MAP_FIXED_NOREPLACE)); tries++) {
		gx_foreign_seen = 0;
		ret = do_mmap(addr, len, prot, flags, fd, off, who);
		if (ret >= 0 || ret < -4096)
			host_log("gx: a mapping met the system's memory in its place: taken elsewhere\n");
	}
	gx_foreign_seen = 0;
	if (ret == -GX_ENOMEM && !prot && (flags & GX_MAP_ANONYMOUS) && !(flags & GX_MAP_SHARED) &&
	    !(flags & (GX_MAP_FIXED | GX_MAP_FIXED_NOREPLACE)) && len >= (8UL << 30) && !(len & (len - 1))) {
		int slot = -1;

		for (int i = 0; i < PHANTOMS; i++)
			if (!phantom[i].end) {
				slot = i;
				break;
			}
		if (slot >= 0 && ((ret = do_mmap(0, len / 2, prot, flags, fd, off, who)) >= 0 || ret < -4096)) {
			static int said;

			phantom[slot].start = (uint64_t)ret + len / 2;
			phantom[slot].end = (uint64_t)ret + len;
			phantom[slot].owner = cur_owner;
			if (said < 20 && ++said)
				host_log("gx: %lu MB of addresses given as %lu MB at %#lx, the rest in name only\n",
					 (unsigned long)(len >> 20), (unsigned long)(len >> 21), (unsigned long)ret);
			len /= 2;
		}
	}
	if (ret >= 0 || ret < -4096)
		maps_add((uint64_t)ret, GX_PAGE_UP(len), (flags & GX_MAP_ANONYMOUS) ? -1 : fd, off);
	host_lock_release(lock);
	return ret;
}

long gmem_reserve_image(uint64_t span)
{
	uint64_t addr;

	host_lock_acquire(lock);
	addr = new_image(GX_PAGE_UP(span));
	if (addr)
		commit(addr, GX_PAGE_UP(span), 0);
	host_lock_release(lock);
	return addr ? (long)addr : -GX_ENOMEM;
}

long gmem_munmap(uint64_t addr, uint64_t len)
{
	uint64_t size = GX_PAGE_UP(len);

	if ((addr & (GX_PAGE - 1)) || !in_arena(addr, size))
		return -GX_EINVAL;
	host_lock_acquire(lock);
	{
		int i = in_phantom(addr, size);

		if (i < 0) {
			unmap_range(addr, size);
		} else {
			uint64_t ps = phantom[i].start, pe = phantom[i].end, end = addr + size;

			/* What is around the phantom is real. */
			if (addr < ps)
				unmap_range(addr, ps - addr);
			if (end > pe)
				unmap_range(pe, end - pe);
			/* What is left of it: one piece, or none. */
			if (addr <= ps && end >= pe)
				phantom[i].end = 0;
			else if (addr <= ps)
				phantom[i].start = end;
			else if (end >= pe)
				phantom[i].end = addr;
			else
				phantom[i].end = 0;   /* a hole in the middle: forget it all */
		}
	}
	for (int i = 0; i < MAX_IMAGES; i++) {
		struct image *img = &images[i];

		if (!img->end || addr > img->start || addr + size < img->end)
			continue;
		release(img->pool, img->pool_end - img->pool);
		memset(img, 0, sizeof(*img));
	}
	/* Blocks with nothing left in them are nobody's again. V8 tries ten
	 * reservations of 32 GB at the start of a renderer, given back at
	 * once: the blocks stayed the renderer's, two places of 32 GB lost to
	 * the other processes, and an extension's process found none for its
	 * cage (Oilpan: Out of memory). Only for a gigabyte or more given back:
	 * smaller pieces may be mapped again at their place by who had them. */
	if (size >= (1UL << 30)) {
		uint64_t total = arena_size / GX_PAGE, first = page_of(addr), last = first + size / GX_PAGE - 1;

		for (uint64_t b = first / BLOCK_PAGES; b <= last / BLOCK_PAGES; b++) {
			uint64_t p = b * BLOCK_PAGES, end = p + BLOCK_PAGES > total ? total : p + BLOCK_PAGES;

			if (!block_owner[b])
				continue;
			for (; p < end; p++) {
				if (!(p & 7) && p + 8 <= end && !*(const uint64_t *)&page_state[p]) {
					p += 7;
					continue;
				}
				if (page_state[p] & PG_USED)
					break;
			}
			if (p >= end)
				block_owner[b] = 0;
		}
	}
	host_lock_release(lock);
	return 0;
}

/* Everything a process had goes, when it has ended and its threads with it. */
void gmem_release_owner(int process)
{
	uint64_t blocks = (arena_size / GX_PAGE + BLOCK_PAGES - 1) / BLOCK_PAGES, freed = 0;
	uint8_t o = (uint8_t)process + 1;

	host_lock_acquire(lock);
	jit_hold[(uint8_t)process] = 0;
	for (int i = 0; i < PHANTOMS; i++)
		if (phantom[i].owner == (uint8_t)process)
			phantom[i].end = 0;   /* in its blocks: unmapped below */
	for (uint64_t b = 0, e; b < blocks; b = e) {
		uint64_t addr, size;

		e = b + 1;
		if (block_owner[b] != o)
			continue;
		while (e < blocks && block_owner[e] == o)
			e++;
		addr = (uint64_t)arena + b * BLOCK_PAGES * GX_PAGE;
		size = (e - b) * BLOCK_PAGES * GX_PAGE;
		if (addr + size > (uint64_t)arena + arena_size)
			size = (uint64_t)arena + arena_size - addr;
		for (uint64_t p = page_of(addr); p < page_of(addr) + size / GX_PAGE; p++)
			freed += !!(page_state[p] & PG_COMMITTED);
		unmap_range(addr, size);
		lazy_forget(addr, size);
		for (int i = 0; i < MAX_IMAGES; i++) {
			struct image *img = &images[i];

			if (!img->end || addr > img->start || addr + size < img->end)
				continue;
			release(img->pool, img->pool_end - img->pool);
			memset(img, 0, sizeof(*img));
		}
		memset(&block_owner[b], 0, e - b);
	}
	host_lock_release(lock);
	host_log("gx: %lu MB of an ended process given back\n", (unsigned long)(freed * GX_PAGE >> 20));
}

long gmem_mprotect(uint64_t addr, uint64_t len, int prot)
{
	uint64_t size = GX_PAGE_UP(len);
	uint64_t first, n;
	long ret = 0;

	if ((addr & (GX_PAGE - 1)) || !in_arena(addr, size))
		return -GX_ENOMEM;
	host_lock_acquire(lock);
	if (in_phantom(addr, size) >= 0) {
		host_log("gx: mprotect at %#lx, in a reservation given in name only: refused\n", (unsigned long)addr);
		host_lock_release(lock);
		return -GX_ENOMEM;
	}
	if (gmem_pending)
		pending_cut(addr, size, (prot & PG_PROT) != 0);
	if (prot & GX_PROT_WRITE)
		file_copies_forget(addr, size);
	first = page_of(addr);
	n = size / GX_PAGE;
	if (lazy_settle(addr, size)) {
		host_lock_release(lock);
		return -GX_ENOMEM;
	}
	/* Pages are handled in runs that share a state, so that a run mapped
	 * PROT_NONE is committed and the others only change protection. */
	for (uint64_t p = first; p < first + n && !ret;) {
		uint64_t q = p;
		uint64_t run_addr = (uint64_t)arena + p * GX_PAGE;

		while (q < first + n && page_state[q] == page_state[p])
			q++;
		if (!(page_state[p] & PG_USED) || (page_state[p] & PG_HOLE)) {
			ret = -GX_ENOMEM;
		} else if (page_state[p] & PG_COPY) {
			/* One protection cannot suit every view of the copy. */
		} else if ((prot & PG_PROT) == WX_PROT && !(page_state[p] & PG_SHARED)) {
#ifdef __SWITCH2__
			/* No faults reach gx there (gmem_fault() never runs): the
			 * page is made writable now, not executable, and becomes
			 * code again when the guest asks for read and execute.
			 * Who does that writes some code and gives it back, before
			 * running it (libgxproc.so's fixes of Chromium, at its
			 * start: written to code, they killed the browser without
			 * a word). */
			if ((page_state[p] & PG_COMMITTED) &&
			    host_protect((void *)run_addr, (q - p) * GX_PAGE, GX_PROT_READ | GX_PROT_WRITE))
				ret = -13;
			else
#endif
			/* The host's protection follows when the page is touched:
			 * see gmem_fault(). */
			memset(&page_state[p], PG_USED | WX_PROT | (page_state[p] & PG_COMMITTED), q - p);
		} else if (!(page_state[p] & PG_COMMITTED)) {
			if (!(prot & PG_PROT))
				;   /* reserved it was, reserved it stays */
			else if (is_data(run_addr, prot)) {
				/* A reservation made accessible: outside the data
				 * window, a JIT's code to be (pool_take_skewed()). */
				gx_commit_anon = 1;
				if (commit_data(run_addr, (q - p) * GX_PAGE, prot))
					ret = -GX_ENOMEM;
				gx_commit_anon = 0;
			} else {
				/* A reservation made accessible: what a JIT does. */
				gx_commit_anon = 1;
				if (commit(run_addr, (q - p) * GX_PAGE, prot))
					ret = -GX_ENOMEM;
				gx_commit_anon = 0;
			}
		} else if (!(page_state[p] & (PG_SHARED | GX_PROT_EXEC)) && is_data(run_addr, prot)) {
			/* Data: the protection is the guest's idea of it, no more. */
			memset(&page_state[p], PG_USED | PG_COMMITTED | (prot & PG_PROT), q - p);
		} else {
			/* Dropping all access keeps the contents: the guest may restore it. */
			if (host_protect((void *)run_addr, (q - p) * GX_PAGE, prot)) {
				/* A view of a shared file may be stuck with the
				 * protection it was mapped with. */
				if (!(page_state[p] & PG_SHARED))
					ret = -13; /* EACCES: the host refuses this protection */
			} else
				memset(&page_state[p], PG_USED | PG_COMMITTED | (prot & PG_PROT) |
				       (page_state[p] & PG_SHARED), q - p);
		}
		p = q;
	}
	host_lock_release(lock);
	return ret;
}

/*
 * Data the guest made inaccessible and let go (how PartitionAlloc decommits),
 * when memory is short: the units of it that are whole go back to the host and
 * become a reservation again, and the rest is cleared and kept (giving back
 * less than a unit would cut the host's mappings in pieces, see DATA_UNIT).
 * The guest only uses it again by making it accessible, which commits it anew
 * (commit_data()). What is still accessible is only cleared: the guest may
 * touch it at any time, and nothing would commit it then.
 */
static void release_data(uint64_t p, uint64_t q)
{
	const uint64_t unit = DATA_UNIT / GX_PAGE;

	while (p < q) {
		uint64_t u = (p + unit) & ~(unit - 1);
		uint64_t a = (uint64_t)arena + p * GX_PAGE;

		if (u > q)
			u = q;
		if (!(p & (unit - 1)) && u - p == unit && !image_of(a) &&
		    !image_of(a + DATA_UNIT - 1)) {
			host_decommit((void *)a, DATA_UNIT);
			memset(&page_state[p], PG_USED, unit);
			count_committed(-(int64_t)unit, 0);
			madv_released += unit;
		} else {
			memset((void *)a, 0, (u - p) * GX_PAGE);
			madv_kept_none += u - p;
		}
		p = u;
	}
}

long gmem_madvise(uint64_t addr, uint64_t len, int advice)
{
	uint64_t size = GX_PAGE_UP(len);
	int low;

	if ((addr & (GX_PAGE - 1)) || !in_arena(addr, size))
		return -GX_EINVAL;
	advice_calls[advice & 31]++;
	advice_pages[advice & 31] += size / GX_PAGE;
	if (advice != MADV_DONTNEED)
		return 0;
	madv_calls[size < (64UL << 10) ? 0 : size < (1UL << 20) ? 1 : 2]++;
	/* Private anonymous memory reads as zeroes afterwards, and allocators
	 * count on it. */
	host_lock_acquire(lock);
	low = host_memory_low();
	for (uint64_t p = page_of(addr), end = p + size / GX_PAGE; p < end;) {
		uint8_t state = page_state[p];
		uint64_t q = p;

		while (q < end && page_state[q] == state)
			q++;
		if (!(state & PG_COMMITTED) || (state & (PG_SHARED | PG_COPY))) {
			/* nothing there, or not private */
		} else if (getenv("GX_MADV_KEEP")) {
			/* A trial: nothing given back; what is writable cleared. */
			if ((state & GX_PROT_WRITE) && !is_wx(state))
				memset(arena + p * GX_PAGE, 0, (q - p) * GX_PAGE);
		} else if (is_wx(state)) {
			/* Not to be written to from here: it may be executable. */
			host_decommit(arena + p * GX_PAGE, (q - p) * GX_PAGE);
			memset(&page_state[p], PG_USED | WX_PROT, q - p);
			count_committed(-(int64_t)(q - p), 0);
			madv_wx += q - p;
		} else if (low && !(state & PG_PROT) && is_data((uint64_t)arena + p * GX_PAGE, 0)) {
			release_data(p, q);
		} else if (state & GX_PROT_WRITE) {
			/* Cleared and kept. */
			memset(arena + p * GX_PAGE, 0, (q - p) * GX_PAGE);
			madv_kept_rw += q - p;
		} else if (!(state & PG_PROT) && is_data((uint64_t)arena + p * GX_PAGE, 0)) {
			memset(arena + p * GX_PAGE, 0, (q - p) * GX_PAGE);
			madv_kept_none += q - p;
		} else if (!(state & PG_PROT)) {
			host_decommit(arena + p * GX_PAGE, (q - p) * GX_PAGE);
			memset(&page_state[p], PG_USED, q - p);
			count_committed(-(int64_t)(q - p), 0);
		}
		p = q;
	}
	host_lock_release(lock);
	return 0;
}

int gmem_accessible(uint64_t addr, uint64_t len, int write)
{
	uint8_t need = PG_COMMITTED | (write ? GX_PROT_WRITE : GX_PROT_READ);

	if (!len || !in_arena(addr, 1))
		return 1;   /* not ours to judge: the host's own memory */
	if (!in_arena(addr, len))
		return 0;
	for (uint64_t p = page_of(addr); p <= page_of(addr + len - 1); p++)
		if ((page_state[p] & need) != need && !is_wx(page_state[p]))
			return 0;
	return 1;
}

void gmem_set_brk(uint64_t start)
{
	(void)start;
	host_lock_acquire(lock);
	/* The break lives in its own reservation; nothing needs it to follow
	 * the program image. */
	brk_start = find_free(BRK_SIZE / GX_PAGE);
	if (brk_start)
		memset(&page_state[page_of(brk_start)], PG_USED, BRK_SIZE / GX_PAGE);
	brk_cur = brk_start;
	host_lock_release(lock);
}

long gmem_brk(uint64_t addr)
{
	host_lock_acquire(lock);
	if (brk_start && addr >= brk_start && addr <= brk_start + BRK_SIZE) {
		uint64_t old_top = GX_PAGE_UP(brk_cur), new_top = GX_PAGE_UP(addr);

		if (new_top > old_top) {
			if (commit(old_top, new_top - old_top, GX_PROT_READ | GX_PROT_WRITE) == 0)
				brk_cur = addr;
		} else {
			if (new_top < old_top) {
				host_decommit((void *)new_top, old_top - new_top);
				memset(&page_state[page_of(new_top)], PG_USED,
				       (old_top - new_top) / GX_PAGE);
			}
			brk_cur = addr;
		}
	}
	addr = brk_cur;
	host_lock_release(lock);
	return (long)addr;
}

/* For crash reports: the image addr belongs to, if any. */
int gmem_describe(uint64_t addr, uint64_t *base)
{
	struct image *img;

	if (!in_arena(addr, 1))
		return 0;
	img = image_of(addr);
	*base = img ? img->start : (uint64_t)arena;
	return img ? 2 : 1;
}

/* Where the images have a window of their own (a stock kaiHEN), how much of
 * it is in blocks of 2 MB no process has: what a new process could load its
 * program and libraries into. -1: one window for all. */
long gmem_images_room(void)
{
	uint64_t room = 0;

	if (same_windows())
		return -1;
	for (uint64_t b = (window_lo[GX_ARENA_IMAGES] + BLOCK_PAGES - 1) / BLOCK_PAGES;
	     (b + 1) * BLOCK_PAGES <= window_hi[GX_ARENA_IMAGES]; b++) {
		uint64_t p = b * BLOCK_PAGES, e = p + BLOCK_PAGES;

		if (block_owner[b])
			continue;
		while (p < e && !(page_state[p] & (PG_USED | PG_HOLE)))
			p++;
		if (p == e)
			room += BLOCK_PAGES * GX_PAGE;
	}
	return (long)room;
}

/* Whether two addresses of the arena are in blocks of the same process. */
int gmem_same_owner(uint64_t a, uint64_t b)
{
	if (!in_arena(a, 1) || !in_arena(b, 1))
		return 0;
	return block_owner[page_of(a) / BLOCK_PAGES] == block_owner[page_of(b) / BLOCK_PAGES];
}
