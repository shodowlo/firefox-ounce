/*
 * host_nx.c - the host layer and entry point for Horizon (Nintendo Switch,
 * libnx). The LKL host operations are the ones of nro/source/nx_host.c.
 *
 * On the SD card:
 *   sdmc:/gx/sysroot/      copied to the root of the LKL filesystem
 *   sdmc:/gx/programs.txt  one command per line, offered as a menu, under the
 *                          name in brackets if it starts with one. Before the
 *                          program: -t traces the guest's syscalls, -b gives
 *                          a headless Chromium the screen and the controls
 *                          (cdp.c; the keys are at host_input()), -w is a
 *                          Wayland display for one with a window (wl.c), @<image>
 *                          takes an ext4 image of sdmc:/gx as the root instead
 *                          of the sysroot, ><file> copies a guest file to
 *                          sdmc:/gx when the guest exits
 *   sdmc:/gx/gx.log        everything gx and the guest print
 *
 * The screen is the text console until the guest creates an EGL window
 * surface, which takes the screen over; the console comes back when the guest
 * calls eglTerminate(). Meanwhile text only goes to the log.
 *
 * Guest memory. Horizon has no mmap: the only way to put memory at an address
 * of our choosing, and the only memory that can be made executable, is "code
 * memory", an alias of heap pages (svcMapProcessCodeMemory). So the arena is
 * a reserved range of addresses, and committing pages maps pages of a pool
 * taken from the heap. Protections follow the kernel's rules:
 *   - never writable and executable at once;
 *   - a page stays "code" (None, R or RX at will) until it is made writable,
 *     which turns it into "data" (None, R or RW at will) for good;
 *   - a data page becomes code again only by unmapping and remapping it,
 *     which keeps its contents but leaves a short window without the page.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <dirent.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <switch.h>
#include <sys/iosupport.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <png.h>
#include <turbojpeg.h>
#include <zlib.h>
#include <lkl.h>
#include <lkl_host.h>
#include "gx.h"
#include "nat.h"
#include "cdp.h"
#include "wl.h"
#include "glwin.h"
#include "video.h"
#include "overlay.h"
#include "keys.h"
#include <math.h>

/* Where everything is on the SD card: the root image next to the program, the
 * log, and programs.txt if there is to be a menu. */
#include "paths.h"   /* that folder */
/* What runs when there is no programs.txt: the whole browser with its window
 * (-w) and the debugging pipe (-b), drawing with the GPU, V8 with its
 * compilers. build-nx.sh writes the same line, with the flags of its build of
 * the image, in programs.txt. */
/* V8's. On the Switch 2, no compiled code at all (--jitless, the
 * interpreter): its code memory is writable and executable by turns, each
 * turn a fault that gx handles (gmem_fault()), and there a fault never
 * reaches the program. Homebrew there runs in a game's process on the stock
 * kernel, which kills the process instead (seen: a read of an unmapped page
 * on purpose ended it; on the Switch 1, Atmosphere enables user exception
 * handlers). */
/*
 * The Switch 2's guest memory (GX_STOCK_MEMORY): data by
 * svcMapPhysicalMemory in the alias region, and images, two ways:
 * - stock kaiHEN: in a window of the stack region by RO's JIT commands.
 *   Room for one Chromium: no -P.
 * - a kaiHEN RO with the process memory commands (GX_RO_MEMORY, build-nx.sh
 *   SWITCH2_RO=1): the code mapping syscalls through RO, as on the Switch 1,
 *   anywhere out of the alias region; and the reservations of gigabytes
 *   (places of 32 GB for each process of the browser) in both.
 */
#ifdef __SWITCH2__
#define GX_STOCK_MEMORY 1
#endif

#ifdef __SWITCH2__
#define JS_FLAGS "--js-flags=--jitless "
#else
#define JS_FLAGS "--js-flags=--no-sparkplug "
#endif
#define DEFAULT_COMMAND \
	"-w -b -c3 @chromium-full.ext4 =profile.ext4 -A225,46,1150,80 /usr/lib/chromium/chromium " \
	"--no-sandbox --single-process --no-zygote --ozone-platform=wayland --user-data-dir=/root/profile " \
	"--no-first-run --no-default-browser-check --disable-breakpad --disable-crashpad-for-testing " \
	"--test-type --password-store=basic --disable-background-networking --disable-component-update " \
	"--disk-cache-size=33554432 --media-cache-size=33554432 --disable-quic --hide-crash-restore-bubble " \
	"--enable-spatial-navigation --remote-debugging-pipe --disable-blink-features=AutomationControlled " \
	/* One renderer for every site: in a single process Chromium stops \
	   (GetProcessHostForSiteInstance) when a site wants one of its own, \
	   as a download from "Save link as" did. */ \
	"--disable-site-isolation-trials " \
	"--disable-features=OptimizationHints,OptimizationGuideModelDownloading,OptimizationGuideOnDeviceModel," \
	"OnDeviceModelBackgroundDownload,MediaRouter,DialMediaRouteProvider,BackForwardCache " \
	"--force-gpu-mem-available-mb=128 --force-gpu-mem-discardable-limit-mb=32 " \
	"--force-max-texture-size=4096 " \
	/* nouveau's GPU clock drifts: Chromium then sees no frame presented and \
	   leaves fullscreen after 1.5 s. */ \
	"--disable-gl-extensions=GL_EXT_disjoint_timer_query,GL_EXT_disjoint_timer_query_webgl2," \
	"GL_ARB_timer_query,GL_EXT_timer_query " \
	JS_FLAGS \
	"--use-gl=angle --use-angle=gles-egl --ignore-gpu-blocklist --disable-gpu-sandbox --in-process-gpu " \
	"https://www.google.com/"
/* The kernel's memory holds every file that is not on the root image (its
 * /tmp, a browser's profile and cache) and its network buffers: a browser on
 * a busy site went through 192 MB and the kernel panicked. With a profile
 * on a disk of its own and the page cache dropped when little is free
 * (gsys.c), 400 of 512 MB stayed free while a browser played videos. At
 * 384 MB, 200 to 300 stayed free, most of the rest a cache it can drop, while
 * the guest ran out of its 1.6 GB (a game of a page, then another site). At
 * 256, 130 stayed free and 40 to 60 could not be dropped (/tmp and shared
 * memory files): 192, and the guest has the difference.
 *
 * nohz=off: the kernel's tick keeps going when it has nothing to do. Without
 * it, each time it went idle and back (several times a syscall when threads
 * take turns) it stopped and restarted its tick, each a wake of the host
 * thread that is its timer: two threads making syscalls at once paid 55 us a
 * call and 35 with it, and a page animating 400 boxes went from 27 to 38
 * pictures a second. -xh in programs.txt starts the kernel without it. */
#define KERNEL_MEM_MB 192
#define STR_(x) #x
#define STR(x) STR_(x)
#define KERNEL_ARGS "mem=" STR(KERNEL_MEM_MB) "M loglevel=5 nohz=off"
#define KERNEL_ARGS_NOHZ "mem=" STR(KERNEL_MEM_MB) "M loglevel=5"
static const size_t kernel_mem = (size_t)KERNEL_MEM_MB << 20;
static size_t peak_host_heap, peak_heap_all;
extern int lkl_blk_sync;   /* gx/lkl/virtio_blk.c */
/* Left to malloc for stacks (a megabyte a thread, eighty threads), libnx, the
 * GPU driver and the video decoder, whose pictures are here too: with 256 MB a
 * third 1080p video in a row left no stack for a new thread, and a game of a
 * page (WebGL) then a video had the host use 320 MB and its shaders fail at
 * 300. YouTube, going from page to page with a video decoder open (60 MB
 * each) and a preview opening another, went to 470 MB and lost the GPU at
 * 448. Less when the homebrew runs as an applet and the whole heap is a few
 * hundred megabytes. */
#define HEAP_KEPT (512UL << 20)
#define HEAP_KEPT_SMALL (48UL << 20)
#define POOL_WORTH_IT (192UL << 20)
#define POOL_MAX ((2048UL - 16) << 20)   /* see host_reserve() */
/* Host functions called for the guest (the GL driver) run on these too. On
 * the Switch 2 the driver is Zink over NVK, whose shader compiler (NIR, NAK)
 * wants more than Mesa for the Switch did, and an overflow there is a fault,
 * which ends the process without a word (see JS_FLAGS). Not more: the stacks
 * are in the stack region, of which the images take most (host_reserve()). */
#ifdef __SWITCH2__
#define MAIN_STACK (4UL << 20)
#define THREAD_STACK (2UL << 20)
#else
#define MAIN_STACK (4UL << 20)
#define THREAD_STACK (1UL << 20)
#endif
/* The only priority Horizon time-slices: guest threads may spin. */
#define GUEST_PRIO 0x3B

/* The cores our threads may run on: those the system gives the program
 * (svcGetInfo), which on the Switch 1 are three and on the Switch 2 more;
 * three had been written in, which left the Switch 2's others idle. */
static u64 cores = 0x7;
static int core_list[64] = { 0, 1, 2 }, core_count = 3;

static void cores_init(void)
{
	u64 mask = 0;

	if (R_SUCCEEDED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && mask) {
#ifdef __SWITCH2__
		cores = mask;
#else
		cores = mask & 0x7 ? mask & 0x7 : mask;
#endif
	}
	core_count = 0;
	for (int i = 0; i < 64; i++)
		if (cores >> i & 1)
			core_list[core_count++] = i;
}

static Mutex print_lock, mem_lock, screen_lock;
static FILE *log_file;
static int log_every_line;   /* -xs: each line written out at once (a death on the Switch 2 says nothing) */
static volatile int finished;
/* Something died that the guest cannot go on without: the main thread then
 * says so on the screen, where the browser's last picture would otherwise
 * stay as if it had frozen, and ends the program. ran_out: memory was
 * refused before it, the likely reason. */
static volatile int crashed, ran_out;
static volatile int console_on = 1;   /* changed under screen_lock */

/*
 * The console and whoever takes the screen from it. The console draws under
 * screen_lock, and only under it: when libnx fails to get a buffer to draw in
 * (which happens, for a reason still unknown), the thread that draws stops
 * for good inside libnx, lock in hand, and nothing else may depend on it.
 */
static void console_off(void)
{
	int locked = 0;

	for (int i = 0; i < 50 && !(locked = mutexTryLock(&screen_lock)); i++)
		svcSleepThread(10000000ULL);
	if (!locked) {
		/* The thread that draws is stuck: take the window as it is. */
		console_on = 0;
		nwindowReleaseBuffers(nwindowGetDefault());
		return;
	}
	if (console_on) {
		console_on = 0;
		consoleExit(NULL);
	}
	mutexUnlock(&screen_lock);
}

static __attribute__((unused)) void console_back(void)
{
	if (!mutexTryLock(&screen_lock))
		return;
	if (!console_on) {
		consoleInit(NULL);
		console_on = 1;
	}
	mutexUnlock(&screen_lock);
}

/* ---------- console, logging ---------- */

/* Where the thread that has print_lock is, for the watchdog to tell when it
 * never lets go: 1 the console, 2 the log, 3 the card. */
static volatile int print_stage;

/*
 * The log as it is written, for whoever reads it on the network (port
 * LOG_PORT, log_server()): the last LOG_RING bytes, then what comes, as it
 * comes. The card has it only a quarter of a second later, and only once
 * the program is left; this is the way to watch a browser running, and to
 * see its last lines when it dies without a word (the Switch 2's way).
 */
#define LOG_PORT 6100
#define LOG_RING (512 << 10)
static char log_ring[LOG_RING];
static volatile u64 log_ring_end;   /* bytes ever written; under print_lock */

static void log_ring_add(const void *buf, size_t len)
{
	const char *p = buf;

	for (size_t i = 0; i < len; i++)
		log_ring[(log_ring_end + i) % LOG_RING] = p[i];
	__atomic_store_n(&log_ring_end, log_ring_end + len, __ATOMIC_RELEASE);
}

/* Without a thread of its own (log_tick(), from host_input()): the process
 * may have so many, and the Switch's limit (0x10801) had a browser of four
 * tabs refused one, and end. */
static int log_listener = -1, log_client = -1;
static int log_threaded;   /* GX_LOG_THREAD: log_tick() on a thread of its own (log_thread()) */
static u64 log_sent;

static void log_server_start(void)
{
	int listener = socket(AF_INET, SOCK_STREAM, 0), one = 1;
	struct sockaddr_in at = { .sin_family = AF_INET, .sin_port = htons(LOG_PORT) };

	setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (listener < 0 || bind(listener, (struct sockaddr *)&at, sizeof(at)) || listen(listener, 2) ||
	    fcntl(listener, F_SETFL, fcntl(listener, F_GETFL, 0) | O_NONBLOCK) < 0) {
		host_log("gx: no log on the network (%d)\n", errno);
		if (listener >= 0)
			close(listener);
		return;
	}
	log_listener = listener;
	host_log("gx: the log is on the network too, port %d\n", LOG_PORT);
}

/* What the reader has not had yet, as much as goes without waiting. */
static void log_tick(void)
{
	if (log_listener < 0)
		return;
	if (log_client < 0) {
		int client = accept(log_listener, NULL, NULL);
		u64 end;

		if (client < 0)
			return;
		fcntl(client, F_SETFL, fcntl(client, F_GETFL, 0) | O_NONBLOCK);
		log_client = client;
		end = __atomic_load_n(&log_ring_end, __ATOMIC_ACQUIRE);
		log_sent = end > LOG_RING ? end - LOG_RING : 0;
	}
	for (int i = 0; i < 16; i++) {
		u64 end = __atomic_load_n(&log_ring_end, __ATOMIC_ACQUIRE);
		char chunk[4096];
		size_t n = 0;
		ssize_t r;

		if (end - log_sent > LOG_RING)
			log_sent = end - LOG_RING;   /* fell behind: what is still there */
		while (log_sent + n < end && n < sizeof(chunk)) {
			chunk[n] = log_ring[(log_sent + n) % LOG_RING];
			n++;
		}
		if (!n)
			return;
		r = send(log_client, chunk, n, 0);
		if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return;
		if (r <= 0) {
			close(log_client);
			log_client = -1;
			return;
		}
		log_sent += (u64)r;
	}
}

static void sync_log(void);

void host_console_write(int fd, const void *buf, size_t len)
{
	mutexLock(&print_lock);
	log_ring_add(buf, len);
	print_stage = 1;
	/* The console only under screen_lock: libnx takes a buffer of the
	 * screen when text is drawn as well as in consoleUpdate(), and two
	 * threads doing so at once stopped both for good, this one with the
	 * log in hand and every thread of the kernel waiting on it. Not for
	 * long either: the text is in the log anyway. */
	if (console_on) {
		int locked = 0;

		for (int i = 0; i < 20 && !(locked = mutexTryLock(&screen_lock)); i++)
			svcSleepThread(1000000ULL);
		if (locked) {
			if (console_on)
				fwrite(buf, 1, len, stdout);
			mutexUnlock(&screen_lock);
		}
	}
	print_stage = 2;
	if (log_file) {
		static u64 synced;
		u64 now = armGetSystemTick();

		/* What is not committed to the card is lost if the console is
		 * switched off or the program is killed. */
		static u64 started;

		fwrite(buf, 1, len, log_file);
		/* Every line while things start: a start that hangs is seen
		 * once in a while, and its last lines are what tells where.
		 * After, a quarter of a second's lines at once (and all of them
		 * at the end of each of the watchdog's reports, and when
		 * something dies: sync_log()): a line at a time, the report
		 * every ten seconds was eighty writes to the card in a row,
		 * and a video stopped for a quarter of a second each time. */
		/* At most every 50 ms while things start, not every line: each
		 * line written and synced to the card was some milliseconds of
		 * the thread that said it, and of all the others waiting on the
		 * log meanwhile (1.2 s of a browser's start, a line per library
		 * it loads). What fflush() writes is the file system's, in its
		 * own process: a program that dies loses only what was not
		 * written yet; fsync() is for the console switched off, every
		 * two seconds. The network has every line at once (log_ring). */
		static u64 committed;

		if (!started)
			started = now;
#ifdef GX_RO_MEMORY
		/* The build for kaiHEN's process memory commands: as the other
		 * one (every line at once with -xs; the network has them all). */
		if (log_every_line ||
		    armTicksToNs(now - synced) > (armTicksToNs(now - started) < 20000000000ULL ? 50000000ULL : 250000000ULL)) {
#else
		if (armTicksToNs(now - synced) >
		    (gx_trace ? 20000000ULL : armTicksToNs(now - started) < 20000000000ULL ? 50000000ULL : 250000000ULL)) {
#endif
			print_stage = 3;
			fflush(log_file);
			if (armTicksToNs(now - committed) > 2000000000ULL) {
				fsync(fileno(log_file));
				committed = now;
			}
			synced = now;
		}
	}
	print_stage = 0;
	mutexUnlock(&print_lock);
	/* A program about to end itself on purpose (Firefox's MOZ_CRASH, an
	 * assertion, memory refused) says why first, then faults: on the
	 * Switch 2 no fault reaches gx and the process stops at once, with
	 * that line not on the card nor on the network yet. Written out
	 * now, and a moment for the network's reader. */
	if (len > 8 && (memmem(buf, len, "MOZ_CRASH", 9) || memmem(buf, len, "Assertion failure", 17) ||
			memmem(buf, len, "MOZ_RELEASE_ASSERT", 18) || memmem(buf, len, "out of memory", 13) ||
			memmem(buf, len, "Out of memory", 13) || memmem(buf, len, "Fatal error", 11))) {
		static int said;

		if (said++ < 8) {
			sync_log();
			svcSleepThread(300000000ULL);
		}
	}
}

#ifdef __SWITCH2__
static ssize_t stderr_to_log(struct _reent *r, void *fd, const char *ptr, size_t len)
{
	host_console_write(2, ptr, len);
	return len;
}
#endif

static void sync_log(void)
{
	mutexLock(&print_lock);
	if (log_file) {
		fflush(log_file);
		fsync(fileno(log_file));
	}
	mutexUnlock(&print_lock);
}

void host_log(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;

	static u64 started;
	int at = 0;

	/* The lines of our own say when, in seconds from the start. */
	if (!started)
		started = armGetSystemTick();
	if (fmt[0] == 'g' && fmt[1] == 'x' && fmt[2] == ':') {
		u64 ms = armTicksToNs(armGetSystemTick() - started) / 1000000;

		at = snprintf(buf, sizeof(buf), "[%4lu.%03lu] ", (unsigned long)(ms / 1000),
			      (unsigned long)(ms % 1000));
	}
	va_start(ap, fmt);
	n = at + vsnprintf(buf + at, sizeof(buf) - at, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(buf) - 1)
		n = sizeof(buf) - 1;
	host_console_write(2, buf, n);
}

/* ---------- memory ---------- */

#define PG_MAPPED 0x80
#define PG_DATA 0x40   /* was made writable: no longer "code" for the kernel */
/* The protection the kernel has for the page, which it wants uniform over
 * the range of a call; a page just mapped has one of its own. */
#define PG_PERM 0x07
enum { P_FRESH, P_NONE, P_R, P_RW, P_RX };

static uint8_t *arena;
static size_t shared_budget;   /* what __libnx_initheap() left out of the heap */
/* What is known of each arena page, in leaves made as the arena fills: it is
 * tens of gigabytes of addresses, nearly all of them never used. */
#define LEAF_PAGES 1024
struct leaf {
	uint32_t src[LEAF_PAGES];      /* pool page behind each arena page */
	uint8_t flags[LEAF_PAGES];
};
static struct leaf **leaves;

static uint8_t flags_at(size_t p)
{
	struct leaf *l = leaves[p / LEAF_PAGES];

	return l ? l->flags[p % LEAF_PAGES] : 0;
}

static uint32_t src_at(size_t p)
{
	struct leaf *l = leaves[p / LEAF_PAGES];

	return l ? l->src[p % LEAF_PAGES] : 0;
}

static void set_flags(size_t p, size_t n, uint8_t flags)
{
	for (; n; p++, n--)
		if (leaves[p / LEAF_PAGES])
			leaves[p / LEAF_PAGES]->flags[p % LEAF_PAGES] = flags;
}

static int set_page(size_t p, uint32_t src, uint8_t flags)
{
	struct leaf **l = &leaves[p / LEAF_PAGES];

	if (!*l && !(*l = calloc(1, sizeof(**l))))
		return -1;
	(*l)->src[p % LEAF_PAGES] = src;
	(*l)->flags[p % LEAF_PAGES] = flags;
	return 0;
}
static uint8_t *pool, *pool_used;
static size_t pool_pages, pool_hint, pool_free;
static Handle self;

/*
 * The code mapping syscalls. On the Switch 2, homebrew runs in a game's
 * process, whose policy has none of them (kaiHEN's JIT.md); kaiHEN's RO, as
 * it is, maps code for it: read and execute, from pages of its heap, at an
 * address it chooses (its JIT commands, which libounce's Jit API uses). The
 * session is the one hbloader hands every NRO, as its "ldr:ro" service
 * override. The rest of the guest's memory is made otherwise: see "the
 * Switch 2's guest memory" below.
 */
#ifdef __SWITCH2__
enum { RO_MAP_JIT_CODE = 65010, RO_UNMAP_JIT_CODE = 65011 };
/* kaiHEN's process memory commands (GX_RO_MEMORY). */
enum {
	RO_GET_PROCESS_MEMORY_VERSION = 65100, RO_MAP_PROCESS_CODE = 65101,
	RO_UNMAP_PROCESS_CODE = 65102, RO_SET_PROCESS_PERMISSION = 65103,
};
static Service ro;
static unsigned long jit_made, jit_unmade;   /* RO's mappings made and taken away, in all */
/* What the JIT's turns cost (host_jit_report(), every 10 s): RO's calls and
 * their time, the pauses of a process's threads, how many, and their time. */
static volatile u64 ro_calls, ro_ns, pause_calls, pause_threads, pause_ns;

static int ro_open(void)
{
	Handle session = smGetServiceOverride(smEncodeName("ldr:ro"));

	if (session == INVALID_HANDLE) {
		host_log("gx: no ldr:ro session from the Homebrew loader: start Firefox Ounce from hbmenu\n");
		return -1;
	}
	serviceCreate(&ro, session);
	ro.own_handle = 0;   /* hbloader's: never closed here */
#ifdef GX_RO_MEMORY
	{
		/* kaiHEN's process memory commands (libkaihen PROCESS_MEMORY.md):
		 * a RO without them answers the version with an error. */
		const u64 pid_placeholder = 0;
		u64 version = 0;
		Result rc = serviceDispatchInOut(&ro, RO_GET_PROCESS_MEMORY_VERSION, pid_placeholder,
						 version, .in_send_pid = true);

		if (R_FAILED(rc)) {
			host_log("gx: this Firefox Ounce needs kaiHEN's RO with the process memory commands "
				 "(%#x): use the usual firefox-ounce.nro with a stock kaiHEN\n", rc);
			return -1;
		}
		host_log("gx: kaiHEN's RO has the process memory commands (version %lu): memory as "
			 "on the Switch 1\n", (unsigned long)version);
	}
#endif
	return 0;
}

static Result ro_call3(u32 cmd, u64 a, u64 b, u64 c)
{
	const struct {
		u64 pid_placeholder, a, b, c;
	} in = { 0, a, b, c };
	u64 t0 = armGetSystemTick();
	Result rc = serviceDispatchIn(&ro, cmd, in, .in_send_pid = true);

	__atomic_add_fetch(&ro_calls, 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(&ro_ns, armTicksToNs(armGetSystemTick() - t0), __ATOMIC_RELAXED);
	if (R_SUCCEEDED(rc) && cmd == RO_MAP_JIT_CODE)
		jit_made++;
	else if (R_SUCCEEDED(rc) && cmd == RO_UNMAP_JIT_CODE)
		jit_unmade++;
	return rc;
}

#ifdef GX_RO_MEMORY
/* The code mapping syscalls, made by RO on this process. */
static Result code_map(u64 dst, u64 src, u64 len)
{
	return ro_call3(RO_MAP_PROCESS_CODE, dst, src, len);
}

static Result code_unmap(u64 dst, u64 src, u64 len)
{
	return ro_call3(RO_UNMAP_PROCESS_CODE, dst, src, len);
}

static Result code_permission(u64 addr, u64 len, u32 perm)
{
	return ro_call3(RO_SET_PROCESS_PERMISSION, addr, len, perm);
}
#endif
#else
static int ro_open(void) { return 0; }

static Result code_map(u64 dst, u64 src, u64 len)
{
	return svcMapProcessCodeMemory(self, dst, src, len);
}

static Result code_unmap(u64 dst, u64 src, u64 len)
{
	return svcUnmapProcessCodeMemory(self, dst, src, len);
}

static Result code_permission(u64 addr, u64 len, u32 perm)
{
	return svcSetProcessMemoryPermission(self, addr, len, perm);
}
#endif

/*
 * Where the arena goes. The address space of the process is 512 GB with a
 * Homebrew Loader that asks for 39 bits (64 GB otherwise), but the kernel puts
 * the regions it keeps for the heap, the stacks and its aliases anywhere in
 * it, and things are mapped here and there: no single free run is sure to be
 * large enough for a program like Chromium. So the arena is a window of the
 * address space, the one with the most free addresses in it, and what is not
 * free in the window is reported to the core as holes.
 */
#define MAX_SPANS 64
#define SPAN_MARGIN (16UL << 20)   /* left free around what others mapped */
#define SPAN_MIN (256UL << 20)

static struct span {
	u64 start, end;
} spans[MAX_SPANS];                /* the free runs of the window, in order */
static int span_count;
static u64 window_start, window_end;

/* Lists the free runs of the address space where code memory may go. */
static __attribute__((unused)) void find_spans(void)
{
	enum { ALIAS, HEAP, STACK, ASLR, REGIONS };
	static const InfoType types[REGIONS][2] = {
		{ InfoType_AliasRegionAddress, InfoType_AliasRegionSize },
		{ InfoType_HeapRegionAddress, InfoType_HeapRegionSize },
		{ InfoType_StackRegionAddress, InfoType_StackRegionSize },
		{ InfoType_AslrRegionAddress, InfoType_AslrRegionSize },
	};
	u64 start[REGIONS] = { 0 }, len[REGIONS] = { 0 };
	u64 addr, end;

	for (int i = 0; i < REGIONS; i++) {
		svcGetInfo(&start[i], types[i][0], CUR_PROCESS_HANDLE, 0);
		svcGetInfo(&len[i], types[i][1], CUR_PROCESS_HANDLE, 0);
	}
	addr = start[ASLR];
	end = start[ASLR] + len[ASLR];
	while (addr < end) {
		MemoryInfo info;
		u32 page_info;
		u64 from, to;

		if (R_FAILED(svcQueryMemory(&info, &page_info, addr)) || !info.size)
			break;
		from = addr;
		to = info.addr + info.size < end ? info.addr + info.size : end;
		addr = info.addr + info.size;
		if (info.type != MemType_Unmapped)
			continue;
		/* The free block, cut at each region it runs into. */
		while (from < to) {
			u64 stop = to, next = to, lo, hi;

			for (int i = 0; i < ASLR; i++) {
				if (from >= start[i] && from < start[i] + len[i]) {
					stop = from;              /* inside one: skip it */
					next = start[i] + len[i];
				} else if (start[i] > from && start[i] < stop) {
					stop = start[i];
					next = start[i] + len[i];
				}
			}
			lo = (from + SPAN_MARGIN + 0x1fffff) & ~0x1fffffUL;
			hi = stop > SPAN_MARGIN ? (stop - SPAN_MARGIN) & ~0x1fffffUL : 0;
			if (hi > lo && hi - lo >= SPAN_MIN && span_count < MAX_SPANS) {
				spans[span_count].start = lo;
				spans[span_count].end = hi;
				span_count++;
			}
			from = next > from ? next : to;
		}
	}
}

/* Keeps the window of at most len bytes with the most free addresses. */
static __attribute__((unused)) void choose_window(u64 len)
{
	u64 best = 0, best_start = 0, total = 0, everywhere = 0;
	int kept = 0;

	for (int i = 0; i < span_count; i++)
		everywhere += spans[i].end - spans[i].start;

	for (int i = 0; i < span_count; i++) {
		u64 free_bytes = 0;

		for (int k = i; k < span_count && spans[k].start < spans[i].start + len; k++)
			free_bytes += (spans[k].end < spans[i].start + len ? spans[k].end
									   : spans[i].start + len) -
				      spans[k].start;
		if (free_bytes > best) {
			best = free_bytes;
			best_start = spans[i].start;
		}
	}
	window_start = best_start;
	window_end = best_start;
	for (int i = 0; i < span_count; i++) {
		if (spans[i].start < best_start || spans[i].start >= best_start + len)
			continue;
		spans[kept] = spans[i];
		if (spans[kept].end > best_start + len)
			spans[kept].end = best_start + len;
		window_end = spans[kept].end;
		total += spans[kept].end - spans[kept].start;
		kept++;
	}
	span_count = kept;
	host_log("gx: %lu GB of addresses free in %d runs, between %#lx and %#lx\n",
		 (unsigned long)(total >> 30), span_count, (unsigned long)window_start,
		 (unsigned long)window_end);
	/* Each: a guest wants some large ones in one piece (Chromium's heaps,
	 * 16 to 32 GB, aligned). */
	for (int i = 0; i < span_count; i++)
		host_log("gx:   run %d: %#lx, %lu MB\n", i, (unsigned long)spans[i].start,
			 (unsigned long)((spans[i].end - spans[i].start) >> 20));
	/* The runs, and how many places of 32 GB at a multiple of 32 GB they
	 * hold: what a browser's processes each want one to three of. */
	{
		int places = 0;

		for (int i = 0; i < span_count; i++) {
			u64 first = (spans[i].start + (32UL << 30) - 1) >> 35, last = spans[i].end >> 35;

			places += last > first ? (int)(last - first) : 0;
		}
		host_log("gx: %d places of 32 GB\n", places);
	}
	/* What the system allows the process, all told: threads and memory.
	 * Not on the Switch 2: the game's process may not read its resource
	 * limits (svcGetResourceLimit*Value: the process ended there). */
#ifndef __SWITCH2__
	{
		Handle limit = 0;
		s64 threads = 0, threads_now = 0, mem = 0, mem_now = 0;
		u64 aslr = 0;

		svcGetInfo(&aslr, InfoType_AslrRegionSize, CUR_PROCESS_HANDLE, 0);
		if (R_SUCCEEDED(svcGetInfo((u64 *)&limit, InfoType_ResourceLimit, INVALID_HANDLE, 0)) && limit) {
			svcGetResourceLimitLimitValue(&threads, limit, LimitableResource_Threads);
			svcGetResourceLimitCurrentValue(&threads_now, limit, LimitableResource_Threads);
			svcGetResourceLimitLimitValue(&mem, limit, LimitableResource_Memory);
			svcGetResourceLimitCurrentValue(&mem_now, limit, LimitableResource_Memory);
			svcCloseHandle(limit);
		}
		host_log("gx: the system allows %ld threads (%ld now), %ld MB (%ld MB now); %lu GB of addresses, "
			 "%lu GB of them free, %lu GB in a window of %lu GB\n", (long)threads, (long)threads_now,
			 (long)(mem >> 20), (long)(mem_now >> 20), (unsigned long)(aslr >> 30),
			 (unsigned long)(everywhere >> 30), (unsigned long)(total >> 30), (unsigned long)(len >> 30));
	}
#else
	(void)everywhere;
#endif
}

/* The holes are what lies between the free runs of the window. */
int host_reserved_hole(int index, void **addr, size_t *len)
{
	if (index + 1 >= span_count)
		return 0;
	*addr = (void *)spans[index].end;
	*len = spans[index + 1].start - spans[index].end;
	return 1;
}

#ifndef GX_STOCK_MEMORY
/* Data and images anywhere in the window. */
void host_arena_window(int kind, uint64_t *start, uint64_t *end)
{
	(void)kind;
	*start = window_start;
	*end = window_end;
}

static void heap_take_from_shared(size_t more);

void *host_reserve(size_t *len)
{
	size_t size = 0, kept = HEAP_KEPT;
	void *addr;

#ifdef GX_RO_MEMORY
	host_log("gx: asking kaiHEN's RO for the process memory commands\n");
	sync_log();
#endif
	if (ro_open())
		return NULL;
#ifdef GX_RO_MEMORY
	sync_log();
#endif
	/* What gmem.c keeps for every page of the window comes out of the
	 * host's heap: more for a larger window than the usual (the GPU
	 * driver was refused memory to compile a shader with what was left). */
	if (*len > (256UL << 30)) {
		kept += ((*len - (256UL << 30)) >> 12) + (16UL << 20);
		heap_take_from_shared(128UL << 20);
	}
	find_spans();
#ifdef GX_RO_MEMORY
	host_log("gx: %d free runs of addresses\n", span_count);
	sync_log();
#endif
	choose_window(*len);
#ifdef GX_RO_MEMORY
	sync_log();
#endif
	if (!span_count)
		return NULL;
	/* So that libnx maps nothing of its own where the guest will be. */
	virtmemLock();
	for (int i = 0; i < span_count; i++)
		virtmemAddReservation((void *)spans[i].start, spans[i].end - spans[i].start);
	virtmemUnlock();
	addr = (void *)window_start;
	*len = window_end - window_start;
	arena = addr;
	leaves = calloc(*len / GX_PAGE / LEAF_PAGES + 1, sizeof(*leaves));

	/* The pool is all the heap but what the host keeps for itself, by
	 * count: what the heap has not handed out yet, less what is kept. Not
	 * by asking for pool and kept at once, as before, nor by asking for
	 * what is kept after the pool: newlib's malloc refuses 2 GB or more
	 * (which held the pool to 1648 MB when the heap had 1940 for it), and
	 * says yes to sizes it does not have. */
	{
		extern char *fake_heap_start, *fake_heap_end;
		struct mallinfo mi = mallinfo();
		size_t heap = fake_heap_end - fake_heap_start;
		size_t free_now = heap > mi.uordblks ? heap - mi.uordblks : 0;

		if (free_now < kept + POOL_WORTH_IT)
			kept = HEAP_KEPT_SMALL;
		size = free_now > kept ? (free_now - kept) & ~((16UL << 20) - 1) : 0;
		if (size > POOL_MAX)
			size = POOL_MAX;
		for (; size >= (32UL << 20) && !pool; size -= 16UL << 20)
			pool = pool_alloc(size);
		if (pool)
			size += 16UL << 20;   /* the loop went one step past it */
	}
	if (!leaves || !pool) {
		extern char *fake_heap_start, *fake_heap_end;

		host_log("gx: not enough memory for the guest (heap %lu MB at %p, %lu MB of it in use)\n",
			 (unsigned long)((fake_heap_end - fake_heap_start) >> 20), fake_heap_start,
			 (unsigned long)(mallinfo().uordblks >> 20));
		return NULL;
	}
	pool_pages = pool_free = size / GX_PAGE;
	pool_used = calloc(pool_pages, 1);
	if (!pool_used)
		return NULL;
	self = envGetOwnProcessHandle();
	{
		extern char *fake_heap_start, *fake_heap_end;
		struct mallinfo mi = mallinfo();

		host_log("gx: %lu MB for the guest, %lu MB for shared memory (heap %lu MB, "
			 "%lu MB of it in use; pool at %p, heap at %p)\n",
			 (unsigned long)(size >> 20), (unsigned long)(shared_budget >> 20),
			 (unsigned long)((fake_heap_end - fake_heap_start) >> 20),
			 (unsigned long)(mi.uordblks >> 20), pool, fake_heap_start);
	}
	return addr;
}
#endif

/*
 * The pool, in 2 MB blocks of its own: aligned to 2 MB, with 2 MB free on
 * either side. Mapping a page of it as code changes the page in the heap
 * too, and the kernel, to change a page of a 2 MB block of the heap, takes
 * the whole block away for a moment and puts it back cut up: whatever else
 * was in that block (the host's own data) was not there for whoever read it
 * then, and on the Switch 2 the process ended without a word. Never freed.
 */
static void *pool_alloc(size_t size)
{
	uint8_t *p = memalign(2UL << 20, size + (4UL << 20));

	return p ? p + (2UL << 20) : NULL;
}

static size_t page_of(void *addr) { return ((uint8_t *)addr - arena) / GX_PAGE; }

/* Finds free pool pages, n at most and in one piece. Large pieces come from
 * the top of the pool, at places that are multiples of their usual size, and
 * small ones from the bottom: memory that is given back in pieces of every
 * size otherwise leaves the pool, and with it the heap it is made of, cut
 * into thousands of runs the kernel keeps a record of each. */
#define POOL_LARGE 64   /* pages: the unit data is committed by (gmem.c) */

static size_t pool_take(size_t n, size_t *first)
{
	if (n >= POOL_LARGE && n <= pool_pages) {
		/* All of it in one run, the highest there is; in pieces as for
		 * small ones if the pool has no such run left. */
		for (size_t p = (pool_pages - n) & ~(size_t)(POOL_LARGE - 1);; p -= POOL_LARGE) {
			if (!pool_used[p] && !pool_used[p + n - 1] && !memchr(&pool_used[p], 1, n)) {
				memset(&pool_used[p], 1, n);
				pool_free -= n;
				*first = p;
				return n;
			}
			if (p < POOL_LARGE)
				break;
		}
	}
	/* A small piece: the lowest run that holds all of it. Taking whatever
	 * came first, a page here and three there, made one mapping of every
	 * crumb: a browser had 1300 of them after a while, two records each. */
	while (pool_hint < pool_pages && pool_used[pool_hint])
		pool_hint++;
	for (size_t p = pool_hint; p + n <= pool_pages;) {
		const uint8_t *used = memchr(&pool_used[p], 1, n);

		if (!used) {
			memset(&pool_used[p], 1, n);
			pool_free -= n;
			*first = p;
			return n;
		}
		/* On to the next free page after what is in the way. */
		p = used - pool_used + 1;
		while (p < pool_pages && pool_used[p])
			p++;
	}
	/* No such run: in pieces, lowest first. */
	for (size_t p = pool_hint; p < pool_pages; p++) {
		size_t run = 0;

		if (pool_used[p])
			continue;
		while (run < n && p + run < pool_pages && !pool_used[p + run])
			run++;
		memset(&pool_used[p], 1, run);
		pool_free -= run;
		*first = p;
		return run;
	}
	return 0;
}

static void pool_give(size_t first, size_t n)
{
	memset(&pool_used[first], 0, n);
	pool_free += n;
	if (first < pool_hint)
		pool_hint = first;
}

/* The pages from p on that share flags and are backed by consecutive pool
 * pages, n at most: what one call to the kernel can cover. */
static size_t run_of(size_t p, size_t n)
{
	size_t run = 1;

	while (run < n && flags_at(p + run) == flags_at(p) &&
	       src_at(p + run) == src_at(p) + run)
		run++;
	return run;
}

/* The kernel's records of this process, as last counted (report_kernel_use()).
 * Past about ten thousand, the kernel stops serving the process: it cannot
 * even be told so, the calls to the SD card being the first to fail. Refusing
 * memory before that at least ends in a message. */
static volatile unsigned long kernel_blocks;
#define KERNEL_BLOCKS_MAX 8500

/* All of a process's threads, if need be: 64 at most left the others running
 * while code was mapped anew, when the threads waiting at the gate (all the
 * processes' that left a syscall then) were counted first. */
#define PAUSED_MAX (GX_MAX_THREADS + GX_MAX_PROCS + 1)
static volatile int paused_most;

static int pause_flip = -1;
static int gx_pause_depth(void);

/*
 * A thread told to pause may still be on its core when svcSetThreadActivity()
 * returns; svcGetThreadContext3() fails while it is. Code was mapped anew
 * after a failure not looked at: the thread ran on in a JIT's code that was
 * away meanwhile, and the fault ended the whole program on the Switch 2 (any
 * page with JavaScript, within minutes). Asked again until it is off.
 */
static volatile unsigned long pauses_late, pauses_never;

static void wait_off_core(Handle h)
{
	ThreadContext ctx;

	for (int tries = 0; R_FAILED(svcGetThreadContext3(&ctx, h)); tries++) {
		if (!tries)
			__atomic_add_fetch(&pauses_late, 1, __ATOMIC_RELAXED);
		if (tries == 100000) {
			__atomic_add_fetch(&pauses_never, 1, __ATOMIC_RELAXED);
			return;
		}
		svcSleepThread(0);
	}
}

/*
 * The guest's threads, one after the other (NULL: none at i): the first
 * process's main thread, those of gx_tp_tab, and the other processes' main
 * threads, which are only in gx_stack_tab (they set their thread pointer
 * themselves). Without these last, a page's main thread was never paused, and
 * paused no one when it changed its code itself: another of its threads ran
 * it meanwhile, and the fault ended the whole program (WebAssembly compiled
 * by the threads beside: Bitwarden's page, each time).
 */
#define GUEST_THREADS (1 + GX_MAX_THREADS + GX_MAX_PROCS)

static struct gx_thread *guest_thread(int i)
{
	struct gx_thread *t;

	if (!i)
		return gx_main_thread;
	if (i <= GX_MAX_THREADS)
		t = gx_tp_tab[i - 1].guest_tp != ~0UL ? gx_tp_tab[i - 1].thread : NULL;
	else
		t = __atomic_load_n(&gx_stack_tab[i - 1 - GX_MAX_THREADS].thread, __ATOMIC_SEQ_CST);
	return t == gx_main_thread ? NULL : t;
}

/* The one running this, NULL for a thread that is not the guest's. */
static struct gx_thread *guest_thread_self(void)
{
	u64 me = host_thread_self();

	for (int i = 0; i < GUEST_THREADS; i++) {
		struct gx_thread *t = guest_thread(i);

		if (t && t->host_id == me)
			return t;
	}
	return NULL;
}

/* Whether h is in the n of paused: a thread may be in both tables (vfork). */
static int paused_already(const Handle *paused, int n, Handle h)
{
	while (n--)
		if (paused[n] == h)
			return 1;
	return 0;
}

static int pause_now(Handle *paused, int running_only)
{
	struct gx_thread *self = guest_thread_self();
	int n = 0;

	if (!self || !self->proc)
		return 0;
	for (int i = 0; i < GUEST_THREADS && n < PAUSED_MAX; i++) {
		struct gx_thread *t = guest_thread(i);
		ThreadContext ctx;

		if (!t || t == self || t->proc != self->proc || !t->host_id || t->hibernated)
			continue;
		/* Around every call on memory: only those running their own code
		 * (one in gx may hold the lock this call is about to take). Those
		 * waiting at the gate too: one that had just seen it open was taken
		 * for one still waiting when it closed again, and went in. */
		if (running_only && __atomic_load_n(&t->nr, __ATOMIC_SEQ_CST) >= 0)
			continue;
		if (paused_already(paused, n, (Handle)t->host_id))
			continue;
		if (R_FAILED(svcSetThreadActivity((Handle)t->host_id, ThreadActivity_Paused)))
			continue;
		/* Off its core for sure: the kernel gives a paused thread's
		 * registers only once it no longer runs. */
		(void)ctx;
		wait_off_core((Handle)t->host_id);
		paused[n++] = (Handle)t->host_id;
	}
	if (n > paused_most)
		paused_most = n;
	return n;
}

static int pause_siblings_at(Handle *paused, int level)
{
	if (pause_flip < 0)
		pause_flip = getenv("GX_PAUSE_FLIP") ? atoi(getenv("GX_PAUSE_FLIP")) : 0;
	if (pause_flip != level)
		return 0;
	return pause_now(paused, level == 2);
}

static void resume_siblings(Handle *paused, int n)
{
	while (n--)
		svcSetThreadActivity(paused[n], ThreadActivity_Runnable);
}

/*
 * membarrier() for code (MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE and the
 * others): every other thread of the caller's process taken off its core and
 * let go again. A thread the kernel puts back on a core comes back by an
 * exception return, which makes it see code written since by any core, as
 * Linux's interrupt to each core does. The kernel of gx (LKL) answered yes
 * without touching the console's cores: a WebAssembly worker then ran code
 * another thread had just written, as it was before, and the whole program
 * ended.
 */
void host_sync_cores(void)
{
	struct gx_thread *self = guest_thread_self();
	Handle paused[PAUSED_MAX];
	int n = 0;

	__asm__ volatile("dsb ish" ::: "memory");
	if (!self || !self->proc)
		return;
	/* Not while code is mapped anew (code_pause(), under mem_lock): this
	 * let go threads that had been paused for that, which then ran a JIT's
	 * code while it was away, and the fault ended the whole program
	 * (SpiderMonkey's baseline interpreter, Reddit's page). */
	mutexLock(&mem_lock);
	for (int i = 0; i < GUEST_THREADS && n < PAUSED_MAX; i++) {
		struct gx_thread *t = guest_thread(i);
		ThreadContext ctx;

		if (!t || t == self || t->proc != self->proc || !t->host_id || t->hibernated)
			continue;
		if (paused_already(paused, n, (Handle)t->host_id))
			continue;
		if (R_FAILED(svcSetThreadActivity((Handle)t->host_id, ThreadActivity_Paused)))
			continue;
		(void)ctx;
		wait_off_core((Handle)t->host_id);   /* off its core for sure */
		paused[n++] = (Handle)t->host_id;
	}
	resume_siblings(paused, n);
	mutexUnlock(&mem_lock);
}

#if !defined(GX_STOCK_MEMORY) || defined(GX_RO_MEMORY)
#ifdef GX_RO_MEMORY
/* With kaiHEN's process memory commands: the Switch 1's way for what is out
 * of the alias region (the images, and data the reservations of gigabytes put
 * there), called by the Switch 2's host_commit() and others below. */
#define host_commit ro_commit
#define host_protect ro_protect
#define host_decommit ro_decommit
int ro_commit(void *addr, size_t len, int prot);
int ro_protect(void *addr, size_t len, int prot);
int ro_decommit(void *addr, size_t len);
#endif
static int unmap_pages(size_t p, size_t n)
{
	while (n) {
		size_t run;
		Result rc;

		if (!(flags_at(p) & PG_MAPPED)) {
			p++;
			n--;
			continue;
		}
		run = run_of(p, n);
		rc = code_unmap((u64)(arena + p * GX_PAGE),
					       (u64)(pool + (u64)src_at(p) * GX_PAGE),
					       run * GX_PAGE);
		if (R_FAILED(rc)) {
			host_log("gx: unmap of %p failed (%#x)\n", arena + p * GX_PAGE, rc);
			return -1;
		}
		pool_give(src_at(p), run);
		set_flags(p, run, 0);
		p += run;
		n -= run;
	}
	return 0;
}

static int set_protection(size_t p, size_t n, int prot)
{
	int write = prot & GX_PROT_WRITE, exec = prot & GX_PROT_EXEC;
	u32 perm = write ? Perm_Rw : exec ? Perm_Rx : (prot & GX_PROT_READ) ? Perm_R : Perm_None;
	uint8_t code = write ? P_RW : exec ? P_RX : (prot & GX_PROT_READ) ? P_R : P_NONE;

	if (write && exec)
		return -1;
	while (n) {
		size_t run = run_of(p, n);
		u64 addr = (u64)(arena + p * GX_PAGE), len = run * GX_PAGE;
		u64 src = (u64)(pool + (u64)src_at(p) * GX_PAGE);
		Result rc;

		if (!(flags_at(p) & PG_MAPPED))
			return -1;
		if ((flags_at(p) & PG_PERM) == code) {
			rc = 0;
		} else if (!(flags_at(p) & PG_DATA)) {
			rc = code_permission(addr, len, perm);
			if (R_SUCCEEDED(rc))
				set_flags(p, run, PG_MAPPED | (write ? PG_DATA : 0) | code);
		} else if (!exec) {
			rc = svcSetMemoryPermission((void *)addr, len, perm);
			if (R_SUCCEEDED(rc))
				set_flags(p, run, PG_MAPPED | PG_DATA | code);
		} else {
			/* Data to code: only a fresh mapping is code again. What
			 * was just written there (a compiler's code) goes to
			 * memory first, out of the data cache, whatever the
			 * kernel does to the caches when it maps the pages again;
			 * and the instruction cache forgets the range after. A
			 * page of code just compiled was once run as if it held
			 * zeroes (an undefined instruction, in a page that was
			 * mapped and executable). */
			if (exec)
				armDCacheFlush((void *)addr, len);
			{
				/* GX_LOG_FLIPS: each of these, whose pages are
				 * missing for a moment (a trial). */
				static int log_flips = -1;
				static unsigned flips;

				if (log_flips < 0)
					log_flips = getenv("GX_LOG_FLIPS") != NULL;
				flips++;
				if (log_flips)
					host_log("gx: flip %u: %#lx+%#lx to code\n", flips, (unsigned long)addr,
						 (unsigned long)len);
			}
			rc = code_unmap(addr, src, len);
			if (R_SUCCEEDED(rc))
				rc = code_map(addr, src, len);
			if (R_SUCCEEDED(rc)) {
				set_flags(p, run, PG_MAPPED | P_FRESH);
				rc = code_permission(addr, len, perm);
			}
			if (R_SUCCEEDED(rc)) {
				set_flags(p, run, PG_MAPPED | code);
				if (exec)
					armICacheInvalidate((void *)addr, len);
			}
		}
		if (R_FAILED(rc)) {
			host_log("gx: protection %d of %p+%#lx failed (%#x)\n", prot,
				 (void *)addr, (unsigned long)len, rc);
			return -1;
		}
		p += run;
		n -= run;
	}
	return 0;
}

/*
 * Anonymous memory a guest makes code of and back while it runs (a JIT's:
 * written, run, written again; gx_commit_anon) is placed so that the kernel
 * can never make one larger entry of it. Pages consecutive in memory and in
 * addresses, with one protection, are what it makes one entry of (16 pages
 * or 2 MB, where the address and the memory are aligned alike); the
 * protection of one page changed after, it takes that entry away for a
 * moment to cut it up again, as the processor wants, and another thread
 * running code anywhere in it faults then. On the Switch 2 no fault reaches
 * gx: the browser died, an extension compiling its lists while a worker
 * compiled too. Pool pages whose distance to the addresses is one page off
 * a multiple of 16 never line up so: as many mappings as before, none of
 * them mergeable. A trial (GX_SKEW): it did not stop that death, which a
 * JIT in the process itself was the cause of (launcher: FIREFOX_COMMAND).
 */
static size_t pool_take_skewed(size_t n, size_t page, size_t *first)
{
	/* The pool page whose distance to the address page is 1 mod 16. */
	size_t want = ((u64)arena / GX_PAGE + page - (u64)pool / GX_PAGE + 1) & 15;
	size_t p = pool_hint + ((want - pool_hint) & 15);

	for (; p + n <= pool_pages; p += 16)
		if (!pool_used[p] && !memchr(&pool_used[p], 1, n)) {
			memset(&pool_used[p], 1, n);
			pool_free -= n;
			*first = p;
			return n;
		}
	return 0;
}

int host_commit(void *addr, size_t len, int prot)
{
	size_t first = page_of(addr), n = len / GX_PAGE, done = 0;
	int ret = 0;

	if (kernel_blocks > KERNEL_BLOCKS_MAX) {
		static int said;

		if (!said++)
			host_log("gx: the kernel is short of memory records (%lu): no more memory "
				 "for the guest\n", kernel_blocks);
		return -1;
	}
	mutexLock(&mem_lock);
	if (n > pool_free) {
		ran_out = 1;
		host_log("gx: out of guest memory (%lu KB asked, %lu KB left)\n",
			 (unsigned long)(len >> 10), (unsigned long)(pool_free * 4));
		ret = -1;
	}
	while (!ret && done < n) {
		size_t src = 0, run = 0;
		Result rc;
		static int skew = -1;

		if (skew < 0)
			skew = getenv("GX_SKEW") != NULL;
		{
			static int seen;

			static u64 t0;

			if (!t0)
				t0 = host_now_ns();
			if (getenv("GX_LOG_FLIPS") && host_now_ns() - t0 > 15000000000ULL && seen < 300 && ++seen)
				host_log("gx: pool commit %p+%#lx prot %d anon %d\n", addr, (unsigned long)len, prot,
					 gx_commit_anon);
		}
		if (gx_commit_anon && skew) {
			static unsigned skewed;

			run = pool_take_skewed(n - done, first + done, &src);
			if (!run) {
				static int said;

				if (said < 5 && ++said)
					host_log("gx: no skewed place for %lu pages\n", (unsigned long)(n - done));
			}
			if (run && (++skewed == 1 || !(skewed & 63)))
				host_log("gx: %u commits of anonymous code memory placed off the kernel's large entries (%p, %lu KB)\n",
					 skewed, addr, (unsigned long)(len >> 10));
		}
		if (!run)
			run = pool_take(n - done, &src);

		/* The pool is ordinary memory until it is mapped: zero it here. */
		memset(pool + src * GX_PAGE, 0, run * GX_PAGE);
		rc = code_map((u64)addr + done * GX_PAGE,
					     (u64)(pool + src * GX_PAGE), run * GX_PAGE);
		if (R_FAILED(rc)) {
			MemoryInfo si = { 0 }, di = { 0 };
			u32 pi;

			/* What the kernel says of both ends: their state is what it
			 * refuses (0xd401). */
			svcQueryMemory(&si, &pi, (u64)(pool + src * GX_PAGE));
			svcQueryMemory(&di, &pi, (u64)addr + done * GX_PAGE);
			host_log("gx: map of %p failed (%#x): %lu KB from pool page %lu of %lu; source type %#x "
				 "attr %#x perm %#x %#lx+%#lx, destination type %#x %#lx+%#lx\n",
				 (uint8_t *)addr + done * GX_PAGE, rc, (unsigned long)(run * 4),
				 (unsigned long)src, (unsigned long)pool_pages, si.type, si.attr, si.perm,
				 (unsigned long)si.addr, (unsigned long)si.size, di.type,
				 (unsigned long)di.addr, (unsigned long)di.size);
			{
				/* What is in the way at the destination, the kernel's
				 * own: said, and a hole for the guest from now on. */
				u64 d = (u64)addr + done * GX_PAGE, dend = d + run * GX_PAGE;
				int said = 0;

				while (d < dend) {
					MemoryInfo bi = { 0 };
					u32 bp;
					u64 to;

					if (R_FAILED(svcQueryMemory(&bi, &bp, d)) || !bi.size)
						break;
					to = bi.addr + bi.size < dend ? bi.addr + bi.size : dend;
					if (bi.type != MemType_Unmapped) {
						if (said++ < 4)
							host_log("gx:   in the way: type %#x attr %#x perm %#x at %#lx+%#lx\n",
								 bi.type, bi.attr, bi.perm, (unsigned long)bi.addr,
								 (unsigned long)bi.size);
						gmem_mark_hole(d, to - d);
					}
					d = to;
				}
			}
			/* Pages of the pool the kernel will not map (an attribute
			 * left on them: memset() could write them, so they are
			 * there) are set aside for good, and others taken: a browser
			 * died of it, unable to make a thread. Not if the fault is
			 * the destination's. */
			static int set_aside;

			if ((si.type != MemType_Heap || si.attr || si.perm != Perm_Rw) && set_aside < 64) {
				set_aside++;
				host_log("gx: %lu KB of the pool set aside\n", (unsigned long)(run * 4));
				continue;
			}
			/* The first page was as it should be, but not all of the
			 * run: a piece of it with an attribute (the GPU's memory is
			 * made of the same heap, and its pieces have one). The
			 * kernel's blocks over the run, one by one: what is not
			 * plain heap is set aside for good, the rest goes back to
			 * the pool, and the run is taken again elsewhere. Without
			 * this the memory was refused and the browser ended, a
			 * page or two of the pool spoiling a run of 165 MB. */
			if (set_aside < 4096) {
				u64 at = (u64)(pool + src * GX_PAGE), end = at + run * GX_PAGE;
				size_t bad = 0;

				while (at < end) {
					MemoryInfo bi = { 0 };
					u32 bp;
					u64 to;

					if (R_FAILED(svcQueryMemory(&bi, &bp, at)) || !bi.size)
						break;
					to = bi.addr + bi.size < end ? bi.addr + bi.size : end;
					if (bi.type != MemType_Heap || bi.attr || bi.perm != Perm_Rw)
						bad += (to - at) / GX_PAGE;   /* stays taken */
					else
						pool_give((at - (u64)pool) / GX_PAGE, (to - at) / GX_PAGE);
					at = to;
				}
				if (at >= end && bad) {
					set_aside++;
					host_log("gx: %lu KB of the pool set aside, of a run of %lu KB\n",
						 (unsigned long)(bad * 4), (unsigned long)(run * 4));
					continue;
				}
				/* Nothing to see: as before, the run back and refused.
				 * What was given back already stays given. */
				if (at < end)
					pool_give((at - (u64)pool) / GX_PAGE, (end - at) / GX_PAGE);
				ret = -1;
				break;
			}
			pool_give(src, run);
			ret = -1;
			break;
		}
		for (size_t i = 0; i < run; i++) {
			set_page(first + done + i, src + i, PG_MAPPED | P_FRESH);
		}
		/* Two more records for the kernel, until they are next counted:
		 * the guard at the top looks at this number. */
		kernel_blocks += 2;
		done += run;
	}
	if (!ret)
		ret = set_protection(first, n, prot);
	if (ret)
		unmap_pages(first, done);
	mutexUnlock(&mem_lock);
	return ret;
}

/*
 * The other threads of the process that changes the protection of code,
 * paused meanwhile (GX_PAUSE_FLIP). Code made writable and then code again is
 * mapped again (set_protection()), and the kernel, to change one page, may
 * take away for a moment more than that page: a thread running code next to
 * it faulted then, and on the Switch 2 the whole program ended. A WebAssembly
 * loop in a worker, its page's neighbours made code again by the page's own
 * thread, ended Firefox within a minute.
 */

int host_protect(void *addr, size_t len, int prot)
{
	int ret, n;
	Handle paused[PAUSED_MAX];

	mutexLock(&mem_lock);
	n = pause_siblings_at(paused, 1);
	ret = set_protection(page_of(addr), len / GX_PAGE, prot);
	resume_siblings(paused, n);
	mutexUnlock(&mem_lock);
	{
		static unsigned count;

		if (n && !count++)
			host_log("gx: the other threads of a process paused while its code changes (GX_PAUSE_FLIP)\n");
	}
	return ret;
}

/* Short: less than a quarter of the pool left. A browser's pages come and go
 * by hundreds of megabytes (a game of a page, then another site in the same
 * tab, ran out of the 1.6 GB). */
/* For gmem.c: len bytes of the root's disk at off, without the kernel (a
 * page of a program is read this way wherever a thread first touches it);
 * -1 when it cannot be had so. With no length: whether it can. */
#ifndef GX_STOCK_MEMORY
static int image_direct_read(uint64_t off, void *buf, size_t len);

int host_image_read(uint64_t off, void *buf, size_t len)
{
	return image_direct_read(off, buf, len);
}

int host_memory_low(void)
{
	return pool_free < pool_pages / 4;
}
#endif

int host_decommit(void *addr, size_t len)
{
	int ret;

	mutexLock(&mem_lock);
	ret = unmap_pages(page_of(addr), len / GX_PAGE);
	mutexUnlock(&mem_lock);
	return ret;
}
#ifdef GX_RO_MEMORY
#undef host_commit
#undef host_protect
#undef host_decommit
#endif
#endif

#ifdef GX_STOCK_MEMORY
/* The root's disk is not read past the kernel on the Switch 2: files are
 * read whole when they are mapped (gmem.c, lazy_read()). */
int host_image_read(uint64_t off, void *buf, size_t len)
{
	(void)off;
	(void)buf;
	(void)len;
	return -1;
}

/* ---------- the Switch 2's guest memory ----------
 *
 * With kaiHEN as it is, without the code mapping syscalls (see above), from
 * what a game's process may do:
 * - Data (the guest's anonymous memory: nearly all of it) is in the alias
 *   region, 128 GB: svcMapPhysicalMemory puts fresh memory at an address of
 *   ours, read and write, and svcSetMemoryPermission makes it read-only or
 *   inaccessible. The memory is what the process has not claimed: the heap
 *   is made small for it (__libnx_initheap()).
 * - Images (the files mapped with their code: programs and libraries, whose
 *   code and data must be next to each other) are in part of the stack
 *   region, 2 GB, its rest left to the threads' stacks, out of a pool of the
 *   heap: their data by svcMapMemory (read and write; that memory takes no
 *   other protection, and is left writable when made read-only), their code
 *   by RO's MapJitCode (read and execute). Data becomes code by being
 *   unmapped and mapped as code from the same pages of the pool, which keep
 *   what was written.
 * Code anywhere else, and memory that is writable and executable by turns,
 * cannot be: V8 runs without its compilers (--jitless, JS_FLAGS).
 */
#define IMAGE_WINDOW (1792UL << 20)   /* of the stack region, at most */
/* Of it, for the threads' stacks: 2 MB each, and YouTube has 142 threads at
 * once. With 384 kept (3 Dec), threads could not be made (0xdc01) and the
 * system ended everything. With 640, the images' window is 1406 MB, and a
 * second page's process (a private window) finds 388 MB of the 520 it is
 * given: not started, and the window waits for ever. */
#define STACKS_LEFT (640UL << 20)
#define IMAGE_POOL (1536UL << 20)     /* of the heap, behind the images */
#define PHYSICAL_LOW (768UL << 20)    /* memory left that is short */

static u64 alias_lo, alias_hi, image_lo, image_hi;

/* The kernel's memory for this process (its page tables...): 16 MB with Fall
 * Guys, 64 with Mario Kart World. A fourth process of Firefox through the
 * first ended everything (3 Dec): logged as it goes. */
void host_system_resource_log(const char *when)
{
	u64 res = 0, res_used = 0;

	svcGetInfo(&res, InfoType_SystemResourceSizeTotal, CUR_PROCESS_HANDLE, 0);
	svcGetInfo(&res_used, InfoType_SystemResourceSizeUsed, CUR_PROCESS_HANDLE, 0);
	host_log("gx: system resource (%s): %lu KB used of %lu\n", when, (unsigned long)(res_used >> 10),
		 (unsigned long)(res >> 10));
}
static int physical_dirty;   /* fresh memory came with something in it */

static int in_alias(u64 addr, u64 len)
{
	return addr >= alias_lo && addr < alias_hi && len <= alias_hi - addr;
}

static u64 arena_addr(size_t p) { return (u64)(arena + p * GX_PAGE); }
static u64 pool_addr(size_t src) { return (u64)(pool + (u64)src * GX_PAGE); }

static u32 kernel_perm(int prot)
{
	return (prot & GX_PROT_WRITE) ? Perm_Rw : (prot & GX_PROT_READ) ? Perm_R : Perm_None;
}

/* What RO mapped as code for us: it unmaps a mapping only whole. RO has 3584
 * of them for a client since kaiHEN 20261201 (512 before): some are left. */
#define MAX_JIT 3500
static struct {
	size_t p, n, src;
} jit[MAX_JIT];
static int jit_count, jit_peak;
static long jit_pages, jit_pages_peak;   /* of JITs' places, committed */
static u64 jit_lowest = ~0ULL, jit_highest;   /* of the last one's addresses: how full it got */
/*
 * The last of them are for code a JIT is changing. A page of its code made
 * writable can take one more mapping, and refused, SpiderMonkey ends the whole
 * browser (MOZ_CRASH, ExecutableAllocator::reprotectPool: seen as a tab with a
 * video closed). A library refused instead only ends the process loading it:
 * a tab that says it crashed.
 */
#define JIT_KEPT 512

static int jit_room_for(u64 addr)
{
	static int said;

	if (jit_count < MAX_JIT - JIT_KEPT || gx_in_jit_area(addr))
		return 1;
	if (!said++)
		host_log("gx: RO's mappings of code are nearly all taken: no more libraries\n");
	return 0;
}

static Result jit_map_one(size_t p, size_t n, size_t src)
{
	Result rc;

	if (jit_count >= MAX_JIT) {
		static int said;

		if (!said++) {
			int page = 0, small = 0;

			for (int i = 0; i < jit_count; i++) {
				page += jit[i].n == 1;
				small += jit[i].n > 1 && jit[i].n <= 16;
			}
			host_log("gx: RO's %d mappings of code are all taken: %d of one page, %d of up to 64 KB\n",
				 jit_count, page, small);
		}
		return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
	}
	rc = ro_call3(RO_MAP_JIT_CODE, arena_addr(p), pool_addr(src), n * GX_PAGE);
	if (R_SUCCEEDED(rc)) {
		jit[jit_count].p = p;
		jit[jit_count].n = n;
		jit[jit_count].src = src;
		if (++jit_count > jit_peak)
			jit_peak = jit_count;
		armICacheInvalidate((void *)arena_addr(p), n * GX_PAGE);
	} else {
		static int said;

		if (said < 8 && ++said)
			host_log("gx: RO refused a mapping of code (%#x): %lu pages, with %d mappings\n", rc,
				 (unsigned long)n, jit_count);
	}
	return rc;
}

/*
 * A page of code made writable cuts its mapping in three, and RO keeps 512 of
 * them for all the processes: a JIT writing page after page took them all
 * within seconds of a second process starting. So a mapping made next to
 * others of the same process, in addresses and in the pool, is made one with
 * them. Those are away for a moment: the process's threads running its code
 * wait meanwhile (a fault ends everything on the Switch 2).
 */
#define JIT_MERGE_FROM 64
#define JIT_CHUNKS_FROM 1500
/* Trials (gx-extra.txt): GX_JIT_CHUNKS_FROM=n, the number of mappings from
 * which a JIT's pages are made one with their neighbours; GX_JIT_RUNS=1, a
 * run of pages turned to code mapped as one (not page by page) below it. */
static int jit_chunks_from = -1, jit_runs = -1;

/* Under mem_lock. In this order: a thread leaving a syscall says it runs
 * (nr = -1), then looks at the gate; so it is either paused here or waits. */
/* Pauses may be within one another (image_protect() around jit_map()): only
 * the outermost pauses and lets go. Under mem_lock. */
static int code_pause_depth;

static int gx_pause_depth(void) { return code_pause_depth; }

static int code_pause(Handle *paused)
{
	if (code_pause_depth++)
		return 0;
	__atomic_store_n(&gx_code_gate, 1, __ATOMIC_SEQ_CST);
	/* The gate closed before any thread's state is read: on arm64 a load
	 * after a store-release may be done before it. Without this, a thread
	 * leaving a syscall was read as still in it (not paused) while it found
	 * the gate open, and ran a JIT's code that was away: the fault ended
	 * the whole program (pages with much JavaScript, within a minute). */
	__sync_synchronize();
	{
		u64 t0 = armGetSystemTick();
		int n = pause_now(paused, 1);

		pause_calls++;
		pause_threads += n;
		pause_ns += armTicksToNs(armGetSystemTick() - t0);
		return n;
	}
}

void host_jit_report(void)
{
	static u64 c, n, pc, pt, pn;

	host_log("gx: RO in 10 s: %lu calls, %lu ms; code pauses %lu, %lu threads, %lu ms\n",
		 (unsigned long)(ro_calls - c), (unsigned long)((ro_ns - n) / 1000000),
		 (unsigned long)(pause_calls - pc), (unsigned long)(pause_threads - pt),
		 (unsigned long)((pause_ns - pn) / 1000000));
	c = ro_calls; n = ro_ns; pc = pause_calls; pt = pause_threads; pn = pause_ns;
}

static void code_resume(Handle *paused, int n)
{
	if (--code_pause_depth)
		return;
	resume_siblings(paused, n);
	__atomic_store_n(&gx_code_gate, 0, __ATOMIC_SEQ_CST);
}

static Result jit_unmap(size_t p, size_t n);

static Result jit_map(size_t p, size_t n, size_t src)
{
	Handle paused[PAUSED_MAX];
	int l = -1, r = -1, np, jit_code = gx_in_jit_area(arena_addr(p));
	size_t up = p, un = n, us = src, lp = 0, ln = 0, ls = 0, rp = 0, rn = 0, rs = 0;
	Result rc;

	if (jit_count < JIT_MERGE_FROM)
		return jit_map_one(p, n, src);
	if (jit_chunks_from < 0) {
		const char *e = getenv("GX_JIT_CHUNKS_FROM");

		jit_chunks_from = e ? atoi(e) : JIT_CHUNKS_FROM;
		jit_runs = getenv("GX_JIT_RUNS") != NULL;
		host_log("gx: JIT mappings made one with their neighbours from %d; runs %s\n", jit_chunks_from,
			 jit_runs ? "as one" : "page by page");
	}
	/*
	 * A JIT's code a page at a time, and never made one with what is next
	 * to it: a page written again then takes away no other page of code.
	 * Only small pieces (a WebAssembly module has thousands of pages), and
	 * while there are mappings and kernel records to spare.
	 */
	if (jit_code && jit_count < jit_chunks_from) {
		size_t done = 0;

		if (n > 16 || jit_runs)
			return jit_map_one(p, n, src);
		for (rc = 0; done < n; done++)
			if (R_FAILED(rc = jit_map_one(p + done, 1, src + done)))
				break;
		if (R_FAILED(rc) && done)
			jit_unmap(p, done);
		return rc;
	}
	for (int i = 0; i < jit_count; i++) {
		if (jit[i].p + jit[i].n == p && jit[i].src + jit[i].n == src &&
		    gmem_same_owner(arena_addr(jit[i].p), arena_addr(p)))
			l = i;
		if (p + n == jit[i].p && src + n == jit[i].src &&
		    gmem_same_owner(arena_addr(jit[i].p), arena_addr(p)))
			r = i;
	}
	/* Each mapping is two or three of the kernel's records, of which there
	 * are some ten thousand: with many, the pages of one 64 KB (what
	 * SpiderMonkey takes at a time) are made one again, and no more. */
	if (jit_code) {
		u64 chunk = arena_addr(p) >> 16;

		if (l >= 0 && (arena_addr(jit[l].p) >> 16 != chunk || arena_addr(p + n - 1) >> 16 != chunk))
			l = -1;
		if (r >= 0 && arena_addr(jit[r].p + jit[r].n - 1) >> 16 != chunk)
			r = -1;
	}
	if (l < 0 && r < 0)
		return jit_map_one(p, n, src);
	np = code_pause(paused);
	if (l >= 0) {
		lp = jit[l].p;
		ln = jit[l].n;
		ls = jit[l].src;
		rc = ro_call3(RO_UNMAP_JIT_CODE, arena_addr(lp), pool_addr(ls), ln * GX_PAGE);
		if (R_FAILED(rc)) {
			code_resume(paused, np);
			return jit_map_one(p, n, src);
		}
		up = lp;
		un += ln;
		us = ls;
	}
	if (r >= 0) {
		rp = jit[r].p;
		rn = jit[r].n;
		rs = jit[r].src;
		rc = ro_call3(RO_UNMAP_JIT_CODE, arena_addr(rp), pool_addr(rs), rn * GX_PAGE);
		if (R_FAILED(rc)) {
			r = -1;
			rn = 0;
		} else {
			un += rn;
		}
	}
	/* Out of the table, the higher index first: the last entry moves down. */
	if (l > r) {
		jit[l] = jit[--jit_count];
		if (r >= 0)
			jit[r] = jit[--jit_count];
	} else {
		if (r >= 0)
			jit[r] = jit[--jit_count];
		if (l >= 0)
			jit[l] = jit[--jit_count];
	}
	rc = jit_map_one(up, un, us);
	if (R_FAILED(rc)) {
		/* As they were; the new part is the caller's to report. */
		if (l >= 0)
			jit_map_one(lp, ln, ls);
		if (r >= 0)
			jit_map_one(rp, rn, rs);
	}
	code_resume(paused, np);
	return rc;
}

/* Unmaps the code of [p, p + n): the mappings that touch it, and what of them
 * is outside is mapped again. */
static Result jit_unmap(size_t p, size_t n)
{
	for (int i = 0; i < jit_count;) {
		size_t ep = jit[i].p, en = jit[i].n, es = jit[i].src;
		Handle paused[PAUSED_MAX];
		int np = 0, away = 0;
		Result rc;

		if (ep + en <= p || p + n <= ep) {
			i++;
			continue;
		}
		/* What stays is away for a moment too. */
		if (ep < p || ep + en > p + n) {
			away = 1;
			np = code_pause(paused);
		}
		rc = ro_call3(RO_UNMAP_JIT_CODE, arena_addr(ep), pool_addr(es), en * GX_PAGE);
		if (R_FAILED(rc)) {
			if (away)
				code_resume(paused, np);
			return rc;
		}
		jit[i] = jit[--jit_count];
		if (ep < p && R_FAILED(rc = jit_map_one(ep, p - ep, es))) {
			if (away)
				code_resume(paused, np);
			return rc;
		}
		if (ep + en > p + n && R_FAILED(rc = jit_map_one(p + n, ep + en - (p + n), es + (p + n - ep)))) {
			if (away)
				code_resume(paused, np);
			return rc;
		}
		if (away)
			code_resume(paused, np);
	}
	return 0;
}

/* ... the images: in the stack region, from the pool. */
static int image_unmap(size_t p, size_t n)
{
	while (n) {
		size_t run;
		Result rc;

		if (!(flags_at(p) & PG_MAPPED)) {
			p++;
			n--;
			continue;
		}
		run = run_of(p, n);
		rc = (flags_at(p) & PG_DATA) ? svcUnmapMemory((void *)arena_addr(p), (void *)pool_addr(src_at(p)),
							      run * GX_PAGE)
					     : jit_unmap(p, run);
		if (R_FAILED(rc)) {
			host_log("gx: unmap of %p failed (%#x)\n", (void *)arena_addr(p), rc);
			return -1;
		}
		if (gx_in_jit_area(arena_addr(p)))
			jit_pages -= run;
		pool_give(src_at(p), run);
		set_flags(p, run, 0);
		p += run;
		n -= run;
	}
	return 0;
}

/* GX_JIT_LOG: each change of a JIT's code between written and run, said. */
static int jit_log = -1;

static int image_protect_inner(size_t p, size_t n, int prot);

/*
 * A JIT's page turned from code to data or back is away for a moment (its
 * mapping of code gone, the data one not there yet, or the other way): on
 * Linux mprotect never leaves it so, and another thread of the process read
 * it then (SpiderMonkey's GC, its code's pointers) or ran its neighbours: the
 * fault ended the whole program. The process's running threads wait
 * meanwhile, whatever the change.
 */
static int image_protect(size_t p, size_t n, int prot)
{
	Handle paused[PAUSED_MAX];
	int np = 0, ret, jit_page = gx_in_jit_area(arena_addr(p));

	if (jit_page)
		np = code_pause(paused);
	ret = image_protect_inner(p, n, prot);
	if (jit_page)
		code_resume(paused, np);
	return ret;
}

static int image_protect_inner(size_t p, size_t n, int prot)
{
	int exec = prot & GX_PROT_EXEC;

	if (jit_log < 0)
		jit_log = getenv("GX_JIT_LOG") != NULL;
	if (jit_log && gx_in_jit_area(arena_addr(p)))
		host_log("gx: jit %s %#lx +%lu pages, %d mappings\n", exec ? "rx" : "rw",
			 (unsigned long)arena_addr(p), (unsigned long)n, jit_count);

	if (exec && (prot & GX_PROT_WRITE))
		return -1;
	while (n) {
		size_t run;
		u64 addr = arena_addr(p), len;
		Result rc = 0;

		if (!(flags_at(p) & PG_MAPPED))
			return -1;
		run = run_of(p, n);
		len = run * GX_PAGE;
		if (exec && (flags_at(p) & PG_DATA)) {
			/* Data to code: what was written goes to memory first. */
			if (!jit_room_for(addr))
				return -1;
			armDCacheFlush((void *)addr, len);
			rc = svcUnmapMemory((void *)addr, (void *)pool_addr(src_at(p)), len);
			if (R_SUCCEEDED(rc))
				rc = jit_map(p, run, src_at(p));
			if (R_SUCCEEDED(rc))
				set_flags(p, run, PG_MAPPED | P_RX);
			/* A JIT's code, written by this thread and about to be run
			 * by another, on another core: that core must take it up,
			 * which only leaving and coming back to it makes sure of
			 * (what Linux's mprotect and membarrier do with an
			 * interrupt to each core). A new profile, all of its
			 * scripts compiled at the start, ended the browser. */
			static int no_sync = -1;

			if (no_sync < 0)
				no_sync = getenv("GX_NO_CORE_SYNC") != NULL;
			if (R_SUCCEEDED(rc) && !no_sync && gx_in_jit_area(addr)) {
				Handle paused[PAUSED_MAX];
				int np = code_pause(paused);

				code_resume(paused, np);
			}
		} else if (!exec && !(flags_at(p) & PG_DATA)) {
			/* Code to data. */
			rc = jit_unmap(p, run);
			if (R_SUCCEEDED(rc))
				rc = svcMapMemory((void *)addr, (void *)pool_addr(src_at(p)), len);
			if (R_SUCCEEDED(rc))
				set_flags(p, run, PG_MAPPED | PG_DATA | P_RW);
		}
		/* Otherwise as it is: data read and write, code read and execute. */
		if (R_FAILED(rc)) {
			host_log("gx: protection %d of %p+%#lx failed (%#x)\n", prot, (void *)addr,
				 (unsigned long)len, rc);
			return -1;
		}
		p += run;
		n -= run;
	}
	return 0;
}

/* n pool pages whose distance to the address page is 1 mod 16 pages (as
 * pool_take_skewed() of the other builds): never aligned alike. */
static size_t pool_take_off16(size_t n, size_t page, size_t *first)
{
	size_t want = ((u64)arena / GX_PAGE + page - (u64)pool / GX_PAGE + 1) & 15;
	size_t p = pool_hint + ((want - pool_hint) & 15);

	for (; p + n <= pool_pages; p += 16)
		if (!pool_used[p] && !memchr(&pool_used[p], 1, n)) {
			memset(&pool_used[p], 1, n);
			pool_free -= n;
			*first = p;
			return n;
		}
	return 0;
}

static int image_commit(void *addr, size_t len, int prot)
{
	size_t first = page_of(addr), n = len / GX_PAGE, done = 0;
	int exec = prot & GX_PROT_EXEC;

	if (n > pool_free) {
		ran_out = 1;
		host_log("gx: out of memory for programs and libraries (%lu KB asked, %lu KB left)\n",
			 (unsigned long)(len >> 10), (unsigned long)(pool_free * 4));
		return -1;
	}
	if (exec && (prot & GX_PROT_WRITE))
		return -1;
	if (exec && !jit_room_for((u64)addr))
		return -1;
	while (done < n) {
		size_t src = 0, run = 0;
		Result rc;

		/*
		 * A JIT's code (SpiderMonkey's, which turns pages from code to
		 * written and back all the time): its memory one page off the
		 * alignment of its addresses, modulo 16 pages (pool_take_off16()),
		 * so that the kernel never makes one entry of 64 KB or 2 MB of it.
		 * It did, once 16 pages in a row were code; one of them written
		 * again, the kernel took the whole entry away for a moment, and
		 * the thread running code in the next page faulted: the whole
		 * program ended, each time the code went past its first 2 MB (a
		 * page with much JavaScript, within a minute). Right after the
		 * memory of the page before when it can be, as one mapping of RO
		 * with it then (jit_map(): 512 at most).
		 */
		if (gx_in_jit_area((u64)addr + done * GX_PAGE)) {
			size_t p = first + done, k = n - done;

			if (p > 0 && (flags_at(p - 1) & PG_MAPPED)) {
				size_t s = src_at(p - 1) + 1;

				if (s + k <= pool_pages &&
				    ((((u64)pool / GX_PAGE + s) - ((u64)arena / GX_PAGE + p)) & 15) == 1 &&
				    !memchr(&pool_used[s], 1, k)) {
					memset(&pool_used[s], 1, k);
					pool_free -= k;
					src = s;
					run = k;
				}
			}
			if (!run)
				run = pool_take_off16(k, p, &src);
			if (!run) {
				static int said;

				if (!said++)
					host_log("gx: a JIT's code without memory off its alignment: as it comes\n");
			}
		}
		if (!run)
			run = pool_take(n - done, &src);
		if (!run)
			break;
		/* The pool is ordinary memory until it is mapped: zero it here. */
		memset(pool + src * GX_PAGE, 0, run * GX_PAGE);
		if (exec) {
			armDCacheFlush(pool + src * GX_PAGE, run * GX_PAGE);
			rc = jit_map(first + done, run, src);
		} else {
			rc = svcMapMemory((uint8_t *)addr + done * GX_PAGE, pool + src * GX_PAGE, run * GX_PAGE);
		}
		if (R_FAILED(rc)) {
			host_log("gx: map of %p failed (%#x): %lu KB as %s\n", (uint8_t *)addr + done * GX_PAGE, rc,
				 (unsigned long)(run * 4), exec ? "code" : "data");
			pool_give(src, run);
			break;
		}
		for (size_t i = 0; i < run; i++)
			set_page(first + done + i, src + i, PG_MAPPED | (exec ? P_RX : PG_DATA | P_RW));
		if (gx_in_jit_area(arena_addr(first + done))) {
			jit_pages += run;
			if (jit_pages > jit_pages_peak)
				jit_pages_peak = jit_pages;
			if (arena_addr(first + done + run) > jit_highest)
				jit_highest = arena_addr(first + done + run);
			if (arena_addr(first + done) < jit_lowest)
				jit_lowest = arena_addr(first + done);
		}
		kernel_blocks += 2;
		done += run;
	}
	if (done < n) {
		image_unmap(first, done);
		return -1;
	}
	return 0;
}

/* What making data costs (in 10 s, from gsys.c's report): the kernel's
 * mapping, and clearing it. */
static uint64_t dc_calls, dc_bytes, dc_map_ns, dc_clear_ns;

void host_data_commit_report(void)
{
	static uint64_t c, b, m, z;

	host_log("gx: data made in 10 s: %lu times, %lu MB; mapping %lu ms, clearing %lu ms\n",
		 (unsigned long)(dc_calls - c), (unsigned long)((dc_bytes - b) >> 20),
		 (unsigned long)((dc_map_ns - m) / 1000000), (unsigned long)((dc_clear_ns - z) / 1000000));
	c = dc_calls; b = dc_bytes; m = dc_map_ns; z = dc_clear_ns;
}

/* ... the data: in the alias region, fresh memory. */
static int data_commit(void *addr, size_t len, int prot)
{
	Result rc;
	uint64_t t0 = host_now_ns(), t1;

	if (prot & GX_PROT_EXEC) {
		static int said;

		if (!said++)
			host_log("gx: code asked for among data at %p: there is none outside the images here\n", addr);
		return -1;
	}
	rc = svcMapPhysicalMemory(addr, len);
	t1 = host_now_ns();
	__atomic_add_fetch(&dc_map_ns, t1 - t0, __ATOMIC_RELAXED);
	__atomic_add_fetch(&dc_calls, 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(&dc_bytes, len, __ATOMIC_RELAXED);
	if (R_FAILED(rc)) {
		u64 total = 0, used = 0;

		svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
		svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
		ran_out = 1;
		host_log("gx: out of guest memory (%#x): %lu KB asked, %lu MB left\n", rc,
			 (unsigned long)(len >> 10), (unsigned long)((total - used) >> 20));
		return -1;
	}
	/* Fresh memory is not cleared by the Switch 2's kernel: cleared here,
	 * always. Looking at its first and last word was not enough: started
	 * again from the Homebrew loader, the pages are the last run's, and
	 * one whose ends were zero gave the guest what it took for zeros
	 * (ld.so's own data), and the start crashed now and then. */
	if (!physical_dirty++)
		host_log("gx: fresh memory is cleared here (the kernel does not)\n");
	memset(addr, 0, len);
	__atomic_add_fetch(&dc_clear_ns, host_now_ns() - t1, __ATOMIC_RELAXED);
	if (kernel_perm(prot) != Perm_Rw &&
	    R_FAILED(rc = svcSetMemoryPermission(addr, len, kernel_perm(prot)))) {
		host_log("gx: protection %d of %p+%#lx failed (%#x)\n", prot, addr, (unsigned long)len, rc);
		svcUnmapPhysicalMemory(addr, len);
		return -1;
	}
	kernel_blocks += 1;
	return 0;
}

void host_arena_window(int kind, uint64_t *start, uint64_t *end)
{
	*start = kind == GX_ARENA_IMAGES ? image_lo : alias_lo;
	*end = kind == GX_ARENA_IMAGES ? image_hi : alias_hi;
}

/* The largest free run of [start, start + size), 2 MB aligned, less margin at
 * each end; its length, 0 if none. */
static u64 largest_free(u64 start, u64 size, u64 margin, u64 *out)
{
	u64 addr = start, end = start + size, best = 0;

	while (addr < end) {
		MemoryInfo info;
		u32 page_info;

		if (R_FAILED(svcQueryMemory(&info, &page_info, addr)) || !info.size)
			break;
		if (info.type == MemType_Unmapped) {
			u64 lo = ((info.addr < start ? start : info.addr) + margin + 0x1fffff) & ~0x1fffffUL;
			u64 hi_end = info.addr + info.size < end ? info.addr + info.size : end;
			u64 hi = hi_end > margin ? (hi_end - margin) & ~0x1fffffUL : 0;

			if (hi > lo && hi - lo > best) {
				best = hi - lo;
				*out = lo;
			}
		}
		addr = info.addr + info.size;
	}
	return best;
}

/* The window of the images in the stack region, taken before any thread is
 * made (main()): libnx puts each thread's stack anywhere in that region, and
 * after dozens of them no run of a gigabyte was left (seen). libnx keeps
 * clear of it after. */
static u64 images_run;   /* the largest free run there was, for the log */

#define IMAGE_PIECES 8
static struct span image_pieces[IMAGE_PIECES];
static int image_piece_count;

/*
 * The window goes over what the loader has in the region, which is a hole in
 * it (host_reserved_hole()). Its largest free run alone was 470 MB, 1058 MB or
 * 1406 MB from one start to the next, as that thing lies, and with less than
 * a browser's four processes need, a tab found no room for its libraries. What
 * is left at the end of the region is for the threads' stacks.
 */
static void images_reserve(void)
{
	u64 stack = 0, stack_size = 0, addr, end, total = 0, want;
	struct span runs[IMAGE_PIECES];
	int count = 0;

	if (image_hi)
		return;
	svcGetInfo(&stack, InfoType_StackRegionAddress, CUR_PROCESS_HANDLE, 0);
	svcGetInfo(&stack_size, InfoType_StackRegionSize, CUR_PROCESS_HANDLE, 0);
	end = stack + stack_size;
	for (addr = stack; addr < end && count < IMAGE_PIECES;) {
		MemoryInfo mi = { 0 };
		u32 pi;

		if (R_FAILED(svcQueryMemory(&mi, &pi, addr)) || !mi.size)
			break;
		if (mi.type == MemType_Unmapped) {
			u64 lo = ((mi.addr < stack ? stack : mi.addr) + 0x1fffff) & ~0x1fffffUL;
			u64 hi = (mi.addr + mi.size < end ? mi.addr + mi.size : end) & ~0x1fffffUL;

			if (hi > lo && hi - lo >= (16UL << 20)) {
				runs[count].start = lo;
				runs[count].end = hi;
				total += hi - lo;
				count++;
			}
		}
		addr = mi.addr + mi.size;
	}
	images_run = total;
	want = total > STACKS_LEFT ? total - STACKS_LEFT : 0;
	if (want > IMAGE_WINDOW)
		want = IMAGE_WINDOW;
	want &= ~0x1fffffUL;
	if (want < (256UL << 20))
		return;
	virtmemLock();
	for (int i = 0; i < count && want; i++) {
		u64 take = runs[i].end - runs[i].start < want ? runs[i].end - runs[i].start : want;

		image_pieces[image_piece_count].start = runs[i].start;
		image_pieces[image_piece_count].end = runs[i].start + take;
		image_piece_count++;
		virtmemAddReservation((void *)runs[i].start, take);
		want -= take;
	}
	virtmemUnlock();
	image_lo = image_pieces[0].start;
	image_hi = image_pieces[image_piece_count - 1].end;
}

#ifdef GX_RO_MEMORY
#define RO_POOL (4096UL << 20)
static uint8_t *ro_pool_base;   /* the pool, the heap's top (__libnx_initheap()) */

/*
 * With kaiHEN's process memory commands: the arena is the free runs of the
 * address space where code memory may go (find_spans()) and the alias region
 * among them. Data goes to the alias region (svcMapPhysicalMemory), images
 * to the largest part of the arena on one side of it (code memory from the
 * pool, through RO), and the reservations of gigabytes anywhere
 * (gmem_big_anywhere): a renderer was refused its place of 32 GB with the
 * runs alone (5 such places; the alias region holds 4 more).
 */
void *host_reserve(size_t *len)
{
	u64 alias = 0, alias_size = 0, run;
	size_t size = 0, kept = HEAP_KEPT;

	if (ro_open())
		return NULL;
	svcGetInfo(&alias, InfoType_AliasRegionAddress, CUR_PROCESS_HANDLE, 0);
	svcGetInfo(&alias_size, InfoType_AliasRegionSize, CUR_PROCESS_HANDLE, 0);
	run = largest_free(alias, alias_size, SPAN_MARGIN, &alias_lo);
	alias_hi = alias_lo + run;
	find_spans();
	/* The runs found may hold the alias region, or part of it (the
	 * regions the kernel reports are not always where it was seen to
	 * be): they are cut around it, data and code memory apart. */
	if (run >= (4UL << 30)) {
		u64 lo = alias_lo - SPAN_MARGIN, hi = alias_hi + SPAN_MARGIN;
		struct span cut[MAX_SPANS];
		int count = 0;

		for (int i = 0; i < span_count; i++) {
			struct span s = spans[i];

			if (s.end <= lo || s.start >= hi) {
				if (count < MAX_SPANS)
					cut[count++] = s;
				continue;
			}
			if (s.start < lo && lo - s.start >= SPAN_MIN && count < MAX_SPANS)
				cut[count++] = (struct span){ s.start, lo };
			if (s.end > hi && s.end - hi >= SPAN_MIN && count < MAX_SPANS)
				cut[count++] = (struct span){ hi, s.end };
		}
		memcpy(spans, cut, count * sizeof(spans[0]));
		span_count = count;
	}
	if (run >= (4UL << 30) && span_count < MAX_SPANS) {
		int at = 0;

		while (at < span_count && spans[at].start < alias_lo)
			at++;
		memmove(&spans[at + 1], &spans[at], (span_count - at) * sizeof(spans[0]));
		spans[at] = (struct span){ alias_lo, alias_hi };
		span_count++;
	} else {
		alias_lo = alias_hi = 0;
	}
	/* The window holds the alias region: runs go from the end farther
	 * from it until all fit (choose_window() alone kept the lowest 512 GB,
	 * the alias region past their end). */
	while (alias_hi && span_count > 1 && spans[span_count - 1].end - spans[0].start > *len) {
		if (alias_lo - spans[0].start > spans[span_count - 1].end - alias_hi)
			memmove(&spans[0], &spans[1], (span_count - 1) * sizeof(spans[0]));
		span_count--;
	}
	if (span_count)
		choose_window(spans[span_count - 1].end - spans[0].start);
	if (!span_count || alias_lo < window_start || alias_hi > window_end) {
		host_log("gx: no room for the guest: %d runs (%#lx-%#lx), the alias region %lu MB free "
			 "at %#lx-%#lx\n", span_count, (unsigned long)window_start, (unsigned long)window_end,
			 (unsigned long)(run >> 20), (unsigned long)alias_lo, (unsigned long)alias_hi);
		return NULL;
	}
	/* The images: the larger side of the alias region. */
	if (alias_lo - window_start >= window_end - alias_hi) {
		image_lo = window_start;
		image_hi = alias_lo - SPAN_MARGIN;
	} else {
		image_lo = alias_hi + SPAN_MARGIN;
		image_hi = window_end;
	}
	virtmemLock();
	for (int i = 0; i < span_count; i++)
		virtmemAddReservation((void *)spans[i].start, spans[i].end - spans[i].start);
	virtmemUnlock();
	arena = (uint8_t *)window_start;
	*len = window_end - window_start;
	leaves = calloc(*len / GX_PAGE / LEAF_PAGES + 1, sizeof(*leaves));
	gmem_big_anywhere = 1;

	/* The pool: the heap's top, set aside for it; or as on the Switch 1
	 * (see there), all the heap but what the host keeps. */
	if (ro_pool_base) {
		pool = ro_pool_base;
		size = RO_POOL;
	} else {
		extern char *fake_heap_start, *fake_heap_end;
		struct mallinfo mi = mallinfo();
		size_t heap = fake_heap_end - fake_heap_start;
		size_t free_now = heap > mi.uordblks ? heap - mi.uordblks : 0;

		size = free_now > kept ? (free_now - kept) & ~((16UL << 20) - 1) : 0;
		if (size > POOL_MAX)
			size = POOL_MAX;
		for (; size >= (32UL << 20) && !pool; size -= 16UL << 20)
			pool = pool_alloc(size);
		if (pool)
			size += 16UL << 20;
	}
	if (!leaves || !pool) {
		host_log("gx: not enough memory for programs and libraries\n");
		return NULL;
	}
	pool_pages = pool_free = size / GX_PAGE;
	pool_used = calloc(pool_pages, 1);
	if (!pool_used)
		return NULL;
	self = envGetOwnProcessHandle();
	{
		extern char *fake_heap_start, *fake_heap_end;
		u64 total = 0, used = 0;

		svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
		svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
		host_log("gx: data at %#lx, %lu GB of addresses, %lu MB of memory; images and large "
			 "reservations at %#lx-%#lx, %lu MB of memory; heap %lu MB\n",
			 (unsigned long)alias_lo, (unsigned long)((alias_hi - alias_lo) >> 30),
			 (unsigned long)((total - used) >> 20), (unsigned long)image_lo, (unsigned long)image_hi,
			 (unsigned long)(size >> 20), (unsigned long)((fake_heap_end - fake_heap_start) >> 20));
	}
	return arena;
}
#else
void *host_reserve(size_t *len)
{
	u64 alias = 0, alias_size = 0, run, size;

	if (ro_open())
		return NULL;
	svcGetInfo(&alias, InfoType_AliasRegionAddress, CUR_PROCESS_HANDLE, 0);
	svcGetInfo(&alias_size, InfoType_AliasRegionSize, CUR_PROCESS_HANDLE, 0);
	images_reserve();
	run = largest_free(alias, alias_size, SPAN_MARGIN, &alias_lo);
	alias_hi = alias_lo + run;
	if (!image_hi || run < (4UL << 30)) {
		host_log("gx: no room for the guest: %lu MB of the stack region free in one run (%lu MB "
			 "kept for the threads' stacks), %lu MB of the alias region\n",
			 (unsigned long)(images_run >> 20), (unsigned long)(STACKS_LEFT >> 20),
			 (unsigned long)(run >> 20));
		return NULL;
	}
	/* The window: both, and what is between their pieces is a hole. */
	span_count = 0;
	if (alias_lo < image_lo)
		spans[span_count++] = (struct span){ alias_lo, alias_hi };
	for (int i = 0; i < image_piece_count; i++)
		spans[span_count++] = image_pieces[i];
	if (alias_lo > image_lo)
		spans[span_count++] = (struct span){ alias_lo, alias_hi };
	window_start = spans[0].start;
	window_end = spans[span_count - 1].end;
	if (window_end - window_start > *len) {
		host_log("gx: the stack and alias regions are %lu GB apart, more than the arena's %lu GB\n",
			 (unsigned long)((window_end - window_start) >> 30), (unsigned long)(*len >> 30));
		return NULL;
	}
	virtmemLock();
	virtmemAddReservation((void *)alias_lo, alias_hi - alias_lo);
	virtmemUnlock();
	arena = (uint8_t *)window_start;
	*len = window_end - window_start;
	leaves = calloc(*len / GX_PAGE / LEAF_PAGES + 1, sizeof(*leaves));

	/* The pool behind the images. */
	for (size = IMAGE_POOL; size >= (256UL << 20) && !pool; size -= 64UL << 20)
		pool = pool_alloc(size);
	if (pool)
		size += 64UL << 20;   /* the loop went one step past it */
	if (!leaves || !pool) {
		host_log("gx: not enough memory for programs and libraries\n");
		return NULL;
	}
	pool_pages = pool_free = size / GX_PAGE;
	pool_used = calloc(pool_pages, 1);
	if (!pool_used)
		return NULL;
	self = envGetOwnProcessHandle();
	{
		extern char *fake_heap_start, *fake_heap_end;
		u64 total = 0, used = 0;

		svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
		svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
		host_log("gx: data at %#lx, %lu GB of addresses, %lu MB of memory; programs and libraries "
			 "at %#lx, %lu MB of addresses, %lu MB of memory; heap %lu MB\n",
			 (unsigned long)alias_lo, (unsigned long)((alias_hi - alias_lo) >> 30),
			 (unsigned long)((total - used) >> 20), (unsigned long)image_lo,
			 (unsigned long)((image_hi - image_lo) >> 20), (unsigned long)(size >> 20),
			 (unsigned long)((fake_heap_end - fake_heap_start) >> 20));
	}
	/* Which game lends its process, and what it allows: games differ, and
	 * gx needs much (svcGetInfo, which the game's process may use). */
	{
		u64 program = 0, total = 0, sys = 0, sys_used = 0;

		svcGetInfo(&program, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
		svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
		svcGetInfo(&sys, InfoType_SystemResourceSizeTotal, CUR_PROCESS_HANDLE, 0);
		svcGetInfo(&sys_used, InfoType_SystemResourceSizeUsed, CUR_PROCESS_HANDLE, 0);
		host_log("gx: the game lending its process: %016lx; memory %lu MB in all, system resource "
			 "%lu MB (%lu KB used)\n", (unsigned long)program, (unsigned long)(total >> 20),
			 (unsigned long)(sys >> 20), (unsigned long)(sys_used >> 10));
	}
	return arena;
}
#endif

static int host_commit_inner(void *addr, size_t len, int prot);

int host_commit(void *addr, size_t len, int prot)
{
	Handle paused[PAUSED_MAX];
	int n = pause_siblings_at(paused, 2), ret = host_commit_inner(addr, len, prot);

	resume_siblings(paused, n);
	return ret;
}

static int host_commit_inner(void *addr, size_t len, int prot)
{
	int ret;

#ifdef GX_RO_MEMORY
	if (!in_alias((u64)addr, len))
		return ro_commit(addr, len, prot);
#endif
	if (kernel_blocks > KERNEL_BLOCKS_MAX) {
		static int said;

		if (!said++)
			host_log("gx: the kernel is short of memory records (%lu): no more memory "
				 "for the guest\n", kernel_blocks);
		return -1;
	}
	mutexLock(&mem_lock);
	ret = in_alias((u64)addr, len) ? data_commit(addr, len, prot) : image_commit(addr, len, prot);
	mutexUnlock(&mem_lock);
	return ret;
}

static int host_protect_inner(void *addr, size_t len, int prot);

int host_protect(void *addr, size_t len, int prot)
{
	Handle paused[PAUSED_MAX];
	int n = pause_siblings_at(paused, 2), ret = host_protect_inner(addr, len, prot);

	resume_siblings(paused, n);
	return ret;
}

static int host_protect_inner(void *addr, size_t len, int prot)
{
	int ret = 0;

#ifdef GX_RO_MEMORY
	if (!in_alias((u64)addr, len))
		return ro_protect(addr, len, prot);
#endif
	mutexLock(&mem_lock);
	if (in_alias((u64)addr, len)) {
		Result rc = (prot & GX_PROT_EXEC) ? MAKERESULT(Module_Libnx, LibnxError_BadInput)
						  : svcSetMemoryPermission(addr, len, kernel_perm(prot));

		if (R_FAILED(rc)) {
			host_log("gx: protection %d of %p+%#lx failed (%#x)\n", prot, addr, (unsigned long)len, rc);
			ret = -1;
		}
	} else {
		ret = image_protect(page_of(addr), len / GX_PAGE, prot);
	}
	mutexUnlock(&mem_lock);
	return ret;
}

/* Short: little memory left that the process has not claimed, or a pool of
 * images nearly full. */
int host_memory_low(void)
{
	u64 total = 0, used = 0;

	svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
	svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
	return total - used < PHYSICAL_LOW || pool_free < pool_pages / 8;
}

static int host_decommit_inner(void *addr, size_t len);

int host_decommit(void *addr, size_t len)
{
	Handle paused[PAUSED_MAX];
	int n = pause_siblings_at(paused, 2), ret = host_decommit_inner(addr, len);

	resume_siblings(paused, n);
	return ret;
}

static int host_decommit_inner(void *addr, size_t len)
{
	int ret = 0;

#ifdef GX_RO_MEMORY
	if (!in_alias((u64)addr, len))
		return ro_decommit(addr, len);
#endif
	mutexLock(&mem_lock);
	if (in_alias((u64)addr, len)) {
		Result rc = svcUnmapPhysicalMemory(addr, len);

		if (R_FAILED(rc)) {
			host_log("gx: unmap of %p failed (%#x)\n", addr, rc);
			ret = -1;
		}
	} else {
		ret = image_unmap(page_of(addr), len / GX_PAGE);
	}
	mutexUnlock(&mem_lock);
	return ret;
}
#endif

/*
 * Shared memory is the kernel's, the one kind of memory it maps at several
 * addresses of a process. It does not come out of the heap but out of what
 * the process has not claimed, and the Homebrew Menu claims everything for
 * the heap: __libnx_initheap() below gives some back.
 */
#define MAX_SHARED_HANDLES 512
static Handle shared_handles[MAX_SHARED_HANDLES];

/* The kernel has 80 shared memory objects for the whole console, and the
 * system uses some: Chromium alone makes fifty small ones. */
size_t host_shared_chunk(void) { return 16UL << 20; }

int host_shared_new(size_t len)
{
	int slot = -1;

	if (!shared_budget)
		return -1;
	mutexLock(&mem_lock);
	for (int i = 0; i < MAX_SHARED_HANDLES && slot < 0; i++)
		if (!shared_handles[i])
			slot = i;
	if (slot >= 0) {
		Result rc = svcCreateSharedMemory(&shared_handles[slot], len, Perm_Rw, Perm_Rw);

		if (R_FAILED(rc)) {
			host_log("gx: no shared memory of %lu KB (%#x)\n", (unsigned long)(len >> 10), rc);
			shared_handles[slot] = 0;
			slot = -1;
		}
	}
	mutexUnlock(&mem_lock);
	return slot;
}

int host_shared_map(int handle, void *addr, size_t len, int prot)
{
	Result rc;

	/* Always as it was created: the kernel refuses its owner any other
	 * permission, so a read-only view is only read-only by convention.
	 * Under the lock like every change to the address space: the console
	 * has been seen to fail to draw (twice, in runs that mapped shared
	 * memory) and it only draws with this lock held. */
	mutexLock(&mem_lock);
	rc = svcMapSharedMemory(shared_handles[handle], addr, len, Perm_Rw);
	mutexUnlock(&mem_lock);

	if (R_FAILED(rc)) {
		/* And what the kernel has there instead (0xd401: not free). */
		MemoryInfo mi = { 0 };
		u32 pi;

		svcQueryMemory(&mi, &pi, (u64)addr);
		host_log("gx: cannot map shared memory at %p (%#x): the kernel has type %#x attr %#x perm %#x "
			 "%#lx+%#lx there\n", addr, rc, mi.type, mi.attr, mi.perm, (unsigned long)mi.addr,
			 (unsigned long)mi.size);
	}
	return R_FAILED(rc) ? -1 : 0;
}

void host_shared_unmap(int handle, void *addr, size_t len)
{
	mutexLock(&mem_lock);
	svcUnmapSharedMemory(shared_handles[handle], addr, len);
	mutexUnlock(&mem_lock);
}

void host_shared_free(int handle)
{
	svcCloseHandle(shared_handles[handle]);
	shared_handles[handle] = 0;
}

/* Replaces libnx's: the heap the Homebrew Menu hands over is all the memory
 * there is, and its top goes back to the system for shared memory. Leaving
 * through the Homebrew Menu is no longer possible after that (it believes the
 * heap is whole), which is why gx always ends the process. */
#define SHARED_BUDGET (384UL << 20)
#ifdef __SWITCH2__
/* None on the Switch 2: the game's process homebrew runs in may not create
 * shared memory (no svcCreateSharedMemory in its policy, nor in RO's or
 * HEN's), so shared files get one copy each (gmem.c, alloc_shared()
 * failing). The heap is HOST_HEAP: the rest is the guest's. */
#define HEAP_WORTH_SHARING (~0UL)
#ifdef GX_RO_MEMORY
/* The pool of the images and the large reservations out of the alias region
 * (RO_POOL, the heap's top: __libnx_initheap()) besides the host's own. */
#define HOST_HEAP (6144UL << 20)
/* The least the host keeps when the game lends a smaller process: the
 * images' pool and 2 GB of heap. */
#define HOST_HEAP_FLOOR (RO_POOL + (2048UL << 20))
#else
#define HOST_HEAP (4608UL << 20)
/* The heap holds the pool of the images (1536 MB), the kernel's memory
 * (192 MB) and the host's own, the GPU driver's included (1025 MB at most
 * seen, Firefox through Mario Kart World with tabs and video): 2753 MB.
 * With 2048 MB, vkCreateDevice failed (VK_ERROR_OUT_OF_DEVICE_MEMORY) and the
 * screen stayed black. */
#define HOST_HEAP_FLOOR (3328UL << 20)
#endif
/* What the guest's data should have at least, if the host can spare it. */
#define GUEST_WANT (4096UL << 20)
#elif defined(GX_NO_SHARED)
/* A Switch 1 build without shared memory, as the Switch 2 (tests). */
#define HEAP_WORTH_SHARING (~0UL)
#else
#define HEAP_WORTH_SHARING (1UL << 30)
#endif

/* The program is the launcher too (gx/launcher/main.c), which loads it again
 * as the browser with --browser. The launcher hands the process back to the
 * Homebrew loader, so its heap is left as the loader gave it. */
static int browser_mode;

const char *gx_default_command(void)
{
	return DEFAULT_COMMAND;
}

/* What the heap was set to when some memory was left out of it for shared
 * memory (0: none was). */
static u64 heap_set;

/*
 * Part of what was left out for shared memory goes to the heap after all,
 * before the guest's memory is taken from it: a browser of several processes
 * shares no more than one of a single process does (160 MB seen, of 384) and
 * needs every megabyte for its processes' copies of its program. Not known
 * when the heap is made (__libnx_initheap() runs before the command is
 * read): the heap grows where it is.
 */
static void heap_take_from_shared(size_t more)
{
	extern char *fake_heap_end;
	void *base;

	if (!heap_set || shared_budget < more + (192UL << 20))
		return;
	if (R_FAILED(svcSetHeapSize(&base, heap_set + more)))
		return;
	heap_set += more;
	fake_heap_end += more;
	shared_budget -= more;
}

#ifdef __SWITCH2__
/* The heap as malloc() has it, cleared as it grows. newlib's calloc() takes
 * what comes fresh from sbrk for zeros and does not clear it; but started
 * again from the Homebrew loader (Quit, then Firefox again), the heap is the
 * one the last run left, never given back to the kernel, with all its data:
 * structures meant to start at zero did not, and the next start crashed
 * now and then, early (-Wl,--wrap=_sbrk_r). */
void *__real__sbrk_r(struct _reent *r, ptrdiff_t incr);

void *__wrap__sbrk_r(struct _reent *r, ptrdiff_t incr)
{
	void *p = __real__sbrk_r(r, incr);

	if (p != (void *)-1 && incr > 0)
		memset(p, 0, incr);
	return p;
}
#endif

void __libnx_initheap(void)
{
	extern char *fake_heap_start, *fake_heap_end;
	u64 region = 0, total;
	void *addr = NULL;
	size_t size;
	const char *args = envGetArgv();

	browser_mode = args && strstr(args, "--browser");
	if (envHasHeapOverride() && !browser_mode) {
		fake_heap_start = envGetHeapOverrideAddr();
		fake_heap_end = (char *)envGetHeapOverrideAddr() + envGetHeapOverrideSize();
		return;
	}
	if (envHasHeapOverride()) {
		addr = envGetHeapOverrideAddr();
		size = envGetHeapOverrideSize();
		svcGetInfo(&region, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
		total = (u64)addr + size - region;
#ifdef GX_STOCK_MEMORY
		/* The host keeps HOST_HEAP (its own memory, the GPU's, the pool
		 * of the images: host_reserve()); the rest goes back, for the
		 * guest's data, which svcMapPhysicalMemory takes from what the
		 * process has not claimed. */
		if (size > HOST_HEAP && region && region <= (u64)addr && !(total & 0x1fffff)) {
			u64 out = (size - HOST_HEAP) & ~0x1fffffUL;
			void *base;

			if (R_SUCCEEDED(svcSetHeapSize(&base, total - out)))
				size -= out;
		}
		/* Games lend processes of different sizes: through Mario Kart World
		 * the guest had 4217 MB for its data, through Bomb Rush Cyberfunk
		 * 1495 MB, too little for Firefox (3243 MB committed at most seen).
		 * The host gives back part of its heap then, down to HOST_HEAP_FLOOR. */
		if (region && region <= (u64)addr) {
			u64 avail = 0, used = 0, guest, more;
			void *base;

			svcGetInfo(&avail, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
			svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
			guest = avail > used ? avail - used : 0;
			if (guest < GUEST_WANT && size > HOST_HEAP_FLOOR) {
				more = GUEST_WANT - guest;
				if (more > size - HOST_HEAP_FLOOR)
					more = size - HOST_HEAP_FLOOR;
				more &= ~0x1fffffUL;
				if (more && R_SUCCEEDED(svcSetHeapSize(&base, (u64)addr + size - region - more)))
					size -= more;
			}
		}
#ifdef GX_RO_MEMORY
		/* The pool of the images, the top of the heap, out of newlib's
		 * reach: its malloc refuses 2 GB or more, and five processes of
		 * a browser, each with its copy of the program (380 MB), ran out
		 * of 2 GB. */
		if (size > RO_POOL + (1536UL << 20)) {
			size -= RO_POOL;
			ro_pool_base = (uint8_t *)addr + size;
		}
#endif
#else
		/* Only when the numbers are what a heap looks like. */
		if (size >= HEAP_WORTH_SHARING && region && region <= (u64)addr &&
		    !(total & 0x1fffff)) {
			void *base;

			if (R_SUCCEEDED(svcSetHeapSize(&base, total - SHARED_BUDGET))) {
				size -= SHARED_BUDGET;
				shared_budget = SHARED_BUDGET;
				heap_set = total - SHARED_BUDGET;
			}
		}
#endif
	} else {
		u64 available = 0, used = 0;

		svcGetInfo(&available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
		svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
		size = available > used + 0x200000 ? (available - used - 0x200000) & ~0x1fffffUL : 0;
		if (size >= HEAP_WORTH_SHARING) {
			size -= SHARED_BUDGET;
			shared_budget = SHARED_BUDGET;
		}
		if (!size)
			size = 0x2000000 * 16;
		if (R_FAILED(svcSetHeapSize(&addr, size)))
			diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
		if (shared_budget)
			heap_set = size;
	}
	fake_heap_start = addr;
	fake_heap_end = (char *)addr + size;
}

void host_flush_icache(void *addr, size_t len)
{
	/* The kernel flushes the instruction cache when it makes pages
	 * executable, which is the only way code appears here. */
}

/* ---------- threads ---------- */

struct start {
	Thread thread;         /* first: threadGetSelf() of the thread finds this */
	void (*fn)(void *);
	void *arg;
	struct start *next;    /* among the threads that ended */
	void *stack_mem;       /* from stack_take(), back with stack_give() */
	size_t stack_size;
};

/*
 * The threads' stacks, kept: taken from the heap once, at the first thread,
 * while the heap is in one piece, and given from one thread to the next.
 * Taken anew for each thread, a stack could not be had after a few minutes
 * of browsing ("cannot start a thread (0x559)", the heap out of memory with
 * a gigabyte free in it, in pieces: the GPU's memory comes from the heap
 * too), and the browser ended.
 */
#define STACKS_KEPT 128
static struct {
	void *mem;
	size_t size;
} stacks[STACKS_KEPT];
static int stack_count;
static Mutex stacks_lock;

static void *stack_take(size_t size)
{
	void *mem = NULL;

	mutexLock(&stacks_lock);
	{
		static int filled;

		/* The first time: a reserve of the usual size. */
		if (!filled && size == THREAD_STACK) {
			filled = 1;
			for (int i = 0; i < 64 && stack_count < STACKS_KEPT; i++) {
				void *m = aligned_alloc(0x1000, size);

				if (!m)
					break;
				stacks[stack_count].mem = m;
				stacks[stack_count].size = size;
				stack_count++;
			}
			host_log("gx: %d thread stacks of %lu KB kept\n", stack_count,
				 (unsigned long)(size >> 10));
		}
	}
	for (int i = stack_count - 1; i >= 0; i--)
		if (stacks[i].size == size) {
			mem = stacks[i].mem;
			stacks[i] = stacks[--stack_count];
			break;
		}
	mutexUnlock(&stacks_lock);
	if (!mem)
		mem = aligned_alloc(0x1000, size);
	return mem;
}

static void stack_give(void *mem, size_t size)
{
	if (!mem)
		return;
	mutexLock(&stacks_lock);
	if (stack_count < STACKS_KEPT) {
		stacks[stack_count].mem = mem;
		stacks[stack_count].size = size;
		stack_count++;
		mem = NULL;
	}
	mutexUnlock(&stacks_lock);
	free(mem);
}

/* A thread cannot give back its own stack and its record in the kernel; the
 * ones that ended wait here for another thread to do it. A browser playing a
 * video goes through hundreds of short-lived threads, a megabyte of stack
 * each, and the kernel counts the threads a process may have. */
static struct start *ended;
static Mutex ended_lock;

static void forget_thread(Handle handle);

#ifdef __SWITCH2__
/* Every thread start_thread() made and that is not buried yet: leaving to
 * the loader closes those that ended there (loader_exit()). */
#define START_SLOTS 1024
static struct start *volatile start_slots[START_SLOTS];

static void start_slot_add(struct start *s)
{
	for (int i = 0; i < START_SLOTS; i++) {
		struct start *expected = NULL;

		if (__atomic_compare_exchange_n(&start_slots[i], &expected, s, 0, __ATOMIC_SEQ_CST,
						__ATOMIC_SEQ_CST))
			return;
	}
}

static void start_slot_del(struct start *s)
{
	for (int i = 0; i < START_SLOTS; i++)
		if (start_slots[i] == s)
			__atomic_store_n(&start_slots[i], NULL, __ATOMIC_SEQ_CST);
}
#else
static void start_slot_add(struct start *s) { (void)s; }
static void start_slot_del(struct start *s) { (void)s; }
#endif

static void bury_threads(void)
{
	struct start *s;

	mutexLock(&ended_lock);
	s = ended;
	ended = NULL;
	mutexUnlock(&ended_lock);
	while (s) {
		struct start *next = s->next;

		/* It is on its way out, if not out already; or stopped on its
		 * way (its keys' destructors may want the kernel, which may be
		 * what everything waits for): then another time, and the
		 * watchdog goes on to say where everything is. */
		if (R_FAILED(waitSingleHandle(s->thread.handle, 200000000ULL))) {
			static int said;

			if (said < 5 && ++said)
				host_log("gx: a thread that ended is not out yet\n");
			mutexLock(&ended_lock);
			s->next = ended;
			ended = s;
			mutexUnlock(&ended_lock);
			s = next;
			continue;
		}
		forget_thread(s->thread.handle);
		start_slot_del(s);
		threadClose(&s->thread);
		stack_give(s->stack_mem, s->stack_size);
		free(s);
		s = next;
	}
}

static int next_core;

/* Every thread of the process, by its handle: when everything stops, where
 * each of them is is all there is to go by (see report_stuck()). */
#define MAX_KNOWN 512
static struct {
	Handle handle;
	const char *what;
} known[MAX_KNOWN];
static int known_count;

/* Threads of the host's, made with threadCreate() and running to the end:
 * closed when leaving to the loader (loader_exit()), which gives back their
 * stacks. A Thread whose handle is 0 was closed already. */
static Thread *kept_threads[32];
static int kept_count;

static void keep_thread(Thread *t)
{
	for (int i = 0; i < kept_count; i++)
		if (kept_threads[i] == t)
			return;
	if (kept_count < 32)
		kept_threads[kept_count++] = t;
}

static void know_thread(Handle handle, const char *what)
{
	int slot = __atomic_fetch_add(&known_count, 1, __ATOMIC_SEQ_CST);

	if (slot < MAX_KNOWN) {
		known[slot].what = what;
		known[slot].handle = handle;
	}
}

/* For nx_host.c, which makes the kernel's timer threads. */
void gx_know_thread(Handle handle, const char *what)
{
	know_thread(handle, what);
}

static int threads_peak;

static int count_threads(void)
{
	int count = 0;

	for (int i = 0; i < known_count && i < MAX_KNOWN; i++)
		count += known[i].handle != 0;
	if (count > threads_peak)
		threads_peak = count;
	return count;
}

static void forget_thread(Handle handle)
{
	for (int i = 0; i < known_count && i < MAX_KNOWN; i++)
		if (known[i].handle == handle)
			known[i].handle = 0;
}

static void thread_start(void *p)
{
	struct start *s = p;

	s->fn(s->arg);
}

static int start_thread(void (*fn)(void *), void *arg, size_t stack)
{
	struct start *s = malloc(sizeof(*s));   /* lives as long as the thread */
	int core = core_list[__atomic_fetch_add(&next_core, 1, __ATOMIC_RELAXED) % core_count];
	Result rc;

	if (!s)
		return -1;
	bury_threads();
	s->fn = fn;
	s->arg = arg;
	s->stack_size = stack;
	s->stack_mem = stack_take(stack);
	if (!s->stack_mem) {
		host_log("gx: no stack of %lu KB for a thread\n", (unsigned long)(stack >> 10));
		free(s);
		return -1;
	}
	rc = threadCreate(&s->thread, thread_start, s, s->stack_mem, stack, GUEST_PRIO, core);
	/* Horizon has 96 threads for the whole process, and a browser of
	 * a few tabs with Discord's workers went past them: refused, its
	 * pthread_create() failed and it ended. Its pools give back the
	 * threads they no longer use: one of them is waited for, a while. */
	for (int tries = 0; rc == 0x10801 /* the kernel's LimitReached */ && tries < 100; tries++) {
		if (!tries)
			host_log("gx: no thread left (%d of them): waiting for one\n", count_threads());
		svcSleepThread(100000000ULL);
		bury_threads();
		rc = threadCreate(&s->thread, thread_start, s, s->stack_mem, stack, GUEST_PRIO, core);
		if (R_SUCCEEDED(rc))
			host_log("gx: a thread was free after %d ms\n", (tries + 1) * 100);
	}
	if (R_SUCCEEDED(rc)) {
		/* It starts on its core but may run on any of the three: a thread
		 * tied to one core waits for the others tied to it, a time slice
		 * at a time, while the other cores sit idle (Chromium ran at 28
		 * frames a second with no thread above 40% of a processor). */
		svcSetThreadCoreMask(s->thread.handle, core, cores);
		know_thread(s->thread.handle, "ours");
		start_slot_add(s);
		rc = threadStart(&s->thread);
		if (R_FAILED(rc)) {
			start_slot_del(s);
			threadClose(&s->thread);
		}
	}
	if (R_FAILED(rc)) {
		host_log("gx: cannot start a thread (%#x), with %d of them\n", rc, count_threads());
		stack_give(s->stack_mem, s->stack_size);
		free(s);
		return -1;
	}
	return 0;
}

#ifdef __SWITCH2__
/* Threads that libraries start with pthread_create() and no stack size
 * (the GL driver's shader compilers) get 128 KB from libounce: 1 MB here,
 * for the reason of THREAD_STACK. build-nx.sh links with
 * --wrap=__syscall_thread_create. */
struct __pthread_t;
int __real___syscall_thread_create(struct __pthread_t **thread, void *(*func)(void *), void *arg,
				   void *stack_addr, size_t stack_size);

/* A library's thread (the GL driver's, the video decoder's) runs on any of
 * the cores, as ours do: libnx starts it on the program's first core alone,
 * where all of them then took turns. */
struct library_thread {
	void *(*func)(void *);
	void *arg;
};

/* Their Threads (libounce's, in its pthread), for leaving to the loader:
 * closed once ended, which gives back their stacks (loader_exit()). */
#define LIBRARY_THREADS 256
static Thread *volatile library_threads[LIBRARY_THREADS];

static void library_thread_add(Thread *t)
{
	for (int i = 0; i < LIBRARY_THREADS; i++) {
		Thread *expected = NULL;

		if (__atomic_compare_exchange_n(&library_threads[i], &expected, t, 0, __ATOMIC_SEQ_CST,
						__ATOMIC_SEQ_CST))
			return;
	}
}

static void *library_thread_start(void *p)
{
	struct library_thread t = *(struct library_thread *)p;

	free(p);
	svcSetThreadCoreMask(CUR_THREAD_HANDLE, -3, cores);
	know_thread(threadGetCurHandle(), "library");
	library_thread_add(threadGetSelf());
	return t.func(t.arg);
}

int __wrap___syscall_thread_create(struct __pthread_t **thread, void *(*func)(void *), void *arg,
				   void *stack_addr, size_t stack_size)
{
	struct library_thread *t = malloc(sizeof(*t));
	int ret;

	/* The GL driver's threads compile shaders, in Rust, recursively: all
	 * of them at once with a profile that has no cache of them yet. An
	 * overflow is a fault, which ends everything without a word. */
	if (!stack_addr && !stack_size)
		stack_size = 4UL << 20;
	/* Which, by the address of its function (gx.map names it from the
	 * base the fault reports give): the driver's threads are among them. */
	extern char _start[];

	host_log("gx: a library starts a thread at %p (gx at %p), %lu KB of stack\n", (void *)func,
		 (void *)_start, (unsigned long)(stack_size >> 10));
	if (!t)
		return __real___syscall_thread_create(thread, func, arg, stack_addr, stack_size);
	t->func = func;
	t->arg = arg;
	ret = __real___syscall_thread_create(thread, library_thread_start, t, stack_addr, stack_size);
	/* Refused when the program's 96 threads are all taken (the GL driver's,
	 * for a page's WebGL as YouTube started): waited for a while, as ours
	 * are (start_thread()). */
	for (int tries = 0; ret && tries < 100; tries++) {
		if (!tries)
			host_log("gx: a library's thread refused (%d), with %d of them: waiting for one\n",
				 ret, count_threads());
		svcSleepThread(100000000ULL);
		ret = __real___syscall_thread_create(thread, library_thread_start, t, stack_addr, stack_size);
		if (!ret)
			host_log("gx: a library's thread started after %d ms\n", (tries + 1) * 100);
	}
	if (ret)
		free(t);
	return ret;
}
#endif

#ifdef __SWITCH2__
/*
 * Ends of the process on purpose: abort() (a Rust panic of the GL driver's
 * shader compiler ends there), a failed assert(), diagAbortWithResult(),
 * exit(). On the Switch 2 the system then says only that the program
 * closed: the log is told who called first, with the frames above as far
 * as they can be followed, for gx.map to name (addresses from gx's base).
 * build-nx.sh links with --wrap for each.
 */
static void say_who_ends(const char *what, void *caller)
{
	extern char _start[];
	uintptr_t *fp = __builtin_frame_address(0);

	host_log("\ngx: %s, called from %p (gx at %p), on thread %p\n", what, caller, (void *)_start,
		 (void *)threadGetSelf());
	for (int i = 0; i < 24 && fp && !((uintptr_t)fp & 15); i++) {
		uintptr_t *next = (uintptr_t *)fp[0];

		host_log("gx:   frame %d: return to %p\n", i, (void *)fp[1]);
		if (next <= fp || (uintptr_t)next - (uintptr_t)fp > (16UL << 20))
			break;
		fp = next;
	}
	sync_log();
}

void __real_abort(void) __attribute__((noreturn));
void __wrap_abort(void)
{
	say_who_ends("abort()", __builtin_return_address(0));
	__real_abort();
}

void __real___assert_func(const char *file, int line, const char *func, const char *expr)
	__attribute__((noreturn));
void __wrap___assert_func(const char *file, int line, const char *func, const char *expr)
{
	host_log("\ngx: assertion failed: %s, %s:%d (%s)\n", expr ? expr : "?", file ? file : "?", line,
		 func ? func : "?");
	say_who_ends("assert()", __builtin_return_address(0));
	__real___assert_func(file, line, func, expr);
}

void __real_diagAbortWithResult(Result res) __attribute__((noreturn));
void __wrap_diagAbortWithResult(Result res)
{
	host_log("\ngx: diagAbortWithResult(%#x)\n", res);
	say_who_ends("diagAbortWithResult()", __builtin_return_address(0));
	__real_diagAbortWithResult(res);
}

void __real_exit(int code) __attribute__((noreturn));
void __wrap_exit(int code)
{
	host_log("\ngx: exit(%d)\n", code);
	say_who_ends("exit()", __builtin_return_address(0));
	__real_exit(code);
}
#endif

int host_thread_start(void (*fn)(void *), void *arg)
{
	return start_thread(fn, arg, THREAD_STACK);
}

void host_thread_exit(void)
{
	struct start *s = (struct start *)threadGetSelf();

	mutexLock(&ended_lock);
	s->next = ended;
	ended = s;
	mutexUnlock(&ended_lock);
	threadExit();
	__builtin_unreachable();
}

void host_yield(void) { svcSleepThread(YieldType_WithCoreMigration); }

/*
 * Every syscall of the kernel, the guest's and ours, runs at the kernel's
 * priority (the NRO is linked with --wrap=lkl_syscall). The kernel has one
 * processor, which threads hand to each other through semaphores; a guest
 * thread woken to take it had to wait for its core, busy with guest threads
 * of the same priority as itself, and a syscall took half a millisecond when
 * a browser was busy. And one of our threads below the kernel's priority
 * that held that processor was kept off its core by those that wanted it.
 */
#define KERNEL_PRIO 0x2C

long __real_lkl_syscall(long no, long *params);
static int no_kernel_prio;   /* -xb */

/* libnx gives up this way (a service refused something it takes for
 * granted), and the system then ends the program without a word: the word,
 * in the log, before it does (the NRO is linked with
 * --wrap=diagAbortWithResult). The Switch 2's says so its own way, above. */
static void sync_log(void);
#ifndef __SWITCH2__
void __real_diagAbortWithResult(Result res);
extern char _start[];

void __wrap_diagAbortWithResult(Result res)
{
	host_log("\ngx: libnx gives up with result %#x, called from %p (gx is at %p)\n", res,
		 __builtin_return_address(0), _start);
	sync_log();
	__real_diagAbortWithResult(res);
	for (;;)
		svcSleepThread(1000000000ULL);
}
#endif

long __wrap_lkl_syscall(long no, long *params)
{
	s32 prio = KERNEL_PRIO;
	long ret;

	if (no_kernel_prio)
		return __real_lkl_syscall(no, params);
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	if (prio <= KERNEL_PRIO)
		return __real_lkl_syscall(no, params);
	svcSetThreadPriority(CUR_THREAD_HANDLE, KERNEL_PRIO);
	ret = __real_lkl_syscall(no, params);
	svcSetThreadPriority(CUR_THREAD_HANDLE, prio);
	return ret;
}

/* What the guest asks of a thread's priority (gsys.c): 0 as the others, 1
 * before them (Chromium's display, input and I/O threads ask for that, with a
 * nice value below 0), 2 before those too (real time: audio). Horizon only
 * time-slices GUEST_PRIO, so a thread above it runs until it waits: only
 * threads that wait often are put there. Syscalls still run at KERNEL_PRIO
 * (__wrap_lkl_syscall() restores what was there). */
int host_thread_priority(uint64_t thread, int level)
{
	static const int prio[] = { GUEST_PRIO, GUEST_PRIO - 1, GUEST_PRIO - 2 };

	if (level < 0 || level > 2)
		return -1;
	return R_FAILED(svcSetThreadPriority((Handle)thread, prio[level])) ? -1 : 0;
}

void host_in_kernel(int in)
{
	svcSetThreadPriority(CUR_THREAD_HANDLE, in ? KERNEL_PRIO : GUEST_PRIO);
}

uint64_t host_thread_self(void) { return threadGetCurHandle(); }

uint64_t host_thread_cpu_ns(uint64_t thread)
{
	u64 ticks = 0;

	/* On every core (-1). */
	if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, (Handle)thread, (u64)-1)))
		return 0;
	return armTicksToNs(ticks);
}

static void export_file(void);

void host_exit(int code)
{
	export_file();
	lkl_sys_unlink("/root/profile/.gx-session");   /* check_last_session() */
	lkl_sys_sync();
	gmem_report();
	host_log("\ngx: the program exited with code %d. Press + to quit.\n", code);
	sync_log();
	finished = 1;
	/* Other guest threads are left alone: Horizon cannot stop them, and
	 * quitting ends the whole process. */
	for (;;)
		svcSleepThread(1000000000ULL);
}

struct host_lock { Mutex m; };
struct host_cond { CondVar c; };

struct host_lock *host_lock_new(void)
{
	struct host_lock *l = malloc(sizeof(*l));

	mutexInit(&l->m);
	return l;
}

void host_lock_acquire(struct host_lock *l) { mutexLock(&l->m); }
void host_lock_release(struct host_lock *l) { mutexUnlock(&l->m); }

struct host_cond *host_cond_new(void)
{
	struct host_cond *c = malloc(sizeof(*c));

	condvarInit(&c->c);
	return c;
}

int host_cond_wait(struct host_cond *c, struct host_lock *l, int64_t ns)
{
	if (ns < 0) {
		condvarWait(&c->c, &l->m);
		return 0;
	}
	return R_FAILED(condvarWaitTimeout(&c->c, &l->m, ns));
}

void host_cond_signal(struct host_cond *c) { condvarWakeOne(&c->c); }

/* ---------- the rest of the host interface ---------- */

void host_random(void *buf, size_t len) { randomGet(buf, len); }

uint64_t host_now_ns(void) { return armTicksToNs(armGetSystemTick()); }

uint64_t host_hwcap(int which)
{
#ifdef __SWITCH2__
	/* The Cortex-A78C of the Switch 2 (ARMv8.2): what the A57 has, and
	 * atomics, half-precision floats (and in vectors), rounding doubling
	 * multiplies, RCpc loads, DC CVAP, dot products, SSBS. Told it was the
	 * Switch 1's, a program took the slower ways, and one that looks may
	 * take it for another machine than it runs on. */
	return which ? 0 : 0xfb | 1 << 8 | 1 << 9 | 1 << 10 | 1 << 12 | 1 << 15 | 1 << 16 | 1 << 20 | 1 << 28;
#else
	/* The Cortex-A57 of the Switch: fp, asimd, aes, pmull, sha1, sha2, crc32. */
	return which ? 0 : 0xfb;
#endif
}

/* ---------- host functions for the guest: EGL and GLES ---------- */

/* Every EGL and GLES function of the libraries linked in (Mesa), made by
 * build-nx.sh: there is no dlsym() here. */
extern const struct gx_gl_entry {
	const char *name;
	void (*fn)(void);
} gx_gl_table[];

/* Whatever the guest asks for, the console's own display. Said once in the
 * log, with what came of it, and whenever it fails. */
static EGLDisplay gl_display_for(const char *how, unsigned platform)
{
	static int said;
	EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);

	if (dpy == EGL_NO_DISPLAY || !said++)
		host_log("gx: gl: %s (platform %#x): display %p (%#x)\n", how, platform, dpy,
			 dpy == EGL_NO_DISPLAY ? eglGetError() : EGL_SUCCESS);
	/* ANGLE takes the display only if eglGetError() then says
	 * EGL_SUCCESS: no error left by an earlier call (the driver's own
	 * device query). Reading it clears it. */
	if (dpy != EGL_NO_DISPLAY)
		eglGetError();
	return dpy;
}

static EGLDisplay gl_get_display(void *native)
{
	return gl_display_for("eglGetDisplay", 0);
}

/*
 * EGL devices. ANGLE (Chromium's GL) on Wayland reaches a display only
 * through a device: eglQueryDevicesEXT(), then eglGetPlatformDisplayEXT()
 * with EGL_PLATFORM_DEVICE_EXT, which gl_get_platform_display() answers with
 * the console's display. Mesa for the Switch lists a device; OunceVK, the
 * Switch 2's, lists none, and ANGLE then gives up ("Failed to get system egl
 * display") without asking for a display at all. A driver without one gets
 * this one, which is nothing else: no DRM file (ANGLE then skips its choice
 * of a DRM device), no attributes.
 */
#define GX_EGL_DEVICE ((void *)0x67786576)   /* "gxev" */

static EGLBoolean gl_query_devices(EGLint max, void **devices, EGLint *count)
{
	EGLBoolean (*real)(EGLint, void **, EGLint *) =
		(EGLBoolean (*)(EGLint, void **, EGLint *))eglGetProcAddress("eglQueryDevicesEXT");
	EGLint n = 0;
	EGLBoolean ret = real ? real(max, devices, &n) : EGL_FALSE;
	static int said;

	if (!said++)
		host_log("gx: gl: the driver lists %d EGL devices%s\n", ret ? n : -1,
			 ret && n ? "" : ": the guest gets gx's");
	if (ret && n) {
		*count = n;
		return ret;
	}
	if (devices && max > 0)
		devices[0] = GX_EGL_DEVICE;
	*count = 1;
	return EGL_TRUE;
}

static const char *gl_query_device_string(void *device, EGLint name)
{
	const char *(*real)(void *, EGLint) =
		(const char *(*)(void *, EGLint))eglGetProcAddress("eglQueryDeviceStringEXT");

	if (device == GX_EGL_DEVICE || !real)
		return NULL;
	return real(device, name);
}

static EGLBoolean gl_query_device_attrib(void *device, EGLint attribute, EGLAttrib *value)
{
	EGLBoolean (*real)(void *, EGLint, EGLAttrib *) =
		(EGLBoolean (*)(void *, EGLint, EGLAttrib *))eglGetProcAddress("eglQueryDeviceAttribEXT");

	if (device == GX_EGL_DEVICE || !real)
		return EGL_FALSE;
	return real(device, attribute, value);
}

static EGLDisplay gl_get_platform_display(EGLenum platform, void *native, const EGLAttrib *attribs)
{
	return gl_display_for("eglGetPlatformDisplay", platform);
}

static EGLSurface window_surface = EGL_NO_SURFACE;

static volatile unsigned gl_swaps;

/* A function of the EGL and GLES linked in, the real one, by its name. */
static void *gl_raw(const char *name)
{
	for (const struct gx_gl_entry *e = gx_gl_table; e->name; e++)
		if (!strcmp(name, e->name))
			return (void *)e->fn;
	return (void *)eglGetProcAddress(name);
}

/* The screen, for glwin.c, which the console gives up. */
static void *gl_screen(void *dpy, void *config)
{
	NWindow *win = nwindowGetDefault();
	int portrait = wl_height > wl_width;

	console_off();
	/* In pixels: on a TV, 1.5 of them to the window's every unit (wl.h). */
	u32 w = (u32)(wl_width * wl_scale + 0.5f), h = (u32)(wl_height * wl_scale + 0.5f);

	/* Portrait: the window's pictures are as tall as the screen is wide.
	 * The screen is a square as long as that, so that they fit, and the
	 * console shows its top, as wide as the screen, where glwin.c lays the
	 * picture turned a quarter to the left (its top on the left of the
	 * screen). The console's own turning is not used: a TV shows nothing
	 * of a picture taller than itself. See poll_input() for the touch
	 * screen and the pad. */
	nwindowReleaseBuffers(win);
	nwindowSetTransform(win, 0);
#ifdef __SWITCH2__
	/* The Switch 2 neither crops nor turns (it stretched any buffer to the
	 * screen): the screen stays as the console is held flat, and glwin.c
	 * draws the tall window in it turned (its canvas). */
	if (portrait) {
		nwindowSetDimensions(win, h, w);
		nwindowSetCrop(win, 0, 0, h, w);
	} else {
		nwindowSetDimensions(win, w, h);
		nwindowSetCrop(win, 0, 0, w, h);
	}
#else
	if (portrait) {
		nwindowSetDimensions(win, h, h);
		nwindowSetCrop(win, 0, 0, h, w);
	} else {
		nwindowSetDimensions(win, w, h);
		nwindowSetCrop(win, 0, 0, w, h);
	}
#endif
	window_surface = eglCreateWindowSurface(dpy, config, win, NULL);
	/* Refused while the window's buffers are not all back from the old
	 * screen (Zink, VK_ERROR_NATIVE_WINDOW_IN_USE_KHR): then the picture
	 * froze and the program died. A moment, and again. */
	for (int tries = 0; window_surface == EGL_NO_SURFACE && tries < 20; tries++) {
		host_log("gx: gl: the screen is refused (%#x), again in 50 ms\n", eglGetError());
		svcSleepThread(50000000ULL);
		nwindowReleaseBuffers(win);
		window_surface = eglCreateWindowSurface(dpy, config, win, NULL);
	}
	if (window_surface == EGL_NO_SURFACE)
		host_log("gx: gl: no window surface (%#x)\n", eglGetError());
	else
		host_log("gx: gl: the guest has the screen\n");
	return window_surface == EGL_NO_SURFACE ? NULL : window_surface;
}

/* How smooth the pictures came: gaps between two of them over 50 and 100 ms,
 * and the longest, since the watchdog last said. */
static volatile unsigned gl_gaps50, gl_gaps100;
static volatile uint64_t gl_gap_max, gl_last_ns;

static int profiling;   /* -p: see profiler() */

static void gl_presented(void *dpy, void *screen)
{
	uint64_t now = host_now_ns(), gap = gl_last_ns ? now - gl_last_ns : 0;

	gl_last_ns = now;
	gl_swaps++;
	if (gap > 50000000ULL)
		gl_gaps50++;
	if (gap > 100000000ULL) {
		gl_gaps100++;
		/* When, to be set against what else happened then. */
		if (profiling)
			host_log("gx: gl: no picture for %lu ms\n", (unsigned long)(gap / 1000000));
	}
	if (gap > gl_gap_max)
		gl_gap_max = gap;
}

static const uint32_t *gl_cursor(int *x, int *y, int *width, int *height);
/* The screen, between the guest's thread that draws and the one that shows
 * the pointer moving (pointer_painter()). */
static Mutex gl_screen_lock;

static void gl_lock(int on)
{
	if (on)
		mutexLock(&gl_screen_lock);
	else
		mutexUnlock(&gl_screen_lock);
}

static const struct glwin_host gl_host = { gl_raw, gl_screen, gl_presented, overlay_picture, gl_cursor, gl_lock,
					    overlay_badge };

/* The guest's windows are glwin.c's: it puts them together on the screen. */
static EGLSurface gl_create_window_surface(EGLDisplay dpy, EGLConfig config, void *window,
					   const void *attribs)
{
	void *surface = glwin_create(dpy, config, window);

	if (!surface)
		host_log("gx: gl: no surface for a window (%#x)\n", eglGetError());
	return surface ? surface : EGL_NO_SURFACE;
}

static EGLSurface gl_get_current_surface(EGLint which)
{
	return glwin_current_surface(which);
}

static EGLBoolean gl_surface_attrib(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint value)
{
	return eglSurfaceAttrib(dpy, glwin_surface(surface), attribute, value);
}

static EGLBoolean gl_destroy_surface(EGLDisplay dpy, EGLSurface surface)
{
	int done = glwin_destroy(dpy, surface);

	return done < 0 ? eglDestroySurface(dpy, surface) : done;
}

/* Mesa on the Switch says a window surface is 0 by 0 (seen on hardware, at
 * least before the first frame); the window knows better. */
static EGLBoolean gl_query_surface(EGLDisplay dpy, EGLSurface surface, EGLint attribute,
				   EGLint *value)
{
	EGLBoolean ret;
	u32 width = 0, height = 0;

	int done = glwin_query(dpy, surface, attribute, value);

	if (done >= 0)
		return done;
	ret = eglQuerySurface(dpy, surface, attribute, value);
	if (ret && value && *value <= 0 && surface == window_surface &&
	    (attribute == EGL_WIDTH || attribute == EGL_HEIGHT) &&
	    R_SUCCEEDED(nwindowGetDimensions(nwindowGetDefault(), &width, &height)))
		*value = attribute == EGL_WIDTH ? width : height;
	return ret;
}

static EGLBoolean gl_terminate(EGLDisplay dpy)
{
	EGLBoolean ret = eglTerminate(dpy);

#ifndef __SWITCH2__
	/* Not on the Switch 2: the console's frame registration would stand in
	 * the way of the GPU's next one (gl_initialize()). The log has it all. */
	console_back();
#endif
	return ret;
}

/* What follows only watches: a guest that draws with the GPU (a Chromium told
 * to) says little about why it gave up, and the log is all there is to go by. */
static EGLBoolean gl_swap_buffers(EGLDisplay dpy, EGLSurface surface)
{
	int done = glwin_swap(dpy, surface);

	return done < 0 ? eglSwapBuffers(dpy, surface) : done;
}

/* With the parts that changed: the whole of it is shown all the same. */
static EGLBoolean gl_swap_buffers_with_damage(EGLDisplay dpy, EGLSurface surface,
					      const EGLint *rects, EGLint count)
{
	return gl_swap_buffers(dpy, surface);
}

/* The display's extensions, once it is initialised (host_symbol()). */
static char *egl_display_extensions;

static EGLBoolean gl_initialize(EGLDisplay dpy, EGLint *major, EGLint *minor)
{
	EGLBoolean ret;

	/* The console lets go of the screen before the driver looks at it. On
	 * the Switch, a line drawn after that waited for a buffer of the screen
	 * for good, with the log in hand (and everything that writes to the log
	 * behind it), more often with several processes starting at that
	 * moment. On the Switch 2 its framebuffer (libounce's CPU window) holds
	 * the GPU service's frame registration, which a process makes once, and
	 * the driver's own registration (OunceVK's GPU bootstrap) was refused
	 * (stage 4, error 10, 0x200f3). */
	console_off();
#ifdef __SWITCH2__
	/* Setting gx_hostcall_tracing here puts each call the guest makes from
	 * here on in the log (gx_hostcall_trace()): the way to find a fault on
	 * the Switch 2, which ends the process without a word. Slow: off. */
#endif
	ret = eglInitialize(dpy, major, minor);

	if (!ret) {
		host_log("gx: gl: eglInitialize failed (%#x)\n", eglGetError());
	} else {
		const char *ext = eglQueryString(dpy, EGL_EXTENSIONS);

		host_log("gx: gl: EGL %s, %s\n", eglQueryString(dpy, EGL_VERSION), ext);
		if (ext && !egl_display_extensions)
			egl_display_extensions = strdup(ext);
	}
	return ret;
}

static EGLBoolean gl_choose_config(EGLDisplay dpy, const EGLint *attribs, EGLConfig *configs,
				   EGLint size, EGLint *count)
{
	EGLBoolean ret = eglChooseConfig(dpy, attribs, configs, size, count);

	if (!ret || (count && !*count)) {
		host_log("gx: gl: eglChooseConfig found nothing (%#x) for", ret ? 0 : eglGetError());
		for (int i = 0; attribs && attribs[i] != EGL_NONE && i < 40; i += 2)
			host_log(" %#x=%#x", attribs[i], attribs[i + 1]);
		host_log("\n");
	}
	return ret;
}

static EGLContext gl_create_context(EGLDisplay dpy, EGLConfig config, EGLContext share,
				    const EGLint *attribs)
{
	EGLContext ret = eglCreateContext(dpy, config, share, attribs);

	/* EGL 1.5's robustness attributes (what ANGLE asks with), which a driver
	 * of EGL 1.4 refuses (OunceVK): the same in EGL_EXT_create_context_robustness's
	 * words. Without them ANGLE settled for less than OpenGL ES 3, and
	 * Chromium, which wants that, went without its GPU features. */
	if (ret == EGL_NO_CONTEXT && attribs) {
		EGLint fixed[64];
		int n = 0, changed = 0;

		for (int i = 0; attribs[i] != EGL_NONE && n + 3 < 64; i += 2) {
			EGLint name = attribs[i];

			if (name == 0x31BD) {          /* EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY */
				name = 0x3138;         /* ..._EXT */
				changed = 1;
			} else if (name == 0x31B2) {   /* EGL_CONTEXT_OPENGL_ROBUST_ACCESS */
				name = 0x30BF;         /* EGL_CONTEXT_OPENGL_ROBUST_ACCESS_EXT */
				changed = 1;
			}
			fixed[n++] = name;
			fixed[n++] = attribs[i + 1];
		}
		fixed[n] = EGL_NONE;
		if (changed) {
			ret = eglCreateContext(dpy, config, share, fixed);
			host_log("gx: gl: eglCreateContext again with EGL_EXT_create_context_robustness: %s\n",
				 ret == EGL_NO_CONTEXT ? "refused too" : "made");
		}
	}
	if (ret != EGL_NO_CONTEXT)
		host_log("gx: gl: context %p made (shares %p)\n", ret, share);
	if (ret == EGL_NO_CONTEXT) {
		host_log("gx: gl: eglCreateContext failed (%#x) for", eglGetError());
		for (int i = 0; attribs && attribs[i] != EGL_NONE && i < 40; i += 2)
			host_log(" %#x=%#x", attribs[i], attribs[i + 1]);
		host_log("\n");
	}
	return ret;
}

static void pr_forget(EGLContext c);

static EGLBoolean gl_destroy_context(EGLDisplay dpy, EGLContext context)
{
	host_log("gx: gl: context %p destroyed\n", context);
	pr_forget(context);
	return eglDestroyContext(dpy, context);
}

static EGLSurface gl_create_pbuffer_surface(EGLDisplay dpy, EGLConfig config, const EGLint *attribs)
{
	EGLSurface ret = eglCreatePbufferSurface(dpy, config, attribs);

	if (ret == EGL_NO_SURFACE)
		host_log("gx: gl: eglCreatePbufferSurface failed (%#x)\n", eglGetError());
	return ret;
}

static EGLBoolean gl_make_current(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext context)
{
	static int said, failures;
	EGLBoolean ret = glwin_make_current(dpy, draw, read, context) > 0;

	if (!ret && failures++ < 8) {
		host_log("gx: gl: eglMakeCurrent failed (%#x), surface %p, context %p\n",
			 eglGetError(), draw, context);
	} else if (ret && context != EGL_NO_CONTEXT && !said) {
		said = 1;
		host_log("gx: gl: %s, %s\n", (const char *)glGetString(GL_RENDERER),
			 (const char *)glGetString(GL_VERSION));
	}
	return ret;
}

/* The driver would call the guest's function from the host's side of things,
 * which cannot be done (see gx_hostcall): it gets no messages. */
static void gl_debug_message_callback(void *callback, const void *param)
{
}

/*
 * The sample counts of a format, which ANGLE asks of every format it knows
 * when it starts. OunceVK (Zink over NVK, the Switch 2's) ended the process
 * in there (traced: the last call of the log, in a run of them), so they are
 * not asked of it: none, which GLES allows (no multisampling), and Chromium
 * does without. Anything else asked goes to the driver, said in the log
 * first while the calls are traced.
 */
#ifdef __SWITCH2__
#define GX_GL_SAMPLES 0x80A9
#define GX_GL_NUM_SAMPLE_COUNTS 0x9380

static void gl_get_internalformativ(GLenum target, GLenum internalformat, GLenum pname,
				    GLsizei count, GLint *params)
{
	extern volatile int gx_hostcall_tracing;
	void (*real)(GLenum, GLenum, GLenum, GLsizei, GLint *) =
		(void (*)(GLenum, GLenum, GLenum, GLsizei, GLint *))eglGetProcAddress("glGetInternalformativ");

	/* One count, 4: what OpenGL ES 3 asks at least (GL_MAX_SAMPLES), and
	 * the GPU has. With none, ANGLE offered only OpenGL ES 2, which
	 * Chromium refused ("eglCreateContext ES 3.0 failed"). */
	if (pname == GX_GL_NUM_SAMPLE_COUNTS) {
		if (count > 0 && params)
			params[0] = 1;
		return;
	}
	if (pname == GX_GL_SAMPLES) {
		if (count > 0 && params)
			params[0] = 4;
		return;
	}
	if (gx_hostcall_tracing)
		host_log("gx: gl: glGetInternalformativ(%#x, %#x, %#x, %d)\n", target, internalformat,
			 pname, count);
	if (real)
		real(target, internalformat, pname, count, params);
}
#endif

/* Textures of 32 MB or more: the GPU's memory comes out of the host's heap
 * in one piece, which a heap in pieces may not have although it has as much
 * in all; when the driver refuses one, the browser's GPU context is lost and
 * it dies. Said, to know what asked. */
void glTexStorage2D(GLenum, GLsizei, GLenum, GLsizei, GLsizei);

static void big_texture(const char *what, int w, int h)
{
	static int said;

	if ((uint64_t)w * h * 4 >= (32UL << 20) && said < 20 && ++said)
		host_log("gx: gl: %s of %dx%d (%lu MB)\n", what, w, h,
			 (unsigned long)((uint64_t)w * h * 4 >> 20));
}

static void gl_tex_storage_2d(GLenum target, GLsizei levels, GLenum format, GLsizei w, GLsizei h)
{
	big_texture("texture", w, h);
	glTexStorage2D(target, levels, format, w, h);
}

static void gl_tex_image_2d(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h,
			    GLint border, GLenum format, GLenum type, const void *pixels)
{
	if (!level)
		big_texture("image", w, h);
	glTexImage2D(target, level, internal, w, h, border, format, type, pixels);
}

/* ---------- the processor's speed ---------- */

/*
 * The console's processor goes about twice as fast in its boost mode (the
 * system's "fast load"), which throttles the GPU meanwhile: while the browser
 * starts (STARTUP_BOOST_NS at most) and while a page loads (PAGE_BOOST_NS at
 * most a page), which is mostly work for the processor, and not otherwise.
 */
#define STARTUP_BOOST_NS 40000000000ULL
#define PAGE_BOOST_NS 20000000000ULL

static volatile u64 startup_until, page_until;   /* host_now_ns() */
static volatile u64 last_input_ns;
/* While the user does something, and for this long after: it was measured
 * (2 Dec) that the boost makes JavaScript 40% faster and pages load in two
 * thirds of the time, the GPU keeping 60 pictures a second. A page only
 * read, a video only watched: the usual speed (heat, the battery). */
#define INPUT_BOOST_NS 10000000000ULL

/* A page loaded ends the start's boost too: the browser has started. */
void host_busy(int on)
{
	page_until = on ? host_now_ns() + PAGE_BOOST_NS : 0;
	if (!on)
		startup_until = 0;
}

static int guest_is_chromium;   /* defined below, with the launch */

/*
 * Firefox says nothing of its pages loading (that was Chromium's DevTools): it
 * is busy when the main thread of one of its processes is, which is where
 * pages load and where extensions start (uBlock Origin compiling its lists).
 * For BUSY_BOOST_NS at most in a row: the boost throttles the GPU, and a game
 * in a page keeps its main thread busy for as long as it runs.
 */
#define BUSY_BOOST_NS 45000000000ULL
#define BUSY_LINGER_NS 2000000000ULL

static int firefox_busy(u64 now)
{
	static u64 last, was[GX_MAX_PROCS], busy_since, busy_until;
	int busy = 0;

	if (guest_is_chromium)
		return 0;
	if (now - last < 200000000ULL)
		return now < busy_until;
	for (int i = 0; i < GX_MAX_PROCS; i++) {
		struct gx_thread *t = gx_procs[i].used && !gx_procs[i].dead ? gx_procs[i].main : NULL;
		u64 cpu = t && t->host_id ? host_thread_cpu_ns(t->host_id) : 0;

		/* More than half of the time since the last look. */
		if (last && cpu > was[i] && (cpu - was[i]) * 2 > now - last)
			busy = 1;
		was[i] = cpu;
	}
	last = now;
	if (busy) {
		if (!busy_since)
			busy_since = now;
		if (now - busy_since < BUSY_BOOST_NS)
			busy_until = now + BUSY_LINGER_NS;
	} else if (now >= busy_until) {
		busy_since = 0;
	}
	return now < busy_until;
}

/* The boost as it should be now: from host_tick(), without a thread of its
 * own (the process's threads run out, see log_tick()). */
static void boost_tick(void)
{
	static int boosted, broken;
	int forced;
	u64 now = host_now_ns();
	int want = firefox_busy(now) || now < startup_until || now < page_until ||
		   (last_input_ns && now - last_input_ns < INPUT_BOOST_NS);

	/* GX_BOOST=always or never (trials). */
	{
		const char *b = getenv("GX_BOOST");

		forced = !b ? -1 : !strcmp(b, "always") ? 1 : !strcmp(b, "never") ? 0 : -1;
	}
	if (forced >= 0)
		want = forced;

	if (broken || want == boosted)
		return;
	Result rc = appletSetCpuBoostMode(want ? ApmCpuBoostMode_FastLoad : ApmCpuBoostMode_Normal);

	if (R_FAILED(rc)) {
		host_log("gx: no boost for the processor (%#x)\n", rc);
		broken = 1;
		return;
	}
	boosted = want;
	host_log("gx: processor %s\n", want ? "boosted" : "at its usual speed");
}

static void booster_start(void)
{
	startup_until = host_now_ns() + STARTUP_BOOST_NS;
	boost_tick();
}

/* What runs now and then without a thread of its own: from host_input(),
 * which the browser's loop calls every few milliseconds. */
static void host_tick(void)
{
	static u64 last_log, last_boost;
	u64 now = host_now_ns();

	if (now - last_log > 20000000ULL && !log_threaded) {
		last_log = now;
		log_tick();
	}
	if (now - last_boost > 200000000ULL) {
		last_boost = now;
		boost_tick();
		/* GX_TRACE_AFTER=<s>: every syscall traced (-t) from then on,
		 * for what comes before a death that says nothing. */
		{
			static u64 trace_at;
			static int trace_done;
			const char *after = getenv("GX_TRACE_AFTER");

			if (after && !trace_done) {
				if (!trace_at)
					trace_at = now + (u64)atoi(after) * 1000000000ULL;
				else if (now >= trace_at) {
					trace_done = 1;
					gx_trace = 1;
					host_log("gx: every syscall traced from now (GX_TRACE_AFTER)\n");
				}
			}
		}
	}
}

/* ---------- host functions for the guest: sound ---------- */

/*
 * What the guest's libasound (guest/asound.c) plays goes to the console's
 * audio output: 48000 frames a second of two samples of 16 bits, which is
 * also what a browser asks for. The guest's thread leaves the frames in a
 * ring; a thread of ours hands them to the system a chunk at a time, keeping
 * a couple of chunks ahead of what is being played.
 */
#define AUDIO_RING 16384                /* frames: a third of a second, each stream */
#define AUDIO_CHUNK 1024                /* frames: a page of memory, as the system wants */
#define AUDIO_CHUNKS 4
#define AUDIO_AHEAD 3
/*
 * Streams played at once, mixed here: a browser opens one for a page's
 * WebAudio and others for its <audio> and <video>, each its own. With one
 * only, the second was refused, and Chromium played nothing of it (a voice
 * message on Discord, whose page holds an AudioContext).
 */
#define AUDIO_STREAMS 8

static Mutex audio_lock;
static struct audio_stream {
	int used;
	u64 written, taken;             /* frames into the ring, and out of it */
	s16 ring[AUDIO_RING * 2];
} audio_streams[AUDIO_STREAMS];
static volatile int audio_pending;      /* chunks the system has and has not played */
static int audio_started;

/*
 * While sound is heard (a video, music), the system is told media is
 * playing: it then neither dims the screen nor goes to sleep for want of
 * buttons pressed, as it did in the middle of a video. Ten seconds of
 * silence and it may again.
 */
#define MEDIA_QUIET_NS 10000000000ULL

static void media_playing(int heard)
{
	static u64 last_heard;
	static int said;
	u64 now = armTicksToNs(armGetSystemTick());

	if (heard)
		last_heard = now;
	int playing = last_heard && now - last_heard < MEDIA_QUIET_NS;

	if (playing != said) {
		said = playing;
		appletSetMediaPlaybackState(playing);
		host_log("gx: sound: %s\n", playing ? "media playing, no sleep" : "quiet, sleep allowed");
	}
}

static void audio_feed(void *arg)
{
	static AudioOutBuffer buffers[AUDIO_CHUNKS];
	static s32 mix[AUDIO_CHUNK * 2];
	AudioOutBuffer *released;
	u32 count;
	int next = 0;

	for (int i = 0; i < AUDIO_CHUNKS; i++)
		buffers[i].buffer = aligned_alloc(0x1000, AUDIO_CHUNK * 4);
	for (;;) {
		u64 have = 0;
		s16 *out = buffers[next].buffer;

		count = 0;
		media_playing(0);
		if (audio_pending && R_SUCCEEDED(audoutGetReleasedAudioOutBuffer(&released, &count)))
			audio_pending -= count;
		mutexLock(&audio_lock);
		for (int s = 0; s < AUDIO_STREAMS; s++)
			if (audio_streams[s].used && audio_streams[s].written - audio_streams[s].taken > have)
				have = audio_streams[s].written - audio_streams[s].taken;
		/* A whole chunk, or what there is when nothing else is left to
		 * play (the end of a sound). */
		if (!out || !(have >= AUDIO_CHUNK || (have && !audio_pending))) {
			mutexUnlock(&audio_lock);
			svcSleepThread(2000000ULL);
			continue;
		}
		if (have > AUDIO_CHUNK)
			have = AUDIO_CHUNK;
		/* Every stream's frames added up; one with fewer than the others
		 * gives what it has (it is late, or ending). */
		memset(mix, 0, have * 8);
		for (int s = 0; s < AUDIO_STREAMS; s++) {
			struct audio_stream *st = &audio_streams[s];
			u64 n = st->used ? st->written - st->taken : 0;

			if (n > have)
				n = have;
			for (u64 i = 0; i < n; i++) {
				const s16 *f = st->ring + (st->taken + i) % AUDIO_RING * 2;

				mix[i * 2] += f[0];
				mix[i * 2 + 1] += f[1];
			}
			st->taken += n;
		}
		mutexUnlock(&audio_lock);
		/* The overlay's Sound volume (overlay.c's Settings). */
		{
			int volume = overlay_settings()->volume;

			if (volume != 100)
				for (u64 i = 0; i < have * 2; i++)
					mix[i] = mix[i] * volume / 100;
		}
		for (u64 i = 0; i < have * 2; i++)
			out[i] = mix[i] > 32767 ? 32767 : mix[i] < -32768 ? -32768 : (s16)mix[i];
		memset(out + have * 2, 0, (AUDIO_CHUNK - have) * 4);
		{
			/* Heard: not all but silence (a stream kept open plays zeros). */
			int heard = 0;

			for (u64 i = 0; i < have * 2 && !heard; i += 16)
				heard = out[i] > 64 || out[i] < -64;
			if (heard)
				media_playing(1);
		}

		buffers[next].next = NULL;
		buffers[next].buffer_size = AUDIO_CHUNK * 4;
		buffers[next].data_size = have * 4;   /* short, it plays short: padded with silence, it made holes */
		buffers[next].data_offset = 0;
		if (R_FAILED(audoutAppendAudioOutBuffer(&buffers[next]))) {
			svcSleepThread(10000000ULL);
			continue;
		}
		audio_pending++;
		next = (next + 1) % AUDIO_CHUNKS;
		while (audio_pending >= AUDIO_AHEAD) {
			count = 0;
			if (R_FAILED(audoutWaitPlayFinish(&released, &count, 100000000ULL)))
				break;
			audio_pending -= count;
		}
	}
}

/* A stream, by its number (gx_audio_stream_open()'s), or -1. */
static long gx_audio_stream_open(long rate, long channels)
{
	static Thread thread;
	Result rc = 0;
	long id = -1;

	if (rate != 48000 || channels != 2) {
		host_log("gx: audio: %ld Hz on %ld channels is not what the console plays\n", rate, channels);
		return -1;
	}
	mutexLock(&audio_lock);
	if (!audio_started) {
		rc = audoutInitialize();
		if (R_SUCCEEDED(rc))
			rc = audoutStartAudioOut();
		if (R_SUCCEEDED(rc))
			rc = threadCreate(&thread, audio_feed, NULL, NULL, 0x8000, 0x2B, -2);
		if (R_SUCCEEDED(rc)) {
			svcSetThreadCoreMask(thread.handle, -3, cores);
			know_thread(thread.handle, "audio");
			keep_thread(&thread);
			rc = threadStart(&thread);
		}
		audio_started = R_SUCCEEDED(rc);
	}
	for (int s = 0; s < AUDIO_STREAMS && audio_started && id < 0; s++)
		if (!audio_streams[s].used) {
			audio_streams[s].used = 1;
			audio_streams[s].written = audio_streams[s].taken = 0;
			id = s;
		}
	mutexUnlock(&audio_lock);
	if (R_FAILED(rc))
		host_log("gx: audio: no output (%#x)\n", rc);
	else if (id < 0)
		host_log("gx: audio: no stream left (%d playing)\n", AUDIO_STREAMS);
	else
		host_log("gx: audio: stream %ld playing\n", id);
	return id;
}

static long gx_audio_stream_write(long id, const s16 *frames, long count)
{
	struct audio_stream *st;
	u64 room;

	if (id < 0 || id >= AUDIO_STREAMS)
		return -1;
	st = &audio_streams[id];
	mutexLock(&audio_lock);
	room = AUDIO_RING - (st->written - st->taken);
	if ((u64)count > room)
		count = room;
	for (long i = 0; i < count; i++)
		memcpy(st->ring + (st->written + i) % AUDIO_RING * 2, frames + i * 2, 4);
	st->written += count;
	mutexUnlock(&audio_lock);
	return count;
}

/*
 * A stream's frames not played yet: in its ring, and in the chunks the system
 * has (shared by all). id + AUDIO_RING_ONLY: in its ring only (what
 * guest/asound.c says there is room for).
 */
#define AUDIO_RING_ONLY 1000
static long gx_audio_stream_queued(long id)
{
	long queued;
	int ring_only = id >= AUDIO_RING_ONLY;

	if (ring_only)
		id -= AUDIO_RING_ONLY;
	if (id < 0 || id >= AUDIO_STREAMS)
		return 0;
	mutexLock(&audio_lock);
	queued = (long)(audio_streams[id].written - audio_streams[id].taken) +
		 (ring_only ? 0 : (long)audio_pending * AUDIO_CHUNK);
	mutexUnlock(&audio_lock);
	return queued;
}

/* What is not played yet is not to be: the ring is emptied, the chunks the
 * system has are short enough to let them go. */
static void gx_audio_stream_drop(long id)
{
	if (id < 0 || id >= AUDIO_STREAMS)
		return;
	mutexLock(&audio_lock);
	audio_streams[id].taken = audio_streams[id].written;
	mutexUnlock(&audio_lock);
}

static void gx_audio_stream_close(long id)
{
	if (id < 0 || id >= AUDIO_STREAMS)
		return;
	mutexLock(&audio_lock);
	audio_streams[id].taken = audio_streams[id].written;
	audio_streams[id].used = 0;
	mutexUnlock(&audio_lock);
	host_log("gx: audio: stream %ld closed\n", id);
}

/*
 * The microphone: the console's own ("BuiltInHeadset" for audin:u, which the
 * game's process may open: Mario Kart World's does), 48 kHz, two channels of
 * 16 bits. A thread takes it 10 ms at a time into a ring of a second, which
 * the guest's libasound reads (snd_pcm_readi() of a capture stream: Firefox's
 * getUserMedia). One reader at a time; nothing is heard until it opens.
 */
#define CAPTURE_RING 48000
#define CAPTURE_CHUNK 480      /* frames: 10 ms */
#define CAPTURE_BUFFERS 8      /* 80 ms ahead: 40 were short when Firefox was busy */

static Mutex capture_lock;
static s16 capture_ring[CAPTURE_RING * 2];
static u64 capture_written, capture_taken;
static volatile int capture_on;
static Thread capture_thread;

static void capture_feed(void *arg)
{
	static s16 pcm[CAPTURE_BUFFERS][0x1000 / 2] __attribute__((aligned(0x1000)));
	static AudioInBuffer buf[CAPTURE_BUFFERS];
	int quiet = 0;

	(void)arg;
	for (int b = 0; b < CAPTURE_BUFFERS; b++) {
		buf[b].next = NULL;
		buf[b].buffer = pcm[b];
		buf[b].buffer_size = sizeof(pcm[b]);
		buf[b].data_size = CAPTURE_CHUNK * 4;
		buf[b].data_offset = 0;
		audinAppendAudioInBuffer(&buf[b]);
	}
	while (capture_on) {
		AudioInBuffer *done = NULL;
		u32 released = 0;

		if (R_FAILED(audinWaitCaptureFinish(&done, &released, 100000000ULL)) || !done) {
			if (++quiet == 20)
				host_log("gx: microphone: nothing for 2 s\n");
			continue;
		}
		quiet = 0;
		mutexLock(&capture_lock);
		{
			u64 frames = done->data_size / 4;
			const s16 *in = (const s16 *)done->buffer;
			/* The overlay's Microphone volume; turned off while a page
			 * listens, silence. */
			int gain = overlay_settings()->microphone ? overlay_settings()->mic_volume : 0;

			for (u64 i = 0; i < frames; i++) {
				s16 *f = capture_ring + (capture_written + i) % CAPTURE_RING * 2;

				for (int c = 0; c < 2; c++) {
					int v = in[i * 2 + c] * gain / 100;

					f[c] = v > 32767 ? 32767 : v < -32768 ? -32768 : (s16)v;
				}
			}
			capture_written += frames;
			if (capture_written - capture_taken > CAPTURE_RING)
				capture_taken = capture_written - CAPTURE_RING;   /* not read in time: the oldest go */
		}
		mutexUnlock(&capture_lock);
		audinAppendAudioInBuffer(done);
	}
}

/* 0, or -1 if there is no microphone (or it is in use). */
static long gx_audio_capture_open(long rate, long channels)
{
	Result rc;

	(void)rate;
	(void)channels;
	if (capture_on)
		return -1;
	/* Turned off in the overlay: pages are told there is no microphone. */
	if (!overlay_settings()->microphone) {
		host_log("gx: microphone: off in the settings\n");
		return -1;
	}
	rc = audinInitialize();
	if (R_SUCCEEDED(rc))
		rc = audinStartAudioIn();
	if (R_FAILED(rc)) {
		host_log("gx: microphone: not there (%#x)\n", rc);
		audinExit();
		return -1;
	}
	mutexLock(&capture_lock);
	capture_written = capture_taken = 0;
	mutexUnlock(&capture_lock);
	capture_on = 1;
	rc = threadCreate(&capture_thread, capture_feed, NULL, NULL, 0x8000, 0x28, -2);
	if (R_SUCCEEDED(rc)) {
		know_thread(capture_thread.handle, "microphone");
		keep_thread(&capture_thread);
		rc = threadStart(&capture_thread);
	}
	if (R_FAILED(rc)) {
		capture_on = 0;
		audinStopAudioIn();
		audinExit();
		return -1;
	}
	overlay_badge_on(1);   /* a page listens: the badge in the corner */
	host_log("gx: microphone: on (%u Hz, %u channels)\n", audinGetSampleRate(), audinGetChannelCount());
	return 0;
}

/* Frames there to be read. */
static long gx_audio_capture_avail(void)
{
	long n;

	mutexLock(&capture_lock);
	n = (long)(capture_written - capture_taken);
	mutexUnlock(&capture_lock);
	return n;
}

/* Up to count frames (two samples of 16 bits each) into frames: how many. */
static long gx_audio_capture_read(s16 *frames, long count)
{
	long n;

	mutexLock(&capture_lock);
	n = (long)(capture_written - capture_taken);
	if (n > count)
		n = count;
	for (long i = 0; i < n; i++) {
		const s16 *f = capture_ring + (capture_taken + i) % CAPTURE_RING * 2;

		frames[i * 2] = f[0];
		frames[i * 2 + 1] = f[1];
	}
	capture_taken += n;
	mutexUnlock(&capture_lock);
	return n;
}

static void gx_audio_capture_close(void)
{
	if (!capture_on)
		return;
	capture_on = 0;
	threadWaitForExit(&capture_thread);
	threadClose(&capture_thread);
	memset(&capture_thread, 0, sizeof(capture_thread));   /* closed (loader_exit()) */
	audinStopAudioIn();
	audinExit();
	overlay_badge_on(0);
	host_log("gx: microphone: off\n");
}

/* The one stream of a guest libasound from before there were several. */
static long audio_legacy = -1;

static long gx_audio_open(long rate, long channels)
{
	if (audio_legacy < 0)
		audio_legacy = gx_audio_stream_open(rate, channels);
	return audio_legacy < 0 ? -1 : 0;
}

static long gx_audio_write(const s16 *frames, long count)
{
	return gx_audio_stream_write(audio_legacy, frames, count);
}

static long gx_audio_queued(void)
{
	return gx_audio_stream_queued(audio_legacy);
}

static void gx_audio_drop(void)
{
	gx_audio_stream_drop(audio_legacy);
}

static void gx_audio_close(void)
{
	/* The old libasound closes at each snd_pcm_close() and opens again
	 * with its next stream: the stream stays, emptied. */
	gx_audio_stream_drop(audio_legacy);
}

/*
 * GX_GL_FLUSH_FBO=1 (a trial): the work queued for one framebuffer flushed
 * before another is bound. Firefox's WebRender draws a gradient into a
 * texture, then binds a page's tile and reads it there: in some tiles the
 * first gradient read was missing, as if the reading came before the drawing
 * was done.
 */
static void (*real_bind_framebuffer)(GLenum, GLuint);

static int gl_fbo_finish;   /* GX_GL_FLUSH_FBO=2: glFinish(), waiting for the work */

static void gl_bind_framebuffer_flushed(GLenum target, GLuint framebuffer)
{
	if (gl_fbo_finish)
		glFinish();
	else
		glFlush();
	real_bind_framebuffer(target, framebuffer);
}

/*
 * GX_GL_NO_INVALIDATE=1 (a trial): what the guest says it no longer needs of a
 * framebuffer is kept all the same. With zink, a gradient WebRender drew into
 * its cache in one frame was missing from the tiles that used it in the next.
 */
static void gl_invalidate_nothing(GLenum target, GLsizei count, const GLenum *attachments)
{
	(void)target;
	(void)count;
	(void)attachments;
}

static void gl_invalidate_sub_nothing(GLenum target, GLsizei count, const GLenum *attachments, GLint x, GLint y,
				      GLsizei width, GLsizei height)
{
	(void)target;
	(void)count;
	(void)attachments;
	(void)x;
	(void)y;
	(void)width;
	(void)height;
}

/*
 * GX_GL_CHECK=1 (a trial): the driver's errors after the calls WebRender
 * draws with, and the framebuffer's state then. Parts of gradients were
 * missing from some of its tiles, with zink.
 */
static void (*real_draw_elements_instanced)(GLenum, GLsizei, GLenum, const void *, GLsizei);
static void (*real_draw_arrays)(GLenum, GLint, GLsizei);
static void (*real_draw_elements)(GLenum, GLsizei, GLenum, const void *);
static void (*real_blit_framebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
static void (*real_copy_tex_sub_image_2d)(GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei);
static void (*real_copy_image_sub_data)(GLuint, GLenum, GLint, GLint, GLint, GLint, GLuint, GLenum, GLint, GLint,
					GLint, GLint, GLsizei, GLsizei, GLsizei);
static void (*real_framebuffer_texture_2d)(GLenum, GLenum, GLenum, GLuint, GLint);
static void (*real_framebuffer_texture_layer)(GLenum, GLenum, GLuint, GLint, GLint);

static void gl_check(const char *what)
{
	static int said;
	GLenum err = glGetError();

	if (err != GL_NO_ERROR && said < 60) {
		GLint fb = 0;
		GLenum status;

		said++;
		glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
		status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
		host_log("gx: gl: %s: error %#x (draw framebuffer %d, status %#x)\n", what, err, fb, status);
	}
}

static void gl_draw_elements_instanced_checked(GLenum mode, GLsizei count, GLenum type, const void *idx, GLsizei n)
{
	real_draw_elements_instanced(mode, count, type, idx, n);
	gl_check("glDrawElementsInstanced");
}

static void gl_draw_arrays_checked(GLenum mode, GLint first, GLsizei count)
{
	real_draw_arrays(mode, first, count);
	gl_check("glDrawArrays");
}

static void gl_draw_elements_checked(GLenum mode, GLsizei count, GLenum type, const void *idx)
{
	real_draw_elements(mode, count, type, idx);
	gl_check("glDrawElements");
}

static void gl_blit_framebuffer_checked(GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint g, GLint h,
					GLbitfield mask, GLenum filter)
{
	real_blit_framebuffer(a, b, c, d, e, f, g, h, mask, filter);
	gl_check("glBlitFramebuffer");
}

static void gl_copy_tex_sub_image_2d_checked(GLenum t, GLint l, GLint x0, GLint y0, GLint x, GLint y, GLsizei w,
					     GLsizei h)
{
	real_copy_tex_sub_image_2d(t, l, x0, y0, x, y, w, h);
	gl_check("glCopyTexSubImage2D");
}

static void gl_copy_image_sub_data_checked(GLuint a, GLenum b, GLint c, GLint d, GLint e, GLint f, GLuint g, GLenum h,
					   GLint i, GLint j, GLint k, GLint l, GLsizei m, GLsizei n, GLsizei o)
{
	real_copy_image_sub_data(a, b, c, d, e, f, g, h, i, j, k, l, m, n, o);
	gl_check("glCopyImageSubData");
}

static void gl_framebuffer_texture_2d_checked(GLenum t, GLenum a, GLenum tt, GLuint tex, GLint l)
{
	real_framebuffer_texture_2d(t, a, tt, tex, l);
	gl_check("glFramebufferTexture2D");
}

static void gl_framebuffer_texture_layer_checked(GLenum t, GLenum a, GLuint tex, GLint l, GLint layer)
{
	real_framebuffer_texture_layer(t, a, tex, l, layer);
	gl_check("glFramebufferTextureLayer");
}

/*
 * GX_GL_CLEAR_FLUSH=1|2 (a trial): a clear done at once (glFlush, or glFinish
 * with 2), before what is drawn after it. With zink, the first gradient
 * WebRender drew in some of its tiles was missing.
 */
static void (*real_clear)(GLbitfield);
static int gl_clear_finish;

static void gl_clear_flushed(GLbitfield mask)
{
	real_clear(mask);
	if (gl_clear_finish)
		glFinish();
	else
		glFlush();
}

/*
 * GX_GL_NO_SCISSOR=1 (a trial): the scissor test never on. With zink, the
 * first gradient WebRender drew in some of its tiles was missing, as if cut
 * away by a scissor placed for another framebuffer's height.
 */
static void (*real_enable)(GLenum);

static void gl_enable_no_scissor(GLenum cap)
{
	if (cap == GL_SCISSOR_TEST)
		glDisable(GL_SCISSOR_TEST);
	else
		real_enable(cap);
}

/*
 * GX_GL_LOG_FRAME=<n> (a trial): the calls that say where and what is drawn,
 * logged from the n-th picture shown to the one after: which framebuffer,
 * viewport, scissor, clear, program and draw.
 */
static unsigned gl_log_from;
static void (*lg_bind_framebuffer)(GLenum, GLuint);
static void (*lg_viewport)(GLint, GLint, GLsizei, GLsizei);
static void (*lg_scissor)(GLint, GLint, GLsizei, GLsizei);
static void (*lg_clear)(GLbitfield);
static void (*lg_use_program)(GLuint);
static void (*lg_draw_elements_instanced)(GLenum, GLsizei, GLenum, const void *, GLsizei);
static void (*lg_draw_elements)(GLenum, GLsizei, GLenum, const void *);
static void (*lg_draw_arrays)(GLenum, GLint, GLsizei);
static void (*lg_enable)(GLenum);
static void (*lg_disable)(GLenum);
static void (*lg_framebuffer_texture_2d)(GLenum, GLenum, GLenum, GLuint, GLint);
static void (*lg_framebuffer_texture_layer)(GLenum, GLenum, GLuint, GLint, GLint);
static void (*lg_bind_texture)(GLenum, GLuint);
static void (*lg_blit_framebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);

static int gl_logging(void)
{
	unsigned f = gl_swaps;

	static int lines;

	return gl_log_from && f >= gl_log_from && f <= gl_log_from + 40 && lines++ < 8000;
}

static void lw_bind_framebuffer(GLenum t, GLuint fb)
{
	if (gl_logging())
		host_log("gl: bind fb %u (target %#x)\n", fb, t);
	lg_bind_framebuffer(t, fb);
}

static void lw_viewport(GLint x, GLint y, GLsizei w, GLsizei h)
{
	if (gl_logging())
		host_log("gl: viewport %d %d %d %d\n", x, y, w, h);
	lg_viewport(x, y, w, h);
}

static void lw_scissor(GLint x, GLint y, GLsizei w, GLsizei h)
{
	if (gl_logging())
		host_log("gl: scissor %d %d %d %d\n", x, y, w, h);
	lg_scissor(x, y, w, h);
}

static void lw_clear(GLbitfield m)
{
	if (gl_logging())
		host_log("gl: clear %#x\n", m);
	lg_clear(m);
}

static void lw_use_program(GLuint p)
{
	if (gl_logging())
		host_log("gl: program %u\n", p);
	lg_use_program(p);
}

static void lw_draw_elements_instanced(GLenum mode, GLsizei count, GLenum type, const void *idx, GLsizei n)
{
	if (gl_logging())
		host_log("gl: draw instanced %d x %d\n", count, n);
	lg_draw_elements_instanced(mode, count, type, idx, n);
}

static void lw_draw_elements(GLenum mode, GLsizei count, GLenum type, const void *idx)
{
	if (gl_logging())
		host_log("gl: draw elements %d\n", count);
	lg_draw_elements(mode, count, type, idx);
}

static void lw_draw_arrays(GLenum mode, GLint first, GLsizei count)
{
	if (gl_logging())
		host_log("gl: draw arrays %d %d\n", first, count);
	lg_draw_arrays(mode, first, count);
}

static void lw_enable(GLenum c)
{
	if (gl_logging())
		host_log("gl: enable %#x\n", c);
	lg_enable(c);
}

static void lw_disable(GLenum c)
{
	if (gl_logging())
		host_log("gl: disable %#x\n", c);
	lg_disable(c);
}

static void lw_framebuffer_texture_2d(GLenum t, GLenum a, GLenum tt, GLuint tex, GLint l)
{
	if (gl_logging())
		host_log("gl: fb texture %u (attachment %#x, target %#x)\n", tex, a, tt);
	lg_framebuffer_texture_2d(t, a, tt, tex, l);
}

static void lw_framebuffer_texture_layer(GLenum t, GLenum a, GLuint tex, GLint l, GLint layer)
{
	if (gl_logging())
		host_log("gl: fb texture %u layer %d\n", tex, layer);
	lg_framebuffer_texture_layer(t, a, tex, l, layer);
}

static void lw_bind_texture(GLenum t, GLuint tex)
{
	if (gl_logging())
		host_log("gl: texture %u (target %#x)\n", tex, t);
	lg_bind_texture(t, tex);
}

static void lw_blit_framebuffer(GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint g, GLint h, GLbitfield m,
				GLenum filter)
{
	if (gl_logging())
		host_log("gl: blit %d %d %d %d -> %d %d %d %d\n", a, b, c, d, e, f, g, h);
	lg_blit_framebuffer(a, b, c, d, e, f, g, h, m, filter);
}

/*
 * GX_GL_DRAW_TWICE=1 (a trial): every instanced draw without blending made
 * twice. WebRender asked zink for its tiles' gradients and some never
 * appeared: what the depth test lets through the second time is what the
 * first one lost.
 */
static void (*dt_draw_elements_instanced)(GLenum, GLsizei, GLenum, const void *, GLsizei);
static void (*dt_enable)(GLenum);
static void (*dt_disable)(GLenum);
static int dt_blend;

static void dtw_enable(GLenum c)
{
	if (c == GL_BLEND)
		dt_blend = 1;
	dt_enable(c);
}

static void dtw_disable(GLenum c)
{
	if (c == GL_BLEND)
		dt_blend = 0;
	dt_disable(c);
}

static void dtw_draw_elements_instanced(GLenum mode, GLsizei count, GLenum type, const void *idx, GLsizei n)
{
	dt_draw_elements_instanced(mode, count, type, idx, n);
	if (!dt_blend)
		dt_draw_elements_instanced(mode, count, type, idx, n);
}

/*
 * The depth formats a guest asks for, said once each; GX_GL_DEPTH24=1 (a
 * trial) makes a 16-bit depth buffer a 24-bit one. WebRender draws opaque
 * things front to back with a depth each, the backmost nearly at the clear
 * value: rounded to 16 bits it was the clear value, and "less than" turned
 * it away (the first gradient of some tiles, missing with zink).
 */
static void (*dp_renderbuffer_storage)(GLenum, GLenum, GLsizei, GLsizei);
static void (*dp_renderbuffer_storage_ms)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
static void (*dp_tex_storage_2d)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
static int dp_upgrade;

static GLenum depth_format(const char *what, GLenum format)
{
	static GLenum said[8];
	int known = 0;

	for (int i = 0; i < 8 && said[i]; i++)
		known |= said[i] == format;
	if (!known && (format == 0x81A5 || format == 0x81A6 || format == 0x81A7 || format == 0x88F0 ||
		       format == 0x8CAC || format == 0x8CAD || format == 0x1902)) {
		for (int i = 0; i < 8; i++)
			if (!said[i]) {
				said[i] = format;
				break;
			}
		host_log("gx: gl: %s with depth format %#x%s\n", what, format,
			 dp_upgrade && format == 0x81A5 ? ", made 24 bits" : "");
	}
	/* GX_GL_DEPTH24=f: any 16 or 24-bit depth made a 32-bit float one. */
	if (dp_upgrade && getenv("GX_GL_DEPTH24")[0] == 'f' && (format == 0x81A5 || format == 0x81A6))
		return 0x8CAC;   /* DEPTH_COMPONENT32F */
	return dp_upgrade && format == 0x81A5 /* DEPTH_COMPONENT16 */ ? 0x81A6 /* DEPTH_COMPONENT24 */ : format;
}

static void dpw_renderbuffer_storage(GLenum t, GLenum f, GLsizei w, GLsizei h)
{
	GLenum got = depth_format("renderbuffer", f);

	dp_renderbuffer_storage(t, got, w, h);
	{
		/* What the driver made of it: its depth bits, once per format. */
		static GLenum said[4];
		int known = 0;

		for (int i = 0; i < 4 && said[i]; i++)
			known |= said[i] == got;
		if (!known)
			for (int i = 0; i < 4; i++)
				if (!said[i]) {
					GLint bits = -1, stencil = -1;

					said[i] = got;
					glGetRenderbufferParameteriv(t, GL_RENDERBUFFER_DEPTH_SIZE, &bits);
					glGetRenderbufferParameteriv(t, GL_RENDERBUFFER_STENCIL_SIZE, &stencil);
					if (bits > 0)
						host_log("gx: gl: renderbuffer %#x has %d bits of depth, %d of stencil\n",
							 got, bits, stencil);
					break;
				}
	}
}

static void dpw_renderbuffer_storage_ms(GLenum t, GLsizei n, GLenum f, GLsizei w, GLsizei h)
{
	dp_renderbuffer_storage_ms(t, n, depth_format("renderbuffer", f), w, h);
}

static void dpw_tex_storage_2d(GLenum t, GLsizei l, GLenum f, GLsizei w, GLsizei h)
{
	big_texture("texture", w, h);
	dp_tex_storage_2d(t, l, depth_format("texture", f), w, h);
}

/*
 * GX_GL_DEPTH_LEQUAL=1 (a trial): a depth test of "less than" made "less or
 * equal", and the functions asked for said once each.
 */
static void (*lq_depth_func)(GLenum);

static void lqw_depth_func(GLenum f)
{
	static GLenum said[4];
	int known = 0;

	for (int i = 0; i < 4 && said[i]; i++)
		known |= said[i] == f;
	if (!known)
		for (int i = 0; i < 4; i++)
			if (!said[i]) {
				said[i] = f;
				host_log("gx: gl: depth function %#x\n", f);
				break;
			}
	{
		/* GX_GL_DEPTH_LEQUAL=less: the other way, "less or equal" made
		 * "less than". */
		const char *e = getenv("GX_GL_DEPTH_LEQUAL");

		if (e && !strcmp(e, "less"))
			f = f == GL_LEQUAL ? GL_LESS : f;
		else if (e)
			f = f == GL_LESS ? GL_LEQUAL : f;
	}
	lq_depth_func(f);
}

/*
 * GX_GL_DEPTH_CLAMP=1 (a trial): with the depth test, depth clamping
 * (GL_EXT_depth_clamp): nothing is cut away for being past the far plane.
 * WebRender puts the backmost opaque thing of a tile at the far end of
 * depth; through zink's conversion of GL's depth range to Vulkan's, it was
 * missing (the first gradient of some tiles).
 */
#define GX_GL_DEPTH_CLAMP_EXT 0x864F
static void (*dc_enable)(GLenum);
static void (*dc_disable)(GLenum);

static void dcw_enable(GLenum c)
{
	/* GX_GL_DEPTH_CLAMP=2: no depth test at all (a trial). */
	if (c == GL_DEPTH_TEST && getenv("GX_GL_DEPTH_CLAMP")[0] == '2')
		return;
	dc_enable(c);
	if (c == GL_DEPTH_TEST) {
		static int said;
		GLenum err;

		dc_enable(GX_GL_DEPTH_CLAMP_EXT);
		err = glGetError();
		if (!said++)
			host_log("gx: gl: depth clamped with the depth test (error %#x)\n", err);
	}
}

static void dcw_disable(GLenum c)
{
	dc_disable(c);
	if (c == GL_DEPTH_TEST)
		dc_disable(GX_GL_DEPTH_CLAMP_EXT);
}

/*
 * Shaders at full precision: "mediump" and "lowp" in a guest's GLSL made
 * "highp" (GX_GL_HIGHP). zink on the Switch 2's driver, which has real 16-bit
 * floats, computes mediump with them, where most drivers keep 32 bits:
 * WebRender's depth of each thing it draws, a count past 2048, lost its last
 * bits, a gradient got the depth of the page's background drawn after it,
 * and was covered by it (the first gradient of some tiles, missing).
 */
static void (*hp_shader_source)(GLuint, GLsizei, const GLchar *const *, const GLint *);

static int precision_word(const char *p, const char *start, size_t len)
{
	char before = p > start ? p[-1] : ' ', after = p[len];

	return !(isalnum((unsigned char)before) || before == '_') && !(isalnum((unsigned char)after) || after == '_');
}

static void hpw_shader_source(GLuint shader, GLsizei count, const GLchar *const *strings, const GLint *lengths)
{
	size_t total = 0;
	char *all, *out, *o;

	for (GLsizei i = 0; i < count; i++)
		total += lengths && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]);
	all = malloc(total + 1);
	out = malloc(total + total / 2 + 1);
	if (!all || !out) {
		free(all);
		free(out);
		hp_shader_source(shader, count, strings, lengths);
		return;
	}
	total = 0;
	for (GLsizei i = 0; i < count; i++) {
		size_t n = lengths && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]);

		memcpy(all + total, strings[i], n);
		total += n;
	}
	all[total] = 0;
	o = out;
	for (const char *p = all; *p;) {
		if (!strncmp(p, "mediump", 7) && precision_word(p, all, 7)) {
			memcpy(o, "highp", 5);
			o += 5;
			p += 7;
		} else if (!strncmp(p, "lowp", 4) && precision_word(p, all, 4)) {
			memcpy(o, "highp", 5);
			o += 5;
			p += 4;
		} else {
			*o++ = *p++;
		}
	}
	*o = 0;
	{
		const GLchar *one = out;

		hp_shader_source(shader, 1, &one, NULL);
	}
	free(all);
	free(out);
}

/*
 * GL extensions kept from a guest (GX_GL_HIDE_EXT=name,name...): the list
 * as glGetString() gives it, as glGetStringi() gives it one by one, and
 * their number. WebRender takes a 24-bit depth buffer when it sees
 * GL_OES_depth24, and spaces the depth of what it draws for 24 bits.
 */
#define GX_GL_NUM_EXTENSIONS 0x821D
static const GLubyte *(*he_get_string)(GLenum);
static const GLubyte *(*he_get_stringi)(GLenum, GLuint);
static void (*he_get_integerv)(GLenum, GLint *);
static const char *he_kept[512];
static int he_count = -1;
static char *he_joined;

static int ext_hidden(const char *ext)
{
	const char *list = getenv("GX_GL_HIDE_EXT");
	size_t len = strlen(ext);

	for (const char *o = list; o && *o;) {
		const char *end = strchr(o, ',');
		size_t olen = end ? (size_t)(end - o) : strlen(o);

		if (olen == len && !strncmp(o, ext, len))
			return 1;
		o = end ? end + 1 : NULL;
	}
	return 0;
}

/* The extensions the guest sees, once: from glGetStringi, or the list. */
static void ext_filter(void)
{
	GLint n = 0;

	if (he_count >= 0)
		return;
	he_count = 0;
	if (he_get_integerv && he_get_stringi)
		he_get_integerv(GX_GL_NUM_EXTENSIONS, &n);
	for (GLint i = 0; i < n && he_count < 512; i++) {
		const char *e = (const char *)he_get_stringi(GL_EXTENSIONS, (GLuint)i);

		if (!e)
			continue;
		if (ext_hidden(e))
			host_log("gx: gl: %s kept from the guest\n", e);
		else
			he_kept[he_count++] = e;
	}
	{
		size_t total = 1;

		for (int i = 0; i < he_count; i++)
			total += strlen(he_kept[i]) + 1;
		he_joined = malloc(total);
		if (he_joined) {
			he_joined[0] = 0;
			for (int i = 0; i < he_count; i++) {
				strcat(he_joined, he_kept[i]);
				strcat(he_joined, " ");
			}
		}
	}
}

static const GLubyte *hew_get_string(GLenum what)
{
	if (what == GL_EXTENSIONS) {
		ext_filter();
		if (he_joined && he_count > 0)
			return (const GLubyte *)he_joined;
	}
	return he_get_string(what);
}

static const GLubyte *hew_get_stringi(GLenum what, GLuint i)
{
	if (what == GL_EXTENSIONS) {
		ext_filter();
		if (he_count > 0)
			return i < (GLuint)he_count ? (const GLubyte *)he_kept[i] : NULL;
	}
	return he_get_stringi(what, i);
}

static void hew_get_integerv(GLenum what, GLint *v)
{
	he_get_integerv(what, v);
	if (what == GX_GL_NUM_EXTENSIONS) {
		ext_filter();
		if (he_count > 0)
			*v = he_count;
	}
}

/*
 * Opaque things drawn front to back keep what is in front on a tie of depth
 * (GX_GL_OPAQUE_LESS). WebRender draws its opaque things front to back with
 * "less or equal", each at a depth of its own, and its page background last,
 * behind them all; with zink on the Switch 2 the thing just in front of the
 * background came out at the background's very depth, and the background,
 * drawn after, covered it: the first gradient of some tiles was missing (the
 * "black rectangles" of some pages). While depth is written and nothing is
 * blended, "less or equal" is drawn as "less than": the first one drawn, the
 * one in front, wins a tie. Blended things, drawn after without writing
 * depth, keep "less or equal": they are often at the depth of what is under
 * them (the toolbar's reload icon went with "less than" everywhere).
 * Firefox's: on unless GX_GL_DEPTH_AS_ASKED.
 */
static int guest_is_chromium;   /* defined below, with the launch */
static void (*ol_depth_func)(GLenum);
static void (*ol_enable)(GLenum);
static void (*ol_disable)(GLenum);
static void (*ol_depth_mask)(GLboolean);
static void (*ol_draw_elements_instanced)(GLenum, GLsizei, GLenum, const void *, GLsizei);
static void (*ol_draw_elements)(GLenum, GLsizei, GLenum, const void *);
static void (*ol_draw_arrays)(GLenum, GLint, GLsizei);
static GLenum ol_asked = GL_LESS, ol_set = GL_LESS;
static int ol_blend, ol_mask = 1;

/*
 * Primitive restart for lists of primitives left off in the driver. WebGL 2
 * has it on for every draw (GL_PRIMITIVE_RESTART_FIXED_INDEX), and the
 * driver (Zink on NVK) can only do it for strips: each draw of triangles with
 * it on had its indices read back from the GPU's buffer and written again by
 * the processor (Mesa's u_vbuf, util_prim_restart_convert_to_direct()), a
 * quarter of the time of a game in a page (Subway Surfers, 30 frames a
 * second). In a list, the index that restarts only ends a primitive not
 * finished, which no page draws on purpose. What the guest asks is kept for
 * each context, and given to the driver before a strip or a fan only.
 * GX_GL_LIST_RESTART=1: as asked.
 */
#define PR_CONTEXTS 64
static struct { EGLContext ctx; signed char wanted, driver; } pr_tab[PR_CONTEXTS];
static int pr_on = -1;

static int pr_enabled(void)
{
	if (pr_on < 0) {
		pr_on = !getenv("GX_GL_LIST_RESTART");
		host_log("gx: gl: primitive restart %s\n", pr_on ? "for strips and fans only" : "as asked");
	}
	return pr_on;
}

/* The current context's, made at its first use; NULL: as asked. */
static int pr_entry(void)
{
	EGLContext c = eglGetCurrentContext();

	if (c == EGL_NO_CONTEXT || !pr_enabled())
		return -1;
	for (int i = 0; i < PR_CONTEXTS; i++)
		if (pr_tab[i].ctx == c)
			return i;
	for (int i = 0; i < PR_CONTEXTS; i++) {
		EGLContext none = NULL;

		if (__atomic_compare_exchange_n(&pr_tab[i].ctx, &none, c, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
			pr_tab[i].wanted = pr_tab[i].driver = 0;
			return i;
		}
	}
	return -1;
}

static void pr_forget(EGLContext c)
{
	for (int i = 0; i < PR_CONTEXTS; i++)
		if (pr_tab[i].ctx == c)
			__atomic_store_n(&pr_tab[i].ctx, NULL, __ATOMIC_SEQ_CST);
}

static void ol_before_draw(void)
{
	GLenum want = ol_asked == GL_LEQUAL && !ol_blend && ol_mask ? GL_LESS : ol_asked;

	if (want != ol_set) {
		ol_depth_func(want);
		ol_set = want;
	}
}

static void olw_depth_func(GLenum f)
{
	ol_asked = f;
	ol_depth_func(f);
	ol_set = f;
}

static void olw_enable(GLenum c)
{
	if (c == GL_BLEND)
		ol_blend = 1;
	if (c == 0x8D69 /* GL_PRIMITIVE_RESTART_FIXED_INDEX */) {
		int i = pr_entry();

		if (i >= 0) {
			pr_tab[i].wanted = 1;
			return;
		}
	}
	ol_enable(c);
}

static void olw_disable(GLenum c)
{
	if (c == GL_BLEND)
		ol_blend = 0;
	if (c == 0x8D69) {
		int i = pr_entry();

		if (i >= 0) {
			pr_tab[i].wanted = 0;
			return;
		}
	}
	ol_disable(c);
}

static GLboolean (*ol_is_enabled)(GLenum);
static void (*ol_draw_range_elements)(GLenum, GLuint, GLuint, GLsizei, GLenum, const void *);

static GLboolean olw_is_enabled(GLenum c)
{
	if (c == 0x8D69) {
		int i = pr_entry();

		if (i >= 0)
			return pr_tab[i].wanted;
	}
	return ol_is_enabled(c);
}

/* Before an indexed draw: restart in the driver for a strip or a fan that
 * asks for it, never for a list (points, lines, triangles). */
static void pr_before_draw(GLenum mode)
{
	int i = pr_entry(), need;

	if (i < 0)
		return;
	need = pr_tab[i].wanted && mode != GL_POINTS && mode != GL_LINES && mode != GL_TRIANGLES;
	if (need != pr_tab[i].driver) {
		if (need)
			ol_enable(0x8D69);
		else
			ol_disable(0x8D69);
		pr_tab[i].driver = need;
	}
}

static void olw_depth_mask(GLboolean m)
{
	ol_mask = m;
	ol_depth_mask(m);
}

/*
 * GX_GL_DRAW_STATS=1 (a trial): the guest's indexed draws counted by kind of
 * primitive, size of index and primitive restart (on, off), in the log every
 * 10 s (host_hostcall_report()): what makes the driver rewrite indices on
 * the processor (Mesa's u_vbuf, util_prim_restart_convert_to_direct()).
 */
static int ds_on = -1;
static volatile u64 ds_count[16][3][2];
static GLboolean (*ds_is_enabled)(GLenum);

static void ds_draw(GLenum mode, GLenum type)
{
	int t = type == GL_UNSIGNED_BYTE ? 0 : type == GL_UNSIGNED_SHORT ? 1 : 2;
	int r;

	if (ds_on < 0)
		ds_on = getenv("GX_GL_DRAW_STATS") != NULL;
	if (!ds_on || mode >= 16)
		return;
	if (!ds_is_enabled)
		ds_is_enabled = (GLboolean (*)(GLenum))gl_raw("glIsEnabled");
	r = ds_is_enabled && ds_is_enabled(0x8D69 /* GL_PRIMITIVE_RESTART_FIXED_INDEX */);
	__atomic_add_fetch(&ds_count[mode][t][r], 1, __ATOMIC_RELAXED);
}

static void ds_report(void)
{
	static u64 last[16][3][2];

	if (ds_on <= 0)
		return;
	for (int m = 0; m < 16; m++)
		for (int t = 0; t < 3; t++)
			for (int r = 0; r < 2; r++)
				if (ds_count[m][t][r] != last[m][t][r]) {
					host_log("gx: gl: draws in 10 s, mode %d, %d-byte indices, restart %s: %lu\n", m,
						 1 << t, r ? "on" : "off", (unsigned long)(ds_count[m][t][r] - last[m][t][r]));
					last[m][t][r] = ds_count[m][t][r];
				}
}

static void olw_draw_elements_instanced(GLenum mode, GLsizei count, GLenum type, const void *idx, GLsizei n)
{
	ds_draw(mode, type);
	pr_before_draw(mode);
	ol_before_draw();
	ol_draw_elements_instanced(mode, count, type, idx, n);
}

static void olw_draw_elements(GLenum mode, GLsizei count, GLenum type, const void *idx)
{
	ds_draw(mode, type);
	pr_before_draw(mode);
	ol_before_draw();
	ol_draw_elements(mode, count, type, idx);
}

static void olw_draw_range_elements(GLenum mode, GLuint lo, GLuint hi, GLsizei count, GLenum type, const void *idx)
{
	pr_before_draw(mode);
	ol_before_draw();
	ol_draw_range_elements(mode, lo, hi, count, type, idx);
}

static void olw_draw_arrays(GLenum mode, GLint first, GLsizei count)
{
	ol_before_draw();
	ol_draw_arrays(mode, first, count);
}

#ifdef __SWITCH2__
/* The driver's Vulkan, for the guest's libvulkan.so.1 (guest/vulkan.c): the
 * loader's entry points under names of our own, the rest through them. */
void (*vkGetInstanceProcAddr(void *instance, const char *name))(void);

/*
 * The guest's devices, made and ended one at a time and said in the log: the
 * driver has one GPU for them all and for OpenGL, and a page that makes many
 * in a row lost it, the browser's own picture with it. GX_VK_KEEP: they are
 * not ended (a trial).
 */
static Mutex vk_lock;
static int vk_alive;
static int (*vk_create_device)(void *, const void *, const void *, void **);
static void (*vk_destroy_device)(void *, const void *);
static int (*vk_wait_idle)(void *);

static int vkw_create_device(void *pdev, const void *info, const void *alloc, void **out)
{
	static u64 last;
	static long gap = -1, most;
	u64 since;
	int r;

	mutexLock(&vk_lock);
	if (gap < 0) {
		const char *g = getenv("GX_VK_GAP_MS"), *m = getenv("GX_VK_MOST");

		gap = g ? atol(g) : 300;
		most = m ? atol(m) : 6;
	}
	/* Too many at once: refused to the page, not the GPU lost to all. */
	if (vk_alive >= most) {
		host_log("gx: vulkan: a device refused, %d of them\n", vk_alive);
		mutexUnlock(&vk_lock);
		return -10;   /* VK_ERROR_TOO_MANY_OBJECTS */
	}
	/* Five made within a tenth of a second lost the GPU. */
	since = last ? armTicksToNs(armGetSystemTick() - last) / 1000000 : 1000000;
	if (since < (u64)gap)
		svcSleepThread(((u64)gap - since) * 1000000);
	r = vk_create_device(pdev, info, alloc, out);
	last = armGetSystemTick();
	if (!r)
		vk_alive++;
	host_log("gx: vulkan: device %p made: %d (%d of them)\n", r ? NULL : *out, r, vk_alive);
	mutexUnlock(&vk_lock);
	return r;
}

static void vkw_destroy_device(void *dev, const void *alloc)
{
	static int keep = -1;

	if (!dev)
		return;
	mutexLock(&vk_lock);
	if (keep < 0)
		keep = getenv("GX_VK_KEEP") != NULL;
	host_log("gx: vulkan: device %p %s: idle %d\n", dev, keep ? "kept" : "ends",
		 vk_wait_idle ? vk_wait_idle(dev) : 1);
	if (!keep) {
		vk_destroy_device(dev, alloc);
		vk_alive--;
		host_log("gx: vulkan: device %p ended (%d left)\n", dev, vk_alive);
	}
	mutexUnlock(&vk_lock);
}

static void (*(*vk_device_proc)(void *, const char *))(void);

static void (*vkw_get_device_proc(void *dev, const char *name))(void)
{
	void (*fn)(void) = vk_device_proc(dev, name);

	if (fn && !strcmp(name, "vkDestroyDevice")) {
		vk_destroy_device = (void *)fn;
		vk_wait_idle = (void *)vk_device_proc(dev, "vkDeviceWaitIdle");
		return (void (*)(void))vkw_destroy_device;
	}
	return fn;
}

static void (*vkw_get_instance_proc(void *instance, const char *name))(void)
{
	void (*fn)(void) = vkGetInstanceProcAddr(instance, name);

	if (fn && !strcmp(name, "vkCreateDevice")) {
		vk_create_device = (void *)fn;
		return (void (*)(void))vkw_create_device;
	}
	if (fn && !strcmp(name, "vkDestroyDevice")) {
		vk_destroy_device = (void *)fn;
		return (void (*)(void))vkw_destroy_device;
	}
	return fn;
}

static void *vulkan_symbol(const char *name)
{
	static void *created;

	if (!strcmp(name, "gxvkGetInstanceProcAddr"))
		return (void *)vkw_get_instance_proc;
	if (!created)
		created = (void *)vkGetInstanceProcAddr(NULL, "vkCreateInstance");
	if (!created)
		return NULL;
	if (!strcmp(name, "gxvkGetDeviceProcAddr") || !strcmp(name, "gxvkEnumerateDeviceExtensionProperties")) {
		/* Of an instance only: one is made for that, and kept. */
		static void *instance;

		if (!instance) {
			struct {
				int type;
				const void *next;
				unsigned flags;
				const void *app;
				unsigned layers;
				const void *layer_names;
				unsigned exts;
				const void *ext_names;
			} info = { 1 /* VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO */ };
			int r = ((int (*)(const void *, const void *, void **))created)(&info, NULL, &instance);

			host_log("gx: vulkan: an instance for the guest's library: %d\n", r);
			if (r)
				instance = NULL;
		}
		if (!instance)
			return NULL;
		if (!strcmp(name, "gxvkGetDeviceProcAddr")) {
			vk_device_proc = (void *)vkGetInstanceProcAddr(instance, "vkGetDeviceProcAddr");
			return vk_device_proc ? (void *)vkw_get_device_proc : NULL;
		}
		return (void *)vkGetInstanceProcAddr(instance, name + 2 /* gx */);
	}
	return (void *)vkGetInstanceProcAddr(NULL, name + 2);
}
#endif

static void *host_symbol_find(const char *name)
{
#ifdef __SWITCH2__
	if (!strncmp(name, "gxvk", 4)) {
		void *fn = vulkan_symbol(name);

		host_log("gx: vulkan: %s %s\n", name, fn ? "found" : "NOT FOUND");
		return fn;
	}
#endif
	/* On by default for a browser other than Chromium (which draws through
	 * ANGLE): GX_GL_DEPTH_AS_ASKED=1 leaves depth as asked. */
	if (!getenv("GX_GL_DEPTH_AS_ASKED") && (getenv("GX_GL_OPAQUE_LESS") || !guest_is_chromium)) {
		static const struct {
			const char *name;
			void **real;
			void *ours;
		} hooked[] = {
			{ "glDepthFunc", (void **)&ol_depth_func, (void *)olw_depth_func },
			{ "glEnable", (void **)&ol_enable, (void *)olw_enable },
			{ "glDisable", (void **)&ol_disable, (void *)olw_disable },
			{ "glDepthMask", (void **)&ol_depth_mask, (void *)olw_depth_mask },
			{ "glDrawElementsInstanced", (void **)&ol_draw_elements_instanced,
			  (void *)olw_draw_elements_instanced },
			{ "glDrawElements", (void **)&ol_draw_elements, (void *)olw_draw_elements },
			{ "glDrawArrays", (void **)&ol_draw_arrays, (void *)olw_draw_arrays },
			{ "glIsEnabled", (void **)&ol_is_enabled, (void *)olw_is_enabled },
			{ "glDrawRangeElements", (void **)&ol_draw_range_elements, (void *)olw_draw_range_elements },
		};
		static int said;

		if (!said++)
			host_log("gx: gl: opaque things keep the front on a tie of depth\n");
		for (size_t i = 0; i < sizeof(hooked) / sizeof(hooked[0]); i++)
			if (!*hooked[i].real)
				*hooked[i].real = gl_raw(hooked[i].name);
		for (size_t i = 0; i < sizeof(hooked) / sizeof(hooked[0]); i++)
			if (!strcmp(name, hooked[i].name) && *hooked[i].real) {
				int all = 1;

				/* All of them or none: the state is followed by all. */
				for (size_t j = 0; j < sizeof(hooked) / sizeof(hooked[0]); j++)
					all &= *hooked[j].real != NULL;
				if (all)
					return hooked[i].ours;
			}
	}
	if (getenv("GX_GL_HIDE_EXT")) {
		if (!he_get_string)
			he_get_string = gl_raw("glGetString");
		if (!he_get_stringi)
			he_get_stringi = gl_raw("glGetStringi");
		if (!he_get_integerv)
			he_get_integerv = gl_raw("glGetIntegerv");
		if (!strcmp(name, "glGetString") && he_get_string)
			return (void *)hew_get_string;
		if (!strcmp(name, "glGetStringi") && he_get_stringi)
			return (void *)hew_get_stringi;
		if (!strcmp(name, "glGetIntegerv") && he_get_integerv)
			return (void *)hew_get_integerv;
	}
	if (getenv("GX_GL_HIGHP") && !strcmp(name, "glShaderSource")) {
		static int said;

		if (!hp_shader_source)
			hp_shader_source = gl_raw(name);
		if (!said++)
			host_log("gx: gl: shaders at full precision (GX_GL_HIGHP)\n");
		if (hp_shader_source)
			return (void *)hpw_shader_source;
	}
	if (getenv("GX_GL_DEPTH_CLAMP")) {
		if (!strcmp(name, "glEnable")) {
			if (!dc_enable)
				dc_enable = gl_raw(name);
			if (dc_enable)
				return (void *)dcw_enable;
		}
		if (!strcmp(name, "glDisable")) {
			if (!dc_disable)
				dc_disable = gl_raw(name);
			if (dc_disable)
				return (void *)dcw_disable;
		}
	}
	if (!strcmp(name, "glDepthFunc")) {
		if (!lq_depth_func)
			lq_depth_func = gl_raw(name);
		if (lq_depth_func)
			return (void *)lqw_depth_func;
	}
	{
		dp_upgrade = getenv("GX_GL_DEPTH24") != NULL;
		if (!strcmp(name, "glRenderbufferStorage")) {
			if (!dp_renderbuffer_storage)
				dp_renderbuffer_storage = gl_raw(name);
			if (dp_renderbuffer_storage)
				return (void *)dpw_renderbuffer_storage;
		}
		if (!strcmp(name, "glRenderbufferStorageMultisample")) {
			if (!dp_renderbuffer_storage_ms)
				dp_renderbuffer_storage_ms = gl_raw(name);
			if (dp_renderbuffer_storage_ms)
				return (void *)dpw_renderbuffer_storage_ms;
		}
		if (!strcmp(name, "glTexStorage2D")) {
			if (!dp_tex_storage_2d)
				dp_tex_storage_2d = gl_raw(name);
			if (dp_tex_storage_2d)
				return (void *)dpw_tex_storage_2d;
		}
	}
	if (getenv("GX_GL_DRAW_TWICE")) {
		static int said;

		if (!said++)
			host_log("gx: gl: draws without blending made twice (GX_GL_DRAW_TWICE)\n");
		if (!strcmp(name, "glDrawElementsInstanced")) {
			if (!dt_draw_elements_instanced)
				dt_draw_elements_instanced = gl_raw(name);
			if (dt_draw_elements_instanced)
				return (void *)dtw_draw_elements_instanced;
		}
		if (!strcmp(name, "glEnable")) {
			if (!dt_enable)
				dt_enable = gl_raw(name);
			if (dt_enable)
				return (void *)dtw_enable;
		}
		if (!strcmp(name, "glDisable")) {
			if (!dt_disable)
				dt_disable = gl_raw(name);
			if (dt_disable)
				return (void *)dtw_disable;
		}
	}
	if (getenv("GX_GL_LOG_FRAME")) {
		static const struct {
			const char *name;
			void **real;
			void *ours;
		} logged[] = {
			{ "glBindFramebuffer", (void **)&lg_bind_framebuffer, (void *)lw_bind_framebuffer },
			{ "glViewport", (void **)&lg_viewport, (void *)lw_viewport },
			{ "glScissor", (void **)&lg_scissor, (void *)lw_scissor },
			{ "glClear", (void **)&lg_clear, (void *)lw_clear },
			{ "glUseProgram", (void **)&lg_use_program, (void *)lw_use_program },
			{ "glDrawElementsInstanced", (void **)&lg_draw_elements_instanced,
			  (void *)lw_draw_elements_instanced },
			{ "glDrawElements", (void **)&lg_draw_elements, (void *)lw_draw_elements },
			{ "glDrawArrays", (void **)&lg_draw_arrays, (void *)lw_draw_arrays },
			{ "glEnable", (void **)&lg_enable, (void *)lw_enable },
			{ "glDisable", (void **)&lg_disable, (void *)lw_disable },
			{ "glFramebufferTexture2D", (void **)&lg_framebuffer_texture_2d, (void *)lw_framebuffer_texture_2d },
			{ "glFramebufferTextureLayer", (void **)&lg_framebuffer_texture_layer,
			  (void *)lw_framebuffer_texture_layer },
			{ "glBindTexture", (void **)&lg_bind_texture, (void *)lw_bind_texture },
			{ "glBlitFramebuffer", (void **)&lg_blit_framebuffer, (void *)lw_blit_framebuffer },
		};

		gl_log_from = (unsigned)atoi(getenv("GX_GL_LOG_FRAME"));
		for (size_t i = 0; i < sizeof(logged) / sizeof(logged[0]); i++)
			if (!strcmp(name, logged[i].name)) {
				if (!*logged[i].real)
					*logged[i].real = gl_raw(name);
				if (*logged[i].real)
					return logged[i].ours;
			}
	}
	if (getenv("GX_GL_NO_SCISSOR") && !strcmp(name, "glEnable")) {
		static int said;

		if (!real_enable)
			real_enable = (void (*)(GLenum))gl_raw("glEnable");
		if (!said++)
			host_log("gx: gl: no scissor test (GX_GL_NO_SCISSOR)\n");
		if (real_enable)
			return (void *)gl_enable_no_scissor;
	}
	if (getenv("GX_GL_CLEAR_FLUSH") && !strcmp(name, "glClear")) {
		static int said;

		if (!real_clear)
			real_clear = (void (*)(GLbitfield))gl_raw("glClear");
		gl_clear_finish = getenv("GX_GL_CLEAR_FLUSH")[0] == '2';
		if (!said++)
			host_log("gx: gl: each clear done at once (GX_GL_CLEAR_FLUSH)\n");
		if (real_clear)
			return (void *)gl_clear_flushed;
	}
	if (getenv("GX_GL_CHECK")) {
		static const struct {
			const char *name;
			void **real;
			void *ours;
		} checked[] = {
			{ "glDrawElementsInstanced", (void **)&real_draw_elements_instanced,
			  (void *)gl_draw_elements_instanced_checked },
			{ "glDrawArrays", (void **)&real_draw_arrays, (void *)gl_draw_arrays_checked },
			{ "glDrawElements", (void **)&real_draw_elements, (void *)gl_draw_elements_checked },
			{ "glBlitFramebuffer", (void **)&real_blit_framebuffer, (void *)gl_blit_framebuffer_checked },
			{ "glCopyTexSubImage2D", (void **)&real_copy_tex_sub_image_2d, (void *)gl_copy_tex_sub_image_2d_checked },
			{ "glCopyImageSubData", (void **)&real_copy_image_sub_data, (void *)gl_copy_image_sub_data_checked },
			{ "glFramebufferTexture2D", (void **)&real_framebuffer_texture_2d,
			  (void *)gl_framebuffer_texture_2d_checked },
			{ "glFramebufferTextureLayer", (void **)&real_framebuffer_texture_layer,
			  (void *)gl_framebuffer_texture_layer_checked },
		};

		for (size_t i = 0; i < sizeof(checked) / sizeof(checked[0]); i++)
			if (!strcmp(name, checked[i].name)) {
				if (!*checked[i].real)
					*checked[i].real = gl_raw(name);
				if (*checked[i].real)
					return checked[i].ours;
			}
	}
	if (getenv("GX_GL_NO_INVALIDATE")) {
		static int said;

		if (!strcmp(name, "glInvalidateFramebuffer") || !strcmp(name, "glDiscardFramebufferEXT")) {
			if (!said++)
				host_log("gx: gl: framebuffers never invalidated (GX_GL_NO_INVALIDATE)\n");
			return (void *)gl_invalidate_nothing;
		}
		if (!strcmp(name, "glInvalidateSubFramebuffer"))
			return (void *)gl_invalidate_sub_nothing;
	}
	if (getenv("GX_GL_FLUSH_FBO") && (!strcmp(name, "glBindFramebuffer") || !strcmp(name, "glBindFramebufferEXT"))) {
		static int said;

		if (!real_bind_framebuffer)
			real_bind_framebuffer = (void (*)(GLenum, GLuint))gl_raw("glBindFramebuffer");
		gl_fbo_finish = getenv("GX_GL_FLUSH_FBO")[0] == '2';
		if (!said++)
			host_log("gx: gl: a flush before each framebuffer bound (GX_GL_FLUSH_FBO)\n");
		if (real_bind_framebuffer)
			return (void *)gl_bind_framebuffer_flushed;
	}
	static const struct {
		const char *name;
		void *fn;
	} ours[] = {
		{ "eglGetDisplay", gl_get_display },
		{ "eglGetPlatformDisplay", gl_get_platform_display },
		{ "eglGetPlatformDisplayEXT", gl_get_platform_display },
		{ "eglQueryDevicesEXT", gl_query_devices },
		{ "eglQueryDeviceStringEXT", gl_query_device_string },
		{ "eglQueryDeviceAttribEXT", gl_query_device_attrib },
		{ "eglCreateWindowSurface", gl_create_window_surface },
		{ "eglCreatePlatformWindowSurface", gl_create_window_surface },
		{ "eglCreatePlatformWindowSurfaceEXT", gl_create_window_surface },
		{ "eglQuerySurface", gl_query_surface },
		{ "eglTerminate", gl_terminate },
		{ "eglSwapBuffers", gl_swap_buffers },
		{ "eglDestroySurface", gl_destroy_surface },
		{ "eglGetCurrentSurface", gl_get_current_surface },
		{ "eglSurfaceAttrib", gl_surface_attrib },
		{ "eglSwapBuffersWithDamageKHR", gl_swap_buffers_with_damage },
		{ "eglSwapBuffersWithDamageEXT", gl_swap_buffers_with_damage },
		{ "eglInitialize", gl_initialize },
		{ "eglChooseConfig", gl_choose_config },
		{ "eglCreateContext", gl_create_context },
		{ "eglDestroyContext", gl_destroy_context },
		{ "eglCreatePbufferSurface", gl_create_pbuffer_surface },
		{ "eglMakeCurrent", gl_make_current },
		{ "glDebugMessageCallback", gl_debug_message_callback },
		{ "glDebugMessageCallbackKHR", gl_debug_message_callback },
		{ "glTexStorage2D", gl_tex_storage_2d },
		{ "glTexImage2D", gl_tex_image_2d },
#ifdef __SWITCH2__
		{ "glGetInternalformativ", gl_get_internalformativ },
#endif
	};

	if (!strcmp(name, "gx_audio_stream_open"))
		return gx_audio_stream_open;
	if (!strcmp(name, "gx_audio_stream_write"))
		return gx_audio_stream_write;
	if (!strcmp(name, "gx_audio_stream_queued"))
		return gx_audio_stream_queued;
	if (!strcmp(name, "gx_audio_stream_drop"))
		return gx_audio_stream_drop;
	if (!strcmp(name, "gx_audio_stream_close"))
		return gx_audio_stream_close;
	if (!strcmp(name, "gx_audio_capture_open"))
		return gx_audio_capture_open;
	if (!strcmp(name, "gx_audio_capture_avail"))
		return gx_audio_capture_avail;
	if (!strcmp(name, "gx_audio_capture_read"))
		return gx_audio_capture_read;
	if (!strcmp(name, "gx_audio_capture_close"))
		return gx_audio_capture_close;
	if (!strcmp(name, "gx_audio_open"))
		return gx_audio_open;
	if (!strcmp(name, "gx_audio_write"))
		return gx_audio_write;
	if (!strcmp(name, "gx_audio_queued"))
		return gx_audio_queued;
	if (!strcmp(name, "gx_audio_drop"))
		return gx_audio_drop;
	if (!strcmp(name, "gx_audio_close"))
		return gx_audio_close;
	if (!strncmp(name, "gx_video_", 9))
		return video_symbol(name);
	if (strncmp(name, "egl", 3) && strncmp(name, "gl", 2))
		return NULL;
	glwin_init(&gl_host);
	for (size_t i = 0; i < sizeof(ours) / sizeof(ours[0]); i++)
		if (!strcmp(name, ours[i].name))
			return ours[i].fn;
	for (const struct gx_gl_entry *e = gx_gl_table; e->name; e++)
		if (!strcmp(name, e->name))
			return (void *)e->fn;
	{
		/* Functions of extensions the driver may not offer: its
		 * eglGetProcAddress hands out a stub for them all the same,
		 * which faults when called (Firefox's glxtest asked for
		 * eglGetDisplayDriverName, checked it was not NULL, and the
		 * console died). None when the extension is not in the list. */
		static const struct {
			const char *fn, *ext;
		} optional[] = {
			{ "eglGetDisplayDriverName", "EGL_MESA_query_driver" },
			{ "eglGetDisplayDriverConfig", "EGL_MESA_query_driver" },
			{ "eglQueryDisplayAttribEXT", "EGL_EXT_device_query" },
			{ "eglQueryDeviceStringEXT", "EGL_EXT_device_query" },
			{ "eglQueryDeviceAttribEXT", "EGL_EXT_device_query" },
			{ "eglQueryDmaBufFormatsEXT", "EGL_EXT_image_dma_buf_import_modifiers" },
			{ "eglQueryDmaBufModifiersEXT", "EGL_EXT_image_dma_buf_import_modifiers" },
			{ "eglExportDMABUFImageQueryMESA", "EGL_MESA_image_dma_buf_export" },
			{ "eglExportDMABUFImageMESA", "EGL_MESA_image_dma_buf_export" },
		};

		for (size_t i = 0; i < sizeof(optional) / sizeof(optional[0]); i++) {
			const char *client = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);

			if (strcmp(name, optional[i].fn))
				continue;
			if ((egl_display_extensions && strstr(egl_display_extensions, optional[i].ext)) ||
			    (client && strstr(client, optional[i].ext)))
				break;
			host_log("gx: gl: no %s (the driver does not offer %s)\n", name, optional[i].ext);
			return NULL;
		}
	}
	{
		void *fn = (void *)eglGetProcAddress(name);

		/* An EGL function the driver does not have (GL ones are many). */
		if (!fn && !strncmp(name, "egl", 3))
			host_log("gx: gl: the driver has no %s\n", name);
		return fn;
	}
}

/*
 * Calls named in the log as the guest makes them, while gx_hostcall_tracing
 * is set (tramp.S calls gx_hostcall_trace() before each): on the Switch 2 a
 * fault ends the process without a word, and the last line says what it was
 * in. The names are those of what host_symbol() handed out.
 */
volatile int gx_hostcall_tracing;
static struct {
	void *fn;
	char *name;
} handed[3072];
static int handed_count;
static Mutex handed_lock;

void *host_symbol(const char *name)
{
	void *fn = host_symbol_find(name);

	if (fn) {
		mutexLock(&handed_lock);
		if (handed_count < (int)(sizeof(handed) / sizeof(handed[0])) &&
		    (handed[handed_count].name = strdup(name)))
			handed[handed_count++].fn = fn;
		mutexUnlock(&handed_lock);
	}
	return fn;
}

/*
 * GX_HOSTCALL_COUNT=1 (gx-extra.txt): the guest's calls of the host's
 * functions (GL, EGL...) counted by function, and how far in gx_tp_tab
 * gx_hostcall had to look for the thread; the busiest in the log every 10 s
 * (host_hostcall_report()). gx_hostcall_tracing = 2.
 */
#define HC_SLOTS 4096
static struct { void *fn; u64 n; } hc_tab[HC_SLOTS];
static volatile u64 hc_calls, hc_depth, hc_main;

void gx_hostcall_count(void *fn, u64 guest_tp)
{
	unsigned h = ((uintptr_t)fn >> 2) * 2654435761u % HC_SLOTS;

	for (int k = 0; k < HC_SLOTS; k++, h = (h + 1) % HC_SLOTS) {
		void *f = __atomic_load_n(&hc_tab[h].fn, __ATOMIC_RELAXED);

		if (f == fn || (!f && __atomic_compare_exchange_n(&hc_tab[h].fn, &f, fn, 0, __ATOMIC_RELAXED,
								  __ATOMIC_RELAXED)) || f == fn) {
			__atomic_add_fetch(&hc_tab[h].n, 1, __ATOMIC_RELAXED);
			break;
		}
	}
	__atomic_add_fetch(&hc_calls, 1, __ATOMIC_RELAXED);
	for (int i = 0; i < GX_MAX_THREADS; i++)
		if (gx_tp_tab[i].guest_tp == guest_tp) {
			__atomic_add_fetch(&hc_depth, i + 1, __ATOMIC_RELAXED);
			return;
		}
	__atomic_add_fetch(&hc_main, 1, __ATOMIC_RELAXED);
}

void host_hostcall_report(void)
{
	static int on = -1;
	static u64 last_calls, last_depth, last_main, last_n[HC_SLOTS];
	int top[16], k = 0;

	ds_report();
	if (on < 0) {
		on = getenv("GX_HOSTCALL_COUNT") != NULL;
		if (on)
			gx_hostcall_tracing = 2;
	}
	if (!on)
		return;
	{
		u64 calls = hc_calls - last_calls, depth = hc_depth - last_depth, mains = hc_main - last_main;

		host_log("gx: host calls in 10 s: %lu (%lu by main threads, the others found at %lu in gx_tp_tab on average)\n",
			 (unsigned long)calls, (unsigned long)mains,
			 (unsigned long)(calls > mains ? depth / (calls - mains) : 0));
		last_calls = hc_calls;
		last_depth = hc_depth;
		last_main = hc_main;
	}
	for (int i = 0; i < 16; i++)
		top[i] = -1;
	for (int h = 0; h < HC_SLOTS; h++) {
		u64 d = hc_tab[h].n - last_n[h];

		if (!hc_tab[h].fn || !d)
			continue;
		for (int j = 0; j < 16; j++)
			if (top[j] < 0 || d > hc_tab[top[j]].n - last_n[top[j]]) {
				memmove(&top[j + 1], &top[j], (15 - j) * sizeof(int));
				top[j] = h;
				break;
			}
	}
	for (int j = 0; j < 16 && top[j] >= 0; j++) {
		const char *name = "?";

		for (int i = 0; i < handed_count; i++)
			if (handed[i].fn == hc_tab[top[j]].fn) {
				name = handed[i].name;
				break;
			}
		host_log("gx:   %-34s %lu\n", name, (unsigned long)(hc_tab[top[j]].n - last_n[top[j]]));
		k++;
	}
	for (int h = 0; h < HC_SLOTS; h++)
		last_n[h] = hc_tab[h].n;
}

void gx_hostcall_trace(void *fn)
{
	static void *last;
	static unsigned repeated, lines;
	const char *name = "?";

	if (fn == last) {
		repeated++;
		return;
	}
	for (int i = 0; i < handed_count; i++)
		if (handed[i].fn == fn) {
			name = handed[i].name;
			break;
		}
	host_log("gx: call %s (%p) on %p, after %u more of the one before\n", name, fn,
		 (void *)threadGetSelf(), repeated);
	sync_log();
	last = fn;
	repeated = 0;
	/* Enough to see where it stops, not a whole session's worth. */
	if (++lines > 6000) {
		gx_hostcall_tracing = 0;
		host_log("gx: no more calls traced\n");
	}
}

/* ---------- network ---------- */


/* The device has to exist before the kernel starts. Returns its id, or a
 * negative value: the guest then runs without a network. */
static int net_add(void)
{
	u32 addr = 0, mask = 0, gateway = 0, dns = 0, dns2 = 0;
	struct lkl_netdev_args args;
	struct lkl_netdev *nd;
	static uint8_t mac[6];
	int id;

	{
		/* More room than libnx asks for by default: the system gives
		 * out sockets from a store whose size comes from these numbers,
		 * and a browser wants a hundred where the default gave about
		 * twenty (ENOBUFS after that). Small buffers for each socket to
		 * start with, which the NAT's own make up for, and a store
		 * sized for large ones. */
		SocketInitConfig config = *socketGetDefaultInitConfig();
		Result rc;

		config.tcp_tx_buf_size = 0x4000;
		config.tcp_rx_buf_size = 0x8000;
		config.tcp_tx_buf_max_size = 0x100000;
		config.tcp_rx_buf_max_size = 0x100000;
		config.sb_efficiency = 8;
		rc = socketInitialize(&config);
		if (R_FAILED(rc)) {
			host_log("gx: no sockets with room for a browser (%#x): the usual ones\n", rc);
			rc = socketInitializeDefault();
		}
		if (R_FAILED(rc)) {
			host_log("gx: no sockets, no network\n");
			return -1;
		}
	}
	if (R_SUCCEEDED(nifmInitialize(NifmServiceType_User))) {
		nifmGetCurrentIpConfigInfo(&addr, &mask, &gateway, &dns, &dns2);
		nifmExit();
	}
	if (!dns)
		dns = inet_addr("1.1.1.1");
	nd = nat_create(dns, dns2, mac);
	memset(&args, 0, sizeof(args));
	args.mac = mac;
	id = nd ? lkl_netdev_add(nd, &args) : -1;
	host_log("gx: network device %d, resolver %s", id, inet_ntoa((struct in_addr){ dns }));
	host_log(" and %s\n", dns2 ? inet_ntoa((struct in_addr){ dns2 }) : "no other");
	log_server_start();
	return id;
}

static void net_up(int id)
{
	int ifindex = lkl_netdev_get_ifindex(id);
	int ret = ifindex < 0 ? ifindex : lkl_if_up(ifindex);

	lkl_if_up(1); /* lo */
	if (!ret)
		ret = lkl_if_set_ipv4(ifindex, htonl(NAT_GUEST), NAT_PREFIX);
	if (!ret)
		ret = lkl_set_ipv4_gateway(htonl(NAT_GATEWAY));
	if (ret)
		host_log("gx: cannot configure the network (%d)\n", ret);
}

/* ---------- crash report ---------- */

extern char _start[];   /* the first instruction of the NRO (libnx's crt0) */

alignas(16) u8 __nx_exception_stack[0x8000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);

static void report_address(const char *label, uint64_t addr)
{
	uint64_t base = 0;
	int kind = gmem_describe(addr, &base);

	if (kind == 2)
		host_log("  %s %#lx (image at %#lx, offset %#lx)\n", label, (unsigned long)addr,
			 (unsigned long)base, (unsigned long)(addr - base));
	else
		host_log("  %s %#lx (%s)\n", label, (unsigned long)addr,
			 kind ? "guest memory" : "host");
}

/* Runs on the faulting thread, which never leaves: the screen and the log
 * stay readable until + is pressed. */
/* Called by the exception entry (nx/exception.S) for memory that refused a
 * jump or an access, on the stack of the thread it happened to: returns
 * whether the thread is to try again. */
/*
 * A fault in memory the guest may use as it did, which the kernel had out of
 * the way for a moment: another thread was mapping it or memory next to it
 * again (memory that turns from data to code is unmapped and mapped back, and
 * when the kernel changes how a range is mapped it may first take away the
 * whole larger block around it, as the processor requires). Seen on hardware
 * as a crash at a page the kernel then said was executable, once in code just
 * compiled and once in the browser's own. The thread waits for the page to be
 * back and tries again; a fault that keeps coming back at the same place is a
 * real one.
 */
static __thread u64 last_transient_addr;
static __thread int transient_count;

static int transient_fault(u64 addr, int exec)
{
	int state = gmem_page_state(addr);

	/* In use and there for the guest, with what the access needs. */
	if (state < 0 || (state & 0xc0) != 0xc0 || !(state & (exec ? GX_PROT_EXEC : GX_PROT_READ)))
		return 0;
	if (addr == last_transient_addr && ++transient_count > 20)
		return 0;
	if (addr != last_transient_addr) {
		last_transient_addr = addr;
		transient_count = 1;
	}
	for (int i = 0; i < 200; i++) {
		MemoryInfo info = { 0 };
		u32 page_info;

		if (R_SUCCEEDED(svcQueryMemory(&info, &page_info, addr)) &&
		    (info.perm & (exec ? Perm_X : Perm_R)))
			return 1;
		svcSleepThread(100000ULL);
	}
	return 0;
}

int gx_nx_fault(u64 addr, int exec)
{
	static int said, said_transient;
	int fixed = gmem_fault(addr, exec);

	if (!fixed && transient_fault(addr, exec)) {
		if (said_transient < 8 && __atomic_fetch_add(&said_transient, 1, __ATOMIC_SEQ_CST) < 8)
			host_log("gx: a %s at %#lx found the page being mapped again; tried again\n",
				 exec ? "jump" : "read or write", (unsigned long)addr);
		return 1;
	}

	/* The first ones, to tell in the log how far this got. */
	if (fixed && said < 4 && __atomic_fetch_add(&said, 1, __ATOMIC_SEQ_CST) < 4) {
		host_log("gx: compiled code: %s at %#lx\n", exec ? "a jump" : "a write",
			 (unsigned long)addr);
		sync_log();
	}
	return fixed;
}

/* From the exception entry (nx/exception.S), for every exception but the
 * counter's: memory to turn around (gx_nx_fault()), else a guest thread of a
 * process other than the first that is to end with its process, its context
 * changed for that (gx_guest_fault()). Returns whether the thread goes on. */
int gx_nx_exception(uint64_t *context, unsigned kind)
{
	uint64_t far = context[14], pc = context[11];

	if ((kind == 0x20 || kind == 0x24) && gx_nx_fault(far, kind == 0x20))
		return 1;
	if (!gmem_describe(pc, &(uint64_t){ 0 }))
		return 0;   /* in the host's code: nothing to end but everything */
	return gx_guest_fault(context, kind);
}

void __libnx_exception_handler(ThreadExceptionDump *ctx)
{
	static int reported;

	/* The first few: one fault can hide another that came after it. */
	if (__atomic_fetch_add(&reported, 1, __ATOMIC_SEQ_CST) < 3) {
		/* The thread may have died holding the lock; do without it then. */
		if (!mutexTryLock(&print_lock))
			mutexInit(&print_lock);
		else
			mutexUnlock(&print_lock);
		host_log("\ngx: fault, exception %#x%s\n", ctx->error_desc,
			 gmem_describe(ctx->pc.x, &(uint64_t){ 0 }) ? "" : " in the host");
		/* For addresses in the host: gx.map has them from this base. */
		host_log("  gx is loaded at %p\n", _start);
		report_address("pc ", ctx->pc.x);
		report_address("lr ", ctx->lr.x);
		host_log("  far %#lx\n  sp  %#lx\n  esr %#x (tried %d times at this address)\n",
			 (unsigned long)ctx->far.x, (unsigned long)ctx->sp.x, ctx->esr,
			 ctx->far.x == last_transient_addr ? transient_count : 0);
		{
			/* What the guest's memory and the kernel each say of the
			 * page: a fault in memory that is writable and executable
			 * by turns should have been turned around. */
			MemoryInfo info = { 0 };
			u32 page_info;

			svcQueryMemory(&info, &page_info, ctx->far.x);
			host_log("  page state %#x; for the kernel, type %#x, permission %#x, %#lx+%#lx\n",
				 gmem_page_state(ctx->far.x), info.type, info.perm,
				 (unsigned long)info.addr, (unsigned long)info.size);
		}
		for (int i = 0; i < 9; i++)
			host_log("  x%d  %#lx\n", i, (unsigned long)ctx->cpu_gprs[i].x);
		{
			/* Whose thread: a guest's (its name), or the host's own
			 * (the kernel's, the disk's, the display's...). */
			Handle me = threadGetCurHandle();
			const char *name = "the host's";
			Thread *self_thread = threadGetSelf();

			for (int i = 0; i < GX_MAX_THREADS; i++)
				if (gx_tp_tab[i].guest_tp != ~0UL && gx_tp_tab[i].thread &&
				    gx_tp_tab[i].thread->host_id == me)
					name = gx_tp_tab[i].thread->name;
			for (int i = 0; i < known_count && i < MAX_KNOWN; i++)
				if (known[i].handle == me && name[0] == 't')
					name = known[i].what;
			if (self_thread)
				host_log("  stack %p+%#lx\n", self_thread->stack_mirror,
					 (unsigned long)self_thread->stack_sz);
			uint64_t fp = ctx->fp.x;

			host_log("  thread %#x (%s); called from:", me, name);
			/* The frames, as far as they look like frames: offsets
			 * in gx.map for the host's code. */
			for (int i = 0; i < 8 && fp && !(fp & 7) && fp - ctx->sp.x < (1UL << 20); i++) {
				uint64_t lr = ((uint64_t *)fp)[1];

				host_log(" %#lx", (unsigned long)(lr - (uint64_t)_start));
				fp = ((uint64_t *)fp)[0];
			}
			host_log("\n");
		}
		host_log("Press + to quit.\n");
		sync_log();
		finished = 1;
		crashed = 1;
	}
	for (;;)
		svcSleepThread(1000000000ULL);
}

/* ---------- the root filesystem ---------- */

/* An ext4 image on the SD card as a disk of the kernel. The root is one, too
 * big to copy into memory and only read; the profile is another, which is the
 * guest's /root and is written: what a browser keeps from one run to the
 * next. */
struct image {
	FILE *file;
	Mutex lock;
	int written;       /* since it was last committed to the card */
	/* The root, which is only read, is read with the file system's own
	 * calls: no stdio buffer to copy through and to seek in, and no lock,
	 * so that the kernel's requests do not wait on each other. */
	FsFile direct;
	int has_direct;
};

static struct image root_image, profile_image;
static struct lkl_disk root_disk = { .handle = &root_image };
static struct lkl_disk profile_disk = { .handle = &profile_image };
static int profile_mounted;
/* Once the kernel has started: nothing may ask it anything before (the
 * watchdog did, while a first profile was being unpacked, and crashed on the
 * kernel's lock, which did not exist yet). */
static volatile int kernel_running;

static int image_capacity(struct lkl_disk disk, unsigned long long *res)
{
	struct image *image = disk.handle;

	mutexLock(&image->lock);
	fseeko(image->file, 0, SEEK_END);
	*res = ftello(image->file);
	mutexUnlock(&image->lock);
	return 0;
}

/* What the card costs: bytes read and the time spent reading them. */
static uint64_t disk_read_ns, disk_read_bytes;
static uint64_t disk_read_requests, disk_read_pieces;   /* the kernel's, and their pages */

static int image_request(struct lkl_disk disk, struct lkl_blk_req *req)
{
	struct image *image = disk.handle;
	int status = LKL_DEV_BLK_STATUS_OK;

	if (req->type == LKL_DEV_BLK_TYPE_FLUSH || req->type == LKL_DEV_BLK_TYPE_FLUSH_OUT) {
		/* The kernel wants what it wrote to be safe: out of our buffers,
		 * with the file system, which is a process of its own and keeps
		 * it if this one dies. Its journal counts on it. On the card
		 * itself (fsync(), for the console switched off) at most every
		 * ten seconds, and at the end: each was 400 ms, and Firefox's
		 * databases and preferences asked for sixteen in the first ten
		 * seconds of its start, its threads waiting meanwhile. */
		static u64 card_synced;
		u64 now = armGetSystemTick();

		mutexLock(&image->lock);
		if (image->written) {
			if (fflush(image->file))
				status = LKL_DEV_BLK_STATUS_IOERR;
			else if (armTicksToNs(now - card_synced) > 10000000000ULL) {
				if (fsync(fileno(image->file)))
					status = LKL_DEV_BLK_STATUS_IOERR;
				card_synced = now;
			}
			image->written = 0;
		}
		mutexUnlock(&image->lock);
		return status;
	}
	if (req->type != LKL_DEV_BLK_TYPE_READ &&
	    (req->type != LKL_DEV_BLK_TYPE_WRITE || image != &profile_image))
		return LKL_DEV_BLK_STATUS_UNSUP;
	if (req->type == LKL_DEV_BLK_TYPE_READ && image->has_direct) {
		uint64_t at = req->sector * 512, t0 = host_now_ns();
		size_t total = 0;
		u8 *bounce = NULL;

		/* One read for the request: its pieces are pages, and a read of
		 * the file system each was a request to its process each (256
		 * for a megabyte of a library). Into a buffer of ours, then
		 * spread over the pieces. */
		for (int i = 0; i < req->count; i++)
			total += req->buf[i].iov_len;
		if (req->count > 1 && total <= (8u << 20))
			bounce = malloc(total);
		if (bounce) {
			u64 done = 0;
			size_t at_piece = 0;

			if (R_FAILED(fsFileRead(&image->direct, at, bounce, total, FsReadOption_None, &done)) ||
			    done != total)
				status = LKL_DEV_BLK_STATUS_IOERR;
			for (int i = 0; i < req->count && status == LKL_DEV_BLK_STATUS_OK; i++) {
				memcpy(req->buf[i].iov_base, bounce + at_piece, req->buf[i].iov_len);
				at_piece += req->buf[i].iov_len;
			}
			free(bounce);
			__atomic_add_fetch(&disk_read_bytes, done, __ATOMIC_RELAXED);
			__atomic_add_fetch(&disk_read_ns, host_now_ns() - t0, __ATOMIC_RELAXED);
			__atomic_add_fetch(&disk_read_requests, 1, __ATOMIC_RELAXED);
			__atomic_add_fetch(&disk_read_pieces, (u64)req->count, __ATOMIC_RELAXED);
			return status;
		}
		__atomic_add_fetch(&disk_read_requests, 1, __ATOMIC_RELAXED);
		__atomic_add_fetch(&disk_read_pieces, (u64)req->count, __ATOMIC_RELAXED);
		for (int i = 0; i < req->count && status == LKL_DEV_BLK_STATUS_OK; i++) {
			u64 done = 0;
			size_t len = req->buf[i].iov_len;

			if (R_FAILED(fsFileRead(&image->direct, at, req->buf[i].iov_base, len,
						FsReadOption_None, &done)) || done != len)
				status = LKL_DEV_BLK_STATUS_IOERR;
			at += len;
			__atomic_add_fetch(&disk_read_bytes, done, __ATOMIC_RELAXED);
		}
		__atomic_add_fetch(&disk_read_ns, host_now_ns() - t0, __ATOMIC_RELAXED);
		return status;
	}
	mutexLock(&image->lock);
	if (fseeko(image->file, req->sector * 512, SEEK_SET))
		status = LKL_DEV_BLK_STATUS_IOERR;
	for (int i = 0; i < req->count && status == LKL_DEV_BLK_STATUS_OK; i++) {
		size_t len = req->buf[i].iov_len, done;

		if (req->type == LKL_DEV_BLK_TYPE_READ) {
			uint64_t t0 = host_now_ns();

			done = fread(req->buf[i].iov_base, 1, len, image->file);
			disk_read_ns += host_now_ns() - t0;
			disk_read_bytes += done;
		} else {
			done = fwrite(req->buf[i].iov_base, 1, len, image->file);
			image->written = 1;
		}
		if (done != len)
			status = LKL_DEV_BLK_STATUS_IOERR;
	}
	mutexUnlock(&image->lock);
	return status;
}

/* The guest's home: /root is the profile's image, and in it the downloads are
 * a folder of the card (hostfs_nx.c), seen and copied from it as they are. */
static char old_profile_path[512];

/* The profile, the first time: an empty filesystem cannot be made here, so
 * one is in the program, packed (it packs to nothing: build-nx.sh), and is
 * unpacked next to it. */
extern const unsigned char gx_profile_gz[];
extern const unsigned int gx_profile_gz_len;

static void unpack_profile(const char *path)
{
	static u8 buffer[1 << 20];
	z_stream z = { 0 };
	FILE *out;
	int rc = Z_OK, ok = 1;
	long total = 0;

	if (inflateInit2(&z, 16 + MAX_WBITS) != Z_OK)
		return;
	out = fopen(path, "wb");
	host_log("gx: making %s, where the browser keeps what is to last (once, a moment)\n", path);
	z.next_in = (Bytef *)gx_profile_gz;
	z.avail_in = gx_profile_gz_len;
	while (out && rc == Z_OK) {
		z.next_out = buffer;
		z.avail_out = sizeof(buffer);
		rc = inflate(&z, Z_NO_FLUSH);
		if (rc != Z_OK && rc != Z_STREAM_END)
			break;
		if (fwrite(buffer, 1, sizeof(buffer) - z.avail_out, out) != sizeof(buffer) - z.avail_out) {
			ok = 0;
			break;
		}
		total += sizeof(buffer) - z.avail_out;
	}
	inflateEnd(&z);
	if (out && fclose(out))
		ok = 0;
	if (!out || !ok || rc != Z_STREAM_END || !total) {
		host_log("gx: could not make it (is the card full?)\n");
		remove(path);
	}
}

/*
 * The browser's extensions, a folder of the card next to the profile
 * (profile.ext4 -> profile-extensions), over the profile's Default/Extensions:
 * an extension can take more than 100 MB unpacked (Bitwarden), which the
 * profile's 256 MB has no room for ("Cannot extract file from ZIP"). The
 * browser unpacks into Extensions/Temp and moves from there, all on the card.
 * One folder per profile: the browser removes from it what its profile does
 * not know. What an older version kept in the profile is moved there once.
 */
static int copy_guest_tree(const char *from, const char *to);
static void remove_guest_tree(const char *path);

static void mount_extensions(void)
{
	static const char ext[] = "/gx-root/root/profile/Default/Extensions";
	static const char old[] = "/gx-root/root/profile/Default/.gx-extensions-old";
	const char *profile = old_profile_path;   /* sdmc:/.../profile.ext4 */
	char sd[sizeof(old_profile_path) + 16];
	size_t n;
	struct lkl_dir *dir;
	int err = 0, moved = 0;

	if (!strncmp(profile, "sdmc:", 5))
		profile += 5;
	n = strlen(profile);
	if (n > 5 && !strcmp(profile + n - 5, ".ext4"))
		n -= 5;
	snprintf(sd, sizeof(sd), "%.*s-extensions", (int)n, profile);
	if (hostfs_nx_mkdirs(sd)) {
		host_log("gx: cannot make %s: extensions stay in the profile\n", sd);
		return;
	}
	lkl_sys_mkdir("/gx-root/root/profile", 0700);
	lkl_sys_mkdir("/gx-root/root/profile/Default", 0700);
	/* Something in the profile's folder: it goes to the card after. */
	dir = lkl_opendir(ext, &err);
	if (dir) {
		struct lkl_linux_dirent64 *d;

		while ((d = lkl_readdir(dir)))
			if (strcmp(d->d_name, ".") && strcmp(d->d_name, ".."))
				moved = 1;
		lkl_closedir(dir);
	}
	/* What a start before could not copy is still there: again. */
	dir = lkl_opendir(old, &err);
	if (dir) {
		lkl_closedir(dir);
		moved = 2;
	} else if (moved && lkl_sys_rename(ext, old)) {
		moved = 0;
	}
	lkl_sys_mkdir(ext, 0700);
	err = lkl_sys_mount("none", (char *)ext, "hostfs", 0, (void *)(sd + 1));
	if (err) {
		host_log("gx: cannot mount %s (%d): extensions stay in the profile\n", sd, err);
		if (moved == 1) {
			lkl_sys_rmdir(ext);
			lkl_sys_rename(old, ext);
		}
		return;
	}
	if (moved) {
		err = copy_guest_tree(old, ext);
		host_log("gx: the profile's extensions moved to the card (%d)\n", err);
		if (!err)
			remove_guest_tree(old);
	}
	host_log("gx: extensions are kept in sdmc:%s\n", sd);
}

/*
 * Firefox makes its profile itself; what it needs here (no RWX code, how many
 * processes...) is its standard user.js in it, from the image. Default
 * preferences would not do: the browser's own come after them, and a new tab's
 * page then took a process of its own, which left a site's tab no room.
 */
#define TV_USER_AGENT "Mozilla/5.0 (Nintendo Switch; WebApplet) AppleWebKit/609.4 (KHTML, like Gecko) " \
	"NF/6.0.2.20.5 NintendoBrowser/5.1.0.22023 Dalvik/2.1.0 (Linux; U; Android 5.1.1; AEOBC Build/LVY48f)"
static void firefox_user_js(void)
{
	static char want[32768], have[32768];
	char path[128];
	long n, m = -1;
	int fd = lkl_sys_open("/gx-root/usr/lib/firefox-esr/gx-user.js", LKL_O_RDONLY, 0);

	if (fd < 0)
		return;
	n = lkl_sys_read(fd, want, sizeof(want));
	lkl_sys_close(fd);
	if (n <= 0 || n >= (long)sizeof(want))
		return;
#ifdef __SWITCH2__
	{
		/* WebGPU, through the console's Vulkan. */
		static const char more[] =
			"\nuser_pref(\"dom.webgpu.enabled\", true);\n"
			"user_pref(\"dom.webgpu.allow-in-parent\", true);\n"
			"user_pref(\"gfx.webgpu.ignore-blocklist\", true);\n"
			/* As Firefox has it (a version had it off, and a value set
			 * from here stays in the profile). */
			"user_pref(\"browser.tabs.remote.useCrossOriginOpenerPolicy\", true);\n";

		if (n + sizeof(more) < sizeof(want)) {
			memcpy(want + n, more, sizeof(more) - 1);
			n += sizeof(more) - 1;
		}
	}
#endif
	snprintf(path, sizeof(path), "/gx-root/root/ffprofile/user.js");
	fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
	if (fd >= 0) {
		m = lkl_sys_read(fd, have, sizeof(have));
		lkl_sys_close(fd);
	}
	{
		/* The console's theme: Firefox's own windows and the pages'
		 * prefers-color-scheme (there is no desktop to ask here). */
		ColorSetId theme = ColorSetId_Light;
		char line[80];
		int len;

		if (R_SUCCEEDED(setsysInitialize())) {
			setsysGetColorSetId(&theme);
			setsysExit();
		}
		len = snprintf(line, sizeof(line), "\nuser_pref(\"ui.systemUsesDarkTheme\", %d);\n",
			       theme == ColorSetId_Dark);
		if (n + len < (long)sizeof(want)) {
			memcpy(want + n, line, len);
			n += len;
		}
	}
	if (m == n && !memcmp(want, have, n))
		return;
	fd = lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);
	if (fd < 0)
		return;
	if (lkl_sys_write(fd, want, n) != n)
		host_log("gx: could not write Firefox's user.js\n");
	lkl_sys_close(fd);
}

/*
 * Firefox's startup script (mozilla.cfg, in the image) and what follows, put
 * together next to the profile and shown in the image's place.
 */
static void firefox_tv_page(void)
{
	static const char cfg[] = "/gx-root/usr/lib/firefox-esr/mozilla.cfg";
	static const char ours[] = "/gx-root/root/.gx-mozilla.cfg";
	static const char more[] =
		"// gx: sites that want another browser than Firefox are told the one they want,\n"
		"// in the tab that shows them and no other, until it leaves them. YouTube's TV\n"
		"// page sends other browsers to the desktop site.\n"
		"try {\n"
		"  const Ci = Components.interfaces, Cc = Components.classes;\n"
		"  const gxTV = \"Mozilla/5.0 (Nintendo Switch; WebApplet) AppleWebKit/609.4 (KHTML, like Gecko) NF/6.0.2.20.5 NintendoBrowser/5.1.0.22023 Dalvik/2.1.0 (Linux; U; Android 5.1.1; AEOBC Build/LVY48f)\";\n"
		"  const gxRules = [\n"
		"    [uri => /^(www\\.)?youtube\\.com$/.test(uri.host) && /^\\/tv(\\/|\\?|#|$)/.test(uri.pathQueryRef), gxTV],\n"
		"  ];\n"
		"  const gxOurs = ua => ua == gxTV;\n"
		"  const gxObserver = {\n"
		"    observe(subject) {\n"
		"      try {\n"
		"        const channel = subject.QueryInterface(Ci.nsIHttpChannel);\n"
		"        const info = channel.loadInfo;\n"
		"        if (info.externalContentPolicyType != Ci.nsIContentPolicy.TYPE_DOCUMENT)\n"
		"          return;\n"
		"        const bc = info.targetBrowsingContext || info.browsingContext;\n"
		"        if (!bc)\n"
		"          return;\n"
		"        const rule = gxRules.find(r => r[0](channel.URI));\n"
		"        if (rule) {\n"
		"          channel.setRequestHeader(\"User-Agent\", rule[1], false);\n"
		"          if (bc.customUserAgent != rule[1])\n"
		"            bc.customUserAgent = rule[1];\n"
		"        } else if (gxOurs(bc.customUserAgent)) {\n"
		"          bc.customUserAgent = \"\";\n"
		"          channel.setRequestHeader(\"User-Agent\", Cc[\"@mozilla.org/network/protocol;1?name=http\"]\n"
		"            .getService(Ci.nsIHttpProtocolHandler).userAgent, false);\n"
		"        }\n"
		"      } catch (e) {\n"
		"        dump(\"gx: user agent: \" + e + \"\\n\");\n"
		"      }\n"
		"    },\n"
		"  };\n"
		"  Services.obs.addObserver(gxObserver, \"http-on-modify-request\");\n"
		"} catch (e) {\n"
		"  dump(\"gx: mozilla.cfg: user agent: \" + e + \"\\n\");\n"
		"}\n"
		"// gx: Firefox's home and new tab want a process of their own (privilegedabout),\n"
		"// which there is no room for: they are loaded by the main one, as\n"
		"// about:preferences is. Only these two pages.\n"
		"try {\n"
		"  pref(\"browser.newtabpage.enabled\", true);\n"
		"  pref(\"browser.startup.homepage\", \"about:home\");\n"
		"  pref(\"browser.dom.window.dump.enabled\", true);\n"
		"  const gxHome = {\n"
		"    observe() {\n"
		"      Services.obs.removeObserver(gxHome, \"final-ui-startup\");\n"
		"      try {\n"
		"        const M = Components.interfaces.nsIAboutModule;\n"
		"        const about = Components.classes[\"@mozilla.org/network/protocol/about;1?what=newtab\"].getService(M).wrappedJSObject;\n"
		"        about.getURIFlags = () => M.ALLOW_SCRIPT | M.ENABLE_INDEXED_DB | M.URI_SAFE_FOR_UNTRUSTED_CONTENT;\n"
		"        ChromeUtils.unregisterWindowActor(\"AboutNewTab\");\n"
		"        ChromeUtils.registerWindowActor(\"AboutNewTab\", {\n"
		"          parent: { esModuleURI: \"resource:///actors/AboutNewTabParent.sys.mjs\" },\n"
		"          child: {\n"
		"            esModuleURI: \"resource:///actors/AboutNewTabChild.sys.mjs\",\n"
		"            events: { DOMDocElementInserted: {}, DOMContentLoaded: { capture: true }, load: { capture: true },\n"
		"                      unload: { capture: true }, pageshow: {}, visibilitychange: {} },\n"
		"            observers: [\"intl:l10n-sources-changed\"],\n"
		"          },\n"
		"          includeParent: true,\n"
		"          matches: [\"about:home*\", \"about:newtab*\"],\n"
		"          remoteTypes: [\"parent\"],\n"
		"        });\n"
		"        // What these pages talk to (the search field among it): here too. The\n"
		"        // same pages as before, in the main process instead of the other.\n"
		"        const pages = [\"about:home*\", \"about:newtab*\", \"about:privatebrowsing*\"];\n"
		"        for (const [name, event, options, matches] of [\n"
		"          [\"ContentSearch\", \"ContentSearchClient\", { capture: true, wantUntrusted: true }, pages],\n"
		"          [\"ASRouter\", \"DOMDocElementInserted\", {}, pages],\n"
		"          [\"AboutPrivateBrowsing\", \"DOMDocElementInserted\", { capture: true }, [\"about:privatebrowsing*\"]],\n"
		"        ]) {\n"
		"          ChromeUtils.unregisterWindowActor(name);\n"
		"          ChromeUtils.registerWindowActor(name, {\n"
		"            parent: { esModuleURI: \"resource:///actors/\" + name + \"Parent.sys.mjs\" },\n"
		"            child: { esModuleURI: \"resource:///actors/\" + name + \"Child.sys.mjs\", events: { [event]: options } },\n"
		"            includeParent: true, matches, remoteTypes: [\"parent\"] });\n"
		"        }\n"
		"        // A private window's page, which took the only process there is for\n"
		"        // pages: the sites then waited for one forever. Firefox's, with other flags.\n"
		"        const contract = \"@mozilla.org/network/protocol/about;1?what=privatebrowsing\";\n"
		"        const page = Components.classes[contract].getService(M);\n"
		"        const mine = {\n"
		"          QueryInterface: ChromeUtils.generateQI([\"nsIAboutModule\"]),\n"
		"          newChannel: (uri, info) => page.newChannel(uri, info),\n"
		"          getURIFlags: uri => page.getURIFlags(uri) &\n"
		"            ~(M.URI_MUST_LOAD_IN_CHILD | M.URI_CAN_LOAD_IN_CHILD | M.URI_CAN_LOAD_IN_PRIVILEGEDABOUT_PROCESS),\n"
		"          getChromeURI: uri => page.getChromeURI(uri),\n"
		"        };\n"
		"        Components.manager.QueryInterface(Components.interfaces.nsIComponentRegistrar).registerFactory(\n"
		"          Services.uuid.generateUUID(), \"gx: private page\", contract,\n"
		"          { createInstance: iid => mine.QueryInterface(iid), QueryInterface: ChromeUtils.generateQI([\"nsIFactory\"]) });\n"
		"        // Its files, which the first page wants before Firefox says where they are.\n"
		"        ChromeUtils.importESModule(\"resource:///modules/AboutNewTabResourceMapping.sys.mjs\").AboutNewTabResourceMapping.init();\n"
		"        // A new tab is that page, unless an extension has one of its own.\n"
		"        const { AboutNewTab } = ChromeUtils.importESModule(\"resource:///modules/AboutNewTab.sys.mjs\");\n"
		"        let url = \"about:newtab\";\n"
		"        Object.defineProperty(AboutNewTab, \"newTabURL\", {\n"
		"          get: () => url, set: v => { if (v && v != \"about:blank\") url = v; }, configurable: true });\n"
		"        // (Not changed: a private window's new tab is its own page.)\n"
		"        Object.defineProperty(AboutNewTab, \"newTabURLOverridden\", { get: () => url != \"about:newtab\", configurable: true });\n"
		"        dump(\"gx: the home page is the main process's\\n\");\n"
		"      } catch (e) {\n"
		"        dump(\"gx: home page: \" + e + \"\\n\");\n"
		"      }\n"
		"    },\n"
		"  };\n"
		"  Services.obs.addObserver(gxHome, \"final-ui-startup\");\n"
		"} catch (e) {\n"
		"  dump(\"gx: mozilla.cfg: home: \" + e + \"\\n\");\n"
		"}\n"
		"// gx: protected videos (EME), only with GX_EME=1 in the environment: Widevine is\n"
		"// installed and starts, and does not answer (2 Dec). Firefox downloads it itself,\n"
		"// from Google's own update service: its list for this platform has none, the\n"
		"// service does (Linux, arm64). Nothing of it comes with gx, and it is not changed.\n"
		"if (Services.env.get(\"GX_EME\") == \"1\") try {\n"
		"  for (const [name, value] of Object.entries({\n"
		"    \"media.eme.enabled\": true, \"media.gmp-provider.enabled\": true, \"media.gmp.insecure.allow\": true,\n"
		"    \"media.gmp-widevinecdm.visible\": true, \"media.gmp-widevinecdm.enabled\": true, \"media.gmp-widevinecdm.autoupdate\": true,\n"
		"    \"media.gmp-widevinecdm.chromium-guid\": \"oimompecagnajdejgnnjijobebaeigek\",\n"
		"    \"media.gmp-widevinecdm.force-chromium-update\": true,\n"
		"    \"media.gmp-manager.chromium-update-url\": \"https://update.googleapis.com/service/update2/crx?response=redirect&x=id%3D%GUID%%26uc&acceptformat=crx3&updaterversion=999\",\n"
		"  }))\n"
		"    pref(name, value);\n"
		"  const gxEME = {\n"
		"    observe() {\n"
		"      Services.obs.removeObserver(gxEME, \"final-ui-startup\");\n"
		"      try {\n"
		"        const { GMPInstallManager, GMPAddon } = ChromeUtils.importESModule(\"resource://gre/modules/GMPInstallManager.sys.mjs\");\n"
		"        const check = GMPInstallManager.prototype.checkForAddons;\n"
		"        GMPInstallManager.prototype.checkForAddons = async function () {\n"
		"          const result = await check.call(this);\n"
		"          if (!result.addons.some(a => a.id == \"gmp-widevinecdm\")) {\n"
		"            const addon = new GMPAddon({ id: \"gmp-widevinecdm\", URL: \"\", version: \"0\" });\n"
		"            await this.adjustForChromiumUpdateService([addon]);\n"
		"            dump(\"gx: Widevine: \" + addon.version + \" \" + addon.URL + \"\\n\");\n"
		"            if (addon.forcedChromiumUpdate && addon.URL)\n"
		"              result.addons.push(addon);\n"
		"          }\n"
		"          return result;\n"
		"        };\n"
		"      } catch (e) {\n"
		"        dump(\"gx: EME: \" + e + \"\\n\");\n"
		"      }\n"
		"    },\n"
		"  };\n"
		"  Services.obs.addObserver(gxEME, \"final-ui-startup\");\n"
		"} catch (e) {\n"
		"  dump(\"gx: mozilla.cfg: EME: \" + e + \"\\n\");\n"
		"}\n";
	static char all[32768];
	int fd = lkl_sys_open(cfg, LKL_O_RDONLY, 0);
	long n, done = 0;

	if (fd < 0)
		return;
	n = lkl_sys_read(fd, all, sizeof(all) - sizeof(more));
	lkl_sys_close(fd);
	if (n <= 0 || n >= (long)(sizeof(all) - sizeof(more)))
		return;
	memcpy(all + n, more, sizeof(more) - 1);
	n += sizeof(more) - 1;
	fd = lkl_sys_open(ours, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);
	if (fd >= 0) {
		done = lkl_sys_write(fd, all, n);
		lkl_sys_close(fd);
	}
	if (done != n || lkl_sys_mount((char *)ours, (char *)cfg, NULL, 4096 /* MS_BIND */, NULL))
		host_log("gx: Firefox's startup script could not be completed: no TV page\n");
}

/*
 * The profile's image grows to the size the launcher's settings ask for (-S,
 * "Profile size"), if the card has room for it and 1 GB more: made 256 MB, it
 * was full (a site keeping its game's data, Half-Life 2, and Firefox's
 * "running out of disk space"). The file is made longer before the kernel
 * sees the disk, and the file system takes the new blocks once mounted
 * (EXT4_IOC_RESIZE_FS, the profile in use). It never shrinks. At most 4000
 * MB: a file of a card formatted FAT32 can be no larger.
 * GX_PROFILE_MB=<MB> in the environment: that instead.
 */
#define PROFILE_MAX_MB 4000
static int profile_size_mb;   /* -S; 0: as it is */
static int profile_grown;

static uint64_t profile_wanted(void)
{
	const char *e = getenv("GX_PROFILE_MB");
	int mb = e ? atoi(e) : profile_size_mb;

	if (mb > PROFILE_MAX_MB)
		mb = PROFILE_MAX_MB;
	return mb > 0 ? (uint64_t)mb << 20 : 0;
}

static void profile_grow_file(struct image *image)
{
	uint64_t want = profile_wanted(), have, free_space = 0;
	u64 t0 = armGetSystemTick();
	FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");

	if (!want || fseeko(image->file, 0, SEEK_END))
		return;
	have = ftello(image->file);
	if (have >= want)
		return;
	if (!sd || R_FAILED(fsFsGetFreeSpace(sd, "/", (s64 *)&free_space)) ||
	    free_space < want - have + (1ULL << 30)) {
		host_log("gx: the profile stays at %lu MB: %lu MB free on the card%s",
			 (unsigned long)(have >> 20), (unsigned long)(free_space >> 20), "\n");
		return;
	}
	fflush(image->file);
	if (ftruncate(fileno(image->file), want)) {
		host_log("gx: the profile could not grow to %lu MB (%d)%s", (unsigned long)(want >> 20), errno, "\n");
		ftruncate(fileno(image->file), have);
		return;
	}
	profile_grown = 1;
	host_log("gx: the profile's image grows from %lu to %lu MB (%lu ms)%s", (unsigned long)(have >> 20),
		 (unsigned long)(want >> 20), (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000), "\n");
}

/* Its file system takes what the file has become, if it has not yet (a file
 * grown at a start before, the program ended before this). */
static void profile_grow_fs(void)
{
	struct lkl_statfs st;
	unsigned long long capacity = 0;
	uint64_t blocks;
	int fd, err;

	if (lkl_sys_statfs("/gx-root/root", &st) || !st.f_bsize || image_capacity(profile_disk, &capacity))
		return;
	blocks = capacity / st.f_bsize;
	/* Not what is left once the file system's own are taken: f_blocks is
	 * its size less its metadata. Small differences are that. */
	if (blocks <= (uint64_t)st.f_blocks + blocks / 16)
		return;
	fd = lkl_sys_open("/gx-root/root", LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
	if (fd < 0)
		return;
	err = lkl_sys_ioctl(fd, 0x40086610 /* EXT4_IOC_RESIZE_FS */, (long)&blocks);
	lkl_sys_close(fd);
	if (!err)
		lkl_sys_statfs("/gx-root/root", &st);
	host_log("gx: the profile's file system %s: %lu MB, %lu MB free%s", err ? "did not grow" : "grew",
		 (unsigned long)((uint64_t)st.f_blocks * st.f_bsize >> 20),
		 (unsigned long)((uint64_t)st.f_bavail * st.f_bsize >> 20), "\n");
	if (err)
		host_log("gx: (error %d)%s", err, "\n");
}

static void mount_home(int disk)
{
	int err = -1;

	if (disk >= 0) {
		/* Before the root is the root: its /root is where the profile
		 * goes, and the device's name cannot be made on a root that is
		 * read-only. */
		static const char profile_node[] = "/gx-profile-disk";
		long args[6] = { LKL_AT_FDCWD, (long)profile_node, LKL_S_IFBLK | 0600 };
		uint32_t dev = 0;

		err = lkl_get_virtio_blkdev(disk, 0, &dev);
		args[3] = dev;
		if (!err)
			err = lkl_syscall(__lkl__NR_mknodat, args);
		if (!err)
			err = lkl_sys_mount((char *)profile_node, "/gx-root/root", "ext4", 0, NULL);
		if (err)
			host_log("gx: cannot mount %s (%d): nothing will be kept\n", old_profile_path, err);
		else
			host_log("gx: what is to last is kept in %s\n", old_profile_path);
	}
	profile_mounted = !err;
	if (profile_mounted)
		profile_grow_fs();
	if (err && lkl_sys_mount("tmpfs", "/gx-root/root", "tmpfs", 0, "size=32m,mode=0755"))
		host_log("gx: no /root in memory either\n");

	/* Firefox's profile: it does not start without its folder, and a
	 * profile just made (browsing data cleared) has none. */
	lkl_sys_mkdir("/gx-root/root/ffprofile", 0700);
	if (profile_mounted) {
		firefox_user_js();
		firefox_tv_page();
	}

	/* The downloads: a folder of the card (hostfs_nx.c), over the image. */
	hostfs_nx_mkdirs(gx_sd_path("Downloads"));
	lkl_sys_mkdir("/gx-root/root/Downloads", 0755);
	err = lkl_sys_mount("none", "/gx-root/root/Downloads", "hostfs", 0,
			    (void *)(gx_sd_path("Downloads") + 1));
	if (err)
		host_log("gx: cannot mount the downloads folder (%d)\n", err);
	else
		host_log("gx: downloads go to %s\n", gx_app_path("Downloads"));

	/* Chromium's extensions went to a folder of the card (mount_extensions());
	 * Firefox keeps its own in its profile (/root/ffprofile/extensions). */
	(void)mount_extensions;

	/* The whole card, read only: where the files a page asks for are taken
	 * from (the file picker, overlay.c). Nothing is read of it until then. */
	lkl_sys_mkdir("/gx-root/root/SD", 0755);
	err = lkl_sys_mount("none", "/gx-root/root/SD", "hostfs", 1 /* MS_RDONLY */, (void *)"");
	if (err)
		host_log("gx: cannot show the SD card to pages (%d)\n", err);
}

/*
 * Chromium draws its own title bar buttons (minimize, maximize, close) unless
 * its "Use system title bar and borders" setting is on; then it leaves the
 * frame to the compositor, which here draws none: the window is the screen
 * and cannot be minimized or closed but from the overlay. The setting is
 * turned on in the profile, unless it has been set already (by the user, in
 * Chromium's settings, whichever way).
 */
static void system_title_bar(void)
{
	static const char path[] = "/root/profile/Default/Preferences", fresh[] = "/root/profile/Default/Preferences.gx";
	static const char setting[] = "\"custom_chrome_frame\":false";
	struct lkl_stat st;
	char *text, *out, *at;
	long n = 0;
	int fd;

	if (lkl_sys_stat(path, &st)) {
		/* A new profile: Chromium fills in the rest. */
		lkl_sys_mkdir("/root/profile", 0700);
		lkl_sys_mkdir("/root/profile/Default", 0700);
		fd = lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_EXCL, 0600);
		if (fd >= 0) {
			lkl_sys_write(fd, "{\"browser\":{\"custom_chrome_frame\":false}}", 41);
			lkl_sys_close(fd);
		}
		return;
	}
	if (st.st_size <= 2 || st.st_size > (16 << 20) || !(text = malloc(st.st_size + 1)))
		return;
	fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
	while (fd >= 0 && n < st.st_size) {
		long got = lkl_sys_read(fd, text + n, st.st_size - n);

		if (got <= 0)
			break;
		n += got;
	}
	if (fd >= 0)
		lkl_sys_close(fd);
	text[n] = 0;
	if (n != st.st_size || text[0] != '{' || strstr(text, "\"custom_chrome_frame\"") ||
	    !(out = malloc(n + 64))) {
		free(text);
		return;
	}
	/* Into the "browser" object if there is one, else a new one at the top. */
	at = strstr(text, "\"browser\":{");
	if (at) {
		at += strlen("\"browser\":{");
		n = snprintf(out, n + 64, "%.*s%s%s%s", (int)(at - text), text, setting, *at == '}' ? "" : ",", at);
	} else {
		n = snprintf(out, n + 64, "{\"browser\":{%s}%s%s", setting, text[1] == '}' ? "" : ",", text + 1);
	}
	fd = lkl_sys_open(fresh, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0600);
	if (fd >= 0) {
		int whole = lkl_sys_write(fd, out, n) == n;

		lkl_sys_close(fd);
		if (whole && !lkl_sys_rename(fresh, path))
			host_log("gx: Chromium is told to leave the title bar to us\n");
		else
			lkl_sys_unlink(fresh);
	}
	free(out);
	free(text);
}

/* A browser leaves these in its profile to say it is running, and takes them
 * away when it ends as it should; here it never does, it is ended. */
static void unlock_profile(void)
{
	lkl_sys_unlink("/root/profile/SingletonLock");
	lkl_sys_unlink("/root/profile/SingletonCookie");
	lkl_sys_unlink("/root/profile/SingletonSocket");
}

static int image_direct_read(uint64_t off, void *buf, size_t len)
{
	u64 got = 0;

	if (!root_image.has_direct)
		return -1;
	if (!len)
		return 0;
	/* The thread may have been stopped by a fault while it made up a
	 * message to a service of the system, in the one place a thread has
	 * for those, which this read uses too: as it was after. */
	u8 message[0x100];
	Result rc;

	memcpy(message, armGetTls(), sizeof(message));
	rc = fsFileRead(&root_image.direct, (s64)off, buf, len, FsReadOption_None, &got);
	memcpy(armGetTls(), message, sizeof(message));
	return R_FAILED(rc) || got != len ? -1 : 0;
}

/* Under the name LKL's disk code looks for its default operations. */
struct lkl_dev_blk_ops lkl_dev_blk_ops = {
	.get_capacity = image_capacity,
	.request = image_request,
};

/* What a program expects around its files, whatever the root is made of. The
 * mount points have to exist already when the root is a read-only image. */
static int write_guest_file(const char *path, const char *data, size_t len)
{
	int fd = lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);
	long n = 0;

	if (fd < 0)
		return fd;
	while (len) {
		n = lkl_sys_write(fd, data, len);
		if (n <= 0)
			break;
		data += n;
		len -= n;
	}
	lkl_sys_close(fd);
	return n < 0 ? (int)n : 0;
}

/* A folder of the kernel's and what is in it into another (regular files
 * and folders: /etc of the root image has nothing else). */
static int copy_guest_tree(const char *from, const char *to)
{
	static char buf[64 << 10];
	char a[512], b[512];
	int err = 0;
	struct lkl_dir *dir = lkl_opendir(from, &err);
	struct lkl_linux_dirent64 *d;

	if (!dir)
		return -1;
	lkl_sys_mkdir(to, 0755);
	while ((d = lkl_readdir(dir)) && !err) {
		if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, ".."))
			continue;
		snprintf(a, sizeof(a), "%s/%s", from, d->d_name);
		snprintf(b, sizeof(b), "%s/%s", to, d->d_name);
		if (d->d_type == 4 /* DT_DIR */) {
			err = copy_guest_tree(a, b);
		} else {
			int in = lkl_sys_open(a, LKL_O_RDONLY, 0);
			int out = in < 0 ? -1 : lkl_sys_open(b, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);
			long n;

			if (in < 0 || out < 0) {
				host_log("gx: cannot copy %s to %s (%d, %d)\n", a, b, in, out);
				err = -1;
			}
			while (!err && (n = lkl_sys_read(in, buf, sizeof(buf))) > 0) {
				long w = lkl_sys_write(out, buf, n);

				if (w != n) {
					host_log("gx: cannot write %s (%ld)\n", b, w);
					err = -1;
				}
			}
			if (in >= 0)
				lkl_sys_close(in);
			if (out >= 0)
				lkl_sys_close(out);
		}
	}
	lkl_closedir(dir);
	return err;
}

/* A folder of the kernel's and all that is in it, away. */
static void remove_guest_tree(const char *path)
{
	char a[512];
	int err = 0;
	struct lkl_dir *dir = lkl_opendir(path, &err);
	struct lkl_linux_dirent64 *d;

	if (!dir)
		return;
	while ((d = lkl_readdir(dir))) {
		if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, ".."))
			continue;
		snprintf(a, sizeof(a), "%s/%s", path, d->d_name);
		if (d->d_type == 4 /* DT_DIR */)
			remove_guest_tree(a);
		else
			lkl_sys_unlink(a);
	}
	lkl_closedir(dir);
	lkl_sys_rmdir(path);
}

/*
 * A session that did not end as it should (the console stopped, the program
 * was closed from the HOME menu, a crash) may leave the browser's caches of
 * compiled shaders half written, and a browser that finds them so stops its
 * GPU thread for good ("Persistent cache error: 2", at every start from then
 * on: seen after the console crashed). They are only caches: after such a
 * session they go. A file in the profile says a session is on; host_exit()
 * takes it away.
 */
#define SESSION_MARK "/root/profile/.gx-session"

static void check_last_session(void)
{
	static const char *const caches[] = {
		"/root/profile/GPUPersistentCache", "/root/profile/GrShaderCache", "/root/profile/ShaderCache",
		"/root/profile/GraphiteDawnCache", "/root/profile/Default/GPUCache",
	};
	int fd = lkl_sys_open(SESSION_MARK, LKL_O_RDONLY, 0);

	if (fd >= 0) {
		lkl_sys_close(fd);
		host_log("gx: the last session did not end as it should: the browser's GPU caches go\n");
		for (unsigned i = 0; i < sizeof(caches) / sizeof(caches[0]); i++)
			remove_guest_tree(caches[i]);
	}
	write_guest_file(SESSION_MARK, "1\n", 2);
}

/*
 * The browser's policies (/etc/chromium/policies/managed). The root image is
 * read-only and has no /etc/chromium: its /etc (sixty small files) is copied
 * into memory (/run is), the policies added, and the copy put over /etc.
 *
 * - DownloadDirectory: the downloads' folder, the card's (mount_home()).
 *   With it given this way the browser never asks where to save, not even
 *   for "Save image as" or "Save link as" (download_target_determiner.cc):
 *   it asked with a dialog it has no way to show here, and nothing was
 *   saved (issue #5). Files of the same name are numbered, as always.
 * - ExtensionSettings: the extensions added from the Chrome Web Store
 *   (host_extension()), which the browser downloads, installs and updates
 *   itself. Its own button for that is greyed in a single process (the
 *   store's page has no chrome.webstorePrivate there); the extensions run
 *   all the same. The list is kept in the profile (EXTENSION_LIST), and the
 *   browser sees the policies change while it runs (it watches the folder).
 */
#define POLICY_DIR "/run/gx-etc/chromium/policies/managed"
#define EXTENSION_LIST "/root/.gx-extensions"
#define MAX_EXTENSIONS 64

/* An extension's id: 32 letters from a to p. */
static int extension_id_ok(const char *id)
{
	int n = 0;

	for (; id[n]; n++)
		if (id[n] < 'a' || id[n] > 'p')
			return 0;
	return n == 32;
}

static int read_extension_list(char ids[][33])
{
	char buf[MAX_EXTENSIONS * 34];
	int fd = lkl_sys_open(EXTENSION_LIST, LKL_O_RDONLY, 0), count = 0;
	long n = fd < 0 ? 0 : lkl_sys_read(fd, buf, sizeof(buf) - 1);

	if (fd >= 0)
		lkl_sys_close(fd);
	buf[n > 0 ? n : 0] = 0;
	for (char *line = strtok(buf, "\n"); line && count < MAX_EXTENSIONS; line = strtok(NULL, "\n"))
		if (extension_id_ok(line))
			strcpy(ids[count++], line);
	return count;
}

/* The policies file, made whole and put in place at once (a rename): the
 * browser reads it when the folder changes. */
static int multi_process;   /* -P (see there) */

static int write_policies(void)
{
	char ids[MAX_EXTENSIONS][33], text[512 + MAX_EXTENSIONS * 140];
	int count = read_extension_list(ids), n, ret;

	n = snprintf(text, sizeof(text), "{\n  \"DownloadDirectory\": \"/root/Downloads\",\n"
		     "  \"PromptForDownloadLocation\": false,\n");
	/* -P: a new tab is a site, which the renderer there serves
	 * (--renderer-process-limit=1), not Chrome's own page, which wants a
	 * process of its own: each takes places of 32 GB, and on the Switch 2
	 * a fifth process found none and the browser stopped (a new tab). */
	if (multi_process)
		n += snprintf(text + n, sizeof(text) - n,
			      "  \"NewTabPageLocation\": \"https://www.google.com/\",\n");
	n += snprintf(text + n, sizeof(text) - n, "  \"ExtensionSettings\": {");
	for (int i = 0; i < count; i++)
		n += snprintf(text + n, sizeof(text) - n,
			      "%s\n    \"%s\": { \"installation_mode\": \"normal_installed\", "
			      "\"update_url\": \"https://clients2.google.com/service/update2/crx\" }",
			      i ? "," : "", ids[i]);
	n += snprintf(text + n, sizeof(text) - n, "\n  }\n}\n");
	ret = write_guest_file(POLICY_DIR "/.chromium-nx.json.new", text, n);
	if (!ret)
		ret = lkl_sys_rename(POLICY_DIR "/.chromium-nx.json.new", POLICY_DIR "/chromium-nx.json");
	return ret;
}

/*
 * The browser downloads and updates extensions in the background, which
 * --disable-background-networking stops (no extension was installed, the
 * policy notwithstanding). Kept when there is none, for what else it
 * spares (safe browsing lists, variations, and the like); let go when there
 * is one, from the next start: an extension added while it is on waits for
 * that (host_extension() says so).
 */
static int background_networking_off;   /* extensions_networking() */

/* For cdp.c, what the store's page asks (gxExtension): op "add", "remove" or
 * "query" an extension. 1 when it is in the list after, 2 when it is and the
 * browser will install it at its next start, 0 when it is not, < 0 on an
 * error. */
int host_extension(const char *op, const char *id)
{
	char ids[MAX_EXTENSIONS][33], text[MAX_EXTENSIONS * 34];
	int count, found = -1, n = 0;

	if (!extension_id_ok(id))
		return -LKL_EINVAL;
	count = read_extension_list(ids);
	for (int i = 0; i < count; i++)
		if (!strcmp(ids[i], id))
			found = i;
	if (!strcmp(op, "query"))
		return found < 0 ? 0 : background_networking_off ? 2 : 1;
	if (!strcmp(op, "add") && found < 0) {
		if (count == MAX_EXTENSIONS)
			return -LKL_ENOSPC;
		strcpy(ids[count++], id);
	} else if (!strcmp(op, "remove") && found >= 0) {
		memmove(ids[found], ids[found + 1], (count - found - 1) * sizeof(ids[0]));
		count--;
	} else {
		return found < 0 ? 0 : background_networking_off ? 2 : 1;   /* nothing to change */
	}
	for (int i = 0; i < count; i++)
		n += snprintf(text + n, sizeof(text) - n, "%s\n", ids[i]);
	if (write_guest_file(EXTENSION_LIST, text, n) || write_policies()) {
		host_log("gx: the extensions could not be written\n");
		return -LKL_EIO;
	}
	/* To the card now: the software is mostly quit from HOME, which ends
	 * it without host_exit()'s sync, and the list was lost with it. */
	lkl_sys_sync();
	host_log("gx: extension %s: %s (%d in all)\n", id, op, count);
	return strcmp(op, "add") ? 0 : background_networking_off ? 2 : 1;
}

static void browser_policies(void)
{
	static const char copy[] = "/run/gx-etc";
	int fd = lkl_sys_open("/usr/lib/chromium", LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
	long ret;

	if (fd < 0)
		return;   /* not the browser's root */
	lkl_sys_close(fd);
	ret = copy_guest_tree("/etc", copy);
	if (!ret) {
		lkl_sys_mkdir("/run/gx-etc/chromium", 0755);
		lkl_sys_mkdir("/run/gx-etc/chromium/policies", 0755);
		lkl_sys_mkdir(POLICY_DIR, 0755);
		ret = write_policies();
	}
	if (!ret)
		ret = lkl_sys_mount((char *)copy, "/etc", NULL, LKL_MS_BIND, NULL);
	host_log("gx: the browser's policies: %s (%ld)\n", ret ? "not given" : "/etc/chromium/policies", ret);
}

/* -P (main()): Chromium as several processes, each a process of gx's
 * (gsys.c); and the library they need, written to /run by populate_root(). */
static int multi_process;
static const unsigned char *multi_process_lib;
static unsigned int multi_process_lib_len;

static int tmp_in_memory;   /* -xt: /tmp a tmpfs, as before (populate_root()) */

static void populate_root(void)
{
	static const char *const dirs[] = { "/proc", "/sys", "/dev", "/tmp", "/run", "/root" };
	static const struct {
		const char *path;
		int minor;
	} nodes[] = {
		{ "/dev/null", 3 }, { "/dev/zero", 5 }, { "/dev/full", 7 },
		{ "/dev/random", 8 }, { "/dev/urandom", 9 },
	};

	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		lkl_sys_mkdir(dirs[i], 0755);
	lkl_sys_mount("proc", "/proc", "proc", 0, NULL);
	lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL);
	/* "tmpfs" is ramfs in a kernel without an MMU. */
	lkl_sys_mount("tmpfs", "/dev", "tmpfs", 0, NULL);
	/* /tmp, a folder of the card (hostfs_nx.c), emptied at each start: a
	 * tmpfs is the kernel's memory here (192 MB, none of it can go to a
	 * disk), and the browser downloads and unpacks there the extensions it
	 * installs, 150 MB for Bitwarden ("System is deadlocked on memory", at
	 * every start since it tries again); the profile has no room either. */
	hostfs_nx_remove_tree(gx_sd_path("tmp"));
	hostfs_nx_mkdirs(gx_sd_path("tmp"));
	if (tmp_in_memory ||
	    lkl_sys_mount("none", "/tmp", "hostfs", 0, (void *)(gx_sd_path("tmp") + 1))) {
		host_log("gx: /tmp is not on the card: in memory\n");
		lkl_sys_mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
	}
	lkl_sys_mount("tmpfs", "/run", "tmpfs", 0, NULL);
	if (!profile_mounted)
		lkl_sys_mount("tmpfs", "/root", "tmpfs", 0, NULL);
	lkl_sys_mkdir("/dev/shm", 01777);
	for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++)
		lkl_sys_mknod(nodes[i].path, LKL_S_IFCHR | 0666, 1 << 8 | nodes[i].minor);
	browser_policies();
	if (multi_process_lib &&
	    write_guest_file("/run/libgxproc.so", (const char *)multi_process_lib, multi_process_lib_len))
		host_log("gx: /run/libgxproc.so could not be written\n");
#ifdef __SWITCH2__
	if (!guest_is_chromium) {
		extern const unsigned char gx_libvulkan[];
		extern const unsigned int gx_libvulkan_len;

		/* WebGPU's Vulkan: a folder of its own, in LD_LIBRARY_PATH
		 * (launcher/main.c). Not the downloads' folder, where a file
		 * from a page could take a library's place. */
		lkl_sys_mkdir("/run/gx", 0755);
		if (write_guest_file("/run/gx/libvulkan.so.1", (const char *)gx_libvulkan, gx_libvulkan_len))
			host_log("gx: no libvulkan.so.1: no WebGPU\n");
		extern const unsigned char gx_librt[];
		extern const unsigned int gx_librt_len;

		if (write_guest_file("/run/gx/librt.so.1", (const char *)gx_librt, gx_librt_len))
			host_log("gx: no librt.so.1: no media modules\n");
	}
#endif
}

/* ---------- files out of the guest ---------- */

/*
 * The screen once the console has given it up: one picture at a time, drawn
 * as a texture over the whole of it. With GLES like the guest's own graphics:
 * a plain libnx framebuffer made after the console is gone fails on its first
 * frame (seen on hardware). All of it happens on the thread that calls
 * screen_show() first.
 */
static EGLDisplay screen_display;
static EGLSurface screen_surface;
static GLint screen_blue_first;
static int screen_ready;

static int screen_open(void)
{
	static const char vertex_source[] =
		"attribute vec2 p; varying vec2 t;\n"
		"void main() { t = vec2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5); gl_Position = vec4(p, 0.0, 1.0); }\n";
	/* b is 1 for pixels that come blue first (a Wayland client's). */
	static const char fragment_source[] =
		"precision mediump float; uniform sampler2D s; uniform float b; varying vec2 t;\n"
		"void main() { vec4 c = texture2D(s, t); gl_FragColor = vec4(mix(c.rgb, c.bgr, b), 1.0); }\n";
	static const GLfloat corners[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	static const EGLint config_attribs[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
	};
	static const EGLint context_attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	const char *sources[2] = { vertex_source, fragment_source };
	EGLContext context;
	EGLConfig config;
	EGLint count = 0;
	GLuint program, texture;

	console_off();

	screen_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(screen_display, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
	    !eglChooseConfig(screen_display, config_attribs, &config, 1, &count) || count < 1) {
		host_log("gx: no EGL for the screen (%#x)\n", eglGetError());
		return -1;
	}
	screen_surface = eglCreateWindowSurface(screen_display, config, nwindowGetDefault(), NULL);
	context = eglCreateContext(screen_display, config, EGL_NO_CONTEXT, context_attribs);
	if (screen_surface == EGL_NO_SURFACE || context == EGL_NO_CONTEXT ||
	    !eglMakeCurrent(screen_display, screen_surface, screen_surface, context)) {
		host_log("gx: no EGL surface for the screen (%#x)\n", eglGetError());
		return -1;
	}

	program = glCreateProgram();
	for (int i = 0; i < 2; i++) {
		GLuint shader = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);

		glShaderSource(shader, 1, &sources[i], NULL);
		glCompileShader(shader);
		glAttachShader(program, shader);
	}
	glBindAttribLocation(program, 0, "p");
	glLinkProgram(program);
	glUseProgram(program);
	screen_blue_first = glGetUniformLocation(program, "b");
	glGenTextures(1, &texture);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, corners);
	glEnableVertexAttribArray(0);
	{
		/* All of the window, whatever its size: 1280 x 720 on the
		 * Switch, 1920 x 1080 on the Switch 2. */
		EGLint w = 1280, h = 720;

		eglQuerySurface(screen_display, screen_surface, EGL_WIDTH, &w);
		eglQuerySurface(screen_display, screen_surface, EGL_HEIGHT, &h);
		glViewport(0, 0, w > 0 ? w : 1280, h > 0 ? h : 720);
	}
	return 0;
}

/* Shows pixels of four bytes, red first or blue first; twice when the picture
 * is to stay (there are two buffers, and the screen shows either). */
static void screen_show(const u8 *pixels, int width, int height, int blue_first, int passes)
{
	if (!screen_ready && screen_open())
		return;
	screen_ready = 1;
	glUniform1f(screen_blue_first, blue_first ? 1.0f : 0.0f);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	for (int pass = 0; pass < passes; pass++) {
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		eglSwapBuffers(screen_display, screen_surface);
	}
}

/* Puts a PNG on the screen in place of the console: the page a headless
 * Chromium drew when it was asked for a picture. The text that follows only
 * goes to the log. */
static void show_picture(const char *path)
{
	png_image image = { .version = PNG_IMAGE_VERSION };
	u8 *pixels;

	if (!png_image_begin_read_from_file(&image, path))
		return;
	image.format = PNG_FORMAT_RGBA;
	pixels = malloc(PNG_IMAGE_SIZE(image));
	if (!pixels || !png_image_finish_read(&image, NULL, pixels, 0, NULL)) {
		png_image_free(&image);
		free(pixels);
		return;
	}
	host_log("gx: showing %s (%ux%u); the rest is in the log\n", path, image.width, image.height);
	sync_log();
	screen_show(pixels, image.width, image.height, 0, 2);
	host_log("gx: shown (GL error %#x)\n", glGetError());
	free(pixels);
}

/* ---------- a screen and a user for Chromium (cdp.c) ---------- */

/* Writes a number in the top left corner of a picture: the pictures per
 * second, while smoothness is what is being worked on. */
static void draw_number(u8 *pixels, int width, int height, int number)
{
	/* Digits of 3 by 5 dots, a row per three bits, top row first. */
	static const u16 digits[10] = {
		075557, 026227, 071747, 071717, 055711, 074717, 074757, 071111, 075757, 075717,
	};
	enum { DOT = 6, GAP = 3 };
	char text[8];
	int count = snprintf(text, sizeof(text), "%d", number < 0 ? 0 : number > 999 ? 999 : number);
	int box_w = count * (3 * DOT + GAP) + GAP, box_h = 5 * DOT + 2 * GAP;

	if (box_w > width || box_h > height)
		return;
	for (int y = 0; y < box_h; y++)
		memset(pixels + (size_t)y * width * 4, 0, box_w * 4);
	for (int i = 0; i < count; i++) {
		u16 shape = digits[text[i] - '0'];

		for (int dot = 0; dot < 15; dot++) {
			int x0 = GAP + i * (3 * DOT + GAP) + dot % 3 * DOT, y0 = GAP + dot / 3 * DOT;

			if (!(shape >> (14 - dot) & 1))
				continue;
			for (int y = y0; y < y0 + DOT; y++)
				for (int x = x0; x < x0 + DOT; x++)
					memcpy(pixels + ((size_t)y * width + x) * 4, "\x30\xff\x30\xff", 4);
		}
	}
}

void host_frame(const uint8_t *jpeg, size_t len)
{
	static tjhandle decoder;
	static u8 *pixels;
	static int room, frames;
	int width = 0, height = 0, subsampling = 0, colorspace = 0;

	if (!decoder)
		decoder = tjInitDecompress();
	if (!decoder || tjDecompressHeader3(decoder, jpeg, len, &width, &height, &subsampling,
					    &colorspace) || width <= 0 || height <= 0)
		return;
	if (width * height * 4 > room) {
		free(pixels);
		room = width * height * 4;
		pixels = malloc(room);
	}
	if (!pixels || tjDecompress2(decoder, jpeg, len, pixels, width, 0, height, TJPF_RGBA,
				     TJFLAG_FASTDCT))
		return;
	if (!frames++)
		host_log("gx: first picture of the page (%dx%d); the rest is in the log\n", width, height);
	draw_number(pixels, width, height, cdp_frames_per_second);
	screen_show(pixels, width, height, 0, 1);
}

/* The window of a Chromium that has one (wl.c): its pixels as they are. */
void host_present(const uint8_t *pixels, int width, int height, int stride)
{
	static u8 *packed;
	static int room;

	/* The screen is the guest's own once it draws with the GPU. */
	if (window_surface != EGL_NO_SURFACE)
		return;
	if (stride != width * 4) {
		/* GLES 2 takes rows that follow each other. */
		if (width * height * 4 > room) {
			free(packed);
			room = width * height * 4;
			packed = malloc(room);
		}
		if (!packed)
			return;
		for (int y = 0; y < height; y++)
			memcpy(packed + (size_t)y * width * 4, pixels + (size_t)y * stride, width * 4);
		pixels = packed;
	}
	screen_show(pixels, width, height, 1, 1);
}

/*
 * The user: a finger on the screen is a finger on the page; the sticks
 * scroll; R is the Enter key and L the Backspace key. With the Chromium that
 * has a window (wl.c), the d-pad moves the focus about the page, A chooses
 * what has it (text gets the keyboard) and Y brings up the keyboard on the
 * address. With the headless one
 * (cdp.c), the d-pad scrolls too, A asks for text to type, B goes back, X
 * reloads and Y asks for an address. (+ quits, in main().)
 */
static int ask_text(const char *guide, const char *initial, char *out, size_t room)
{
	SwkbdConfig keyboard;
	Result rc = swkbdCreate(&keyboard, 0);

	out[0] = 0;
	if (R_FAILED(rc))
		return 0;
	swkbdConfigMakePresetDefault(&keyboard);
	swkbdConfigSetGuideText(&keyboard, guide);
	swkbdConfigSetInitialText(&keyboard, initial);
	rc = swkbdShow(&keyboard, out, room);
	swkbdClose(&keyboard);
	return R_SUCCEEDED(rc) && out[0];
}

static int wayland;   /* -w: the program wants a Wayland display (wl.c) */
/* -T: YouTube's TV page. It sends other browsers to the desktop site, so the
 * browser says it is the Switch's own; it fills the screen, and B is its Back
 * key (Escape) rather than the page history. */
static int tv_mode;
static int start_full_screen;   /* -F */
static int stay_720p;           /* -l */
static int tv_4k;               /* -4: 3840 x 2160 on a TV */

/* 1920 x 1080 in the dock, 1280 x 720 out of it (wl.h); said to wl.c when
 * it changes. On the Switch 2, whose own screen is 1920 x 1080, that in both:
 * pages are laid out the same, and drawn as sharp as each screen is. */
static u64 screen_changed;   /* when tv_screen() last changed it */

#ifdef __SWITCH2__
#define HANDHELD_WIDTH 1920
#define HANDHELD_HEIGHT 1080
#else
#define HANDHELD_WIDTH 1280
#define HANDHELD_HEIGHT 720
#endif

static void tv_screen(void)
{
	static int was = -1;
	int docked = appletGetOperationMode() == AppletOperationMode_Console;
	int width = docked ? (tv_4k ? 3840 : 1920) : HANDHELD_WIDTH;
	int height = docked ? (tv_4k ? 2160 : 1080) : HANDHELD_HEIGHT;

	if (docked == was)
		return;
	if (was >= 0)
		screen_changed = armGetSystemTick();
	was = docked;
	wl_set_screen(width, height);
	host_log("gx: %s: %d x %d\n", docked ? "on a TV" : "handheld", width, height);
}

int host_ask_text(char *text, size_t room)
{
	char initial[512];

	snprintf(initial, sizeof(initial), "%s", text);
	return ask_text("Text", initial, text, room);
}

/* The same for a field the client says what it is (wl.c, text-input-v3):
 * an address, a password (hidden, no initial text), or any text. 1 when the
 * user typed something and chose OK. */
int host_ask_text_for(const char *guide, int password, char *text, size_t room)
{
	SwkbdConfig keyboard;
	char initial[1024];
	Result rc;

	snprintf(initial, sizeof(initial), "%s", text);
	text[0] = 0;
	if (R_FAILED(swkbdCreate(&keyboard, 0)))
		return 0;
	if (password)
		swkbdConfigMakePresetPassword(&keyboard);
	else
		swkbdConfigMakePresetDefault(&keyboard);
	swkbdConfigSetGuideText(&keyboard, guide);
	if (!password)
		swkbdConfigSetInitialText(&keyboard, initial);
	rc = swkbdShow(&keyboard, text, room);
	swkbdClose(&keyboard);
	return R_SUCCEEDED(rc);
}

/* What host_input() still has to give, when one look at the pad makes more
 * than one thing. */
#define QUEUED 64
static struct cdp_input queued[QUEUED];
static int queue_head, queue_count;
static int quit_wanted;   /* Quit, chosen in the overlay */
static int to_launcher;   /* and the launcher after (the overlay's Launcher) */

static void push(int type, int x, int y)
{
	struct cdp_input *q;

	if (queue_count == QUEUED)
		return;
	q = &queued[(queue_head + queue_count++) % QUEUED];
	q->type = type;
	q->x = x;
	q->y = y;
	q->finger = 0;
	q->text[0] = 0;
}

static void push_touch(int type, int finger, int x, int y)
{
	push(type, x, y);
	if (queue_count)
		queued[(queue_head + queue_count - 1) % QUEUED].finger = finger;
}

/* Keyboard and mouse mode (chosen in the overlay): the pad is a keyboard and
 * a mouse, for games made for them. What each input gives (keys.h) is the
 * launcher's to change: -K<key>,<key>,... in the order of keys.h. */
static const u64 game_buttons[GX_INPUTS] = {
	HidNpadButton_StickLUp, HidNpadButton_StickLDown, HidNpadButton_StickLLeft, HidNpadButton_StickLRight,
	HidNpadButton_A, HidNpadButton_B, HidNpadButton_X, HidNpadButton_Y,
	HidNpadButton_L, HidNpadButton_R, HidNpadButton_ZL, HidNpadButton_ZR,
	HidNpadButton_Up, HidNpadButton_Down, HidNpadButton_Left, HidNpadButton_Right,
	HidNpadButton_Minus, HidNpadButton_StickL, HidNpadButton_StickR,
};
static int game_bindings[GX_INPUTS];
static u64 game_held;

static void game_bindings_parse(const char *list)
{
	for (int i = 0; i < GX_INPUTS; i++)
		game_bindings[i] = gx_inputs[i].default_key;
	for (int i = 0; list && *list && i < GX_INPUTS; i++) {
		char *end;
		long key = strtol(list, &end, 0);

		if (end == list)
			break;
		game_bindings[i] = (int)key;
		list = *end == ',' ? end + 1 : end;
	}
}

static void game_key(int key, int down)
{
	if (!key)
		return;
	if (key == GX_WHEEL_UP || key == GX_WHEEL_DOWN) {
		/* A notch of the wheel for each press. */
		if (down)
			push(CDP_SCROLL, 0, key == GX_WHEEL_UP ? -53 : 53);
	} else if (key >= 0x110) {
		push(CDP_BUTTON, key, down);
	} else {
		push(down ? CDP_KEY_DOWN : CDP_KEY_UP, key, 0);
	}
}

/*
 * A keyboard on the console (USB, or one a tool says is there): its keys go
 * to the window as they are, by their Linux numbers, the modifiers with them
 * (wl.c tells the client which are held). HID usage to Linux key: the table
 * of Linux's hid-input.c, up to the keypad, then the modifiers.
 */
static const unsigned char hid_keys[0x70] = {
	  0,  0,  0,  0, 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38,
	 50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,  2,  3,
	  4,  5,  6,  7,  8,  9, 10, 11, 28,  1, 14, 15, 57, 12, 13, 26,
	 27, 43, 43, 39, 40, 41, 51, 52, 53, 58, 59, 60, 61, 62, 63, 64,
	 65, 66, 67, 68, 87, 88, 99, 70,119,110,102,104,111,107,109,106,
	105,108,103, 69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71,
	 72, 73, 82, 83, 86,127,116,117,183,184,185,186,187,188,189,190,
};
static const unsigned char hid_modifier_keys[8] = { 29, 42, 56, 125, 97, 54, 100, 126 };

static void keyboard_poll(void)
{
	static u64 was[4];
	static int ready;
	HidKeyboardState state;
	u64 keys[4];

	if (!ready) {
		hidInitializeKeyboard();
		ready = 1;
	}
	if (!hidGetKeyboardStates(&state, 1))
		return;
	memcpy(keys, state.keys, sizeof(keys));
	/* The modifiers held, also when only said apart from the keys. */
	if (state.modifiers & HidKeyboardModifier_Control)
		keys[3] |= 1ULL << (0xe0 - 0xc0);
	if (state.modifiers & HidKeyboardModifier_Shift)
		keys[3] |= 1ULL << (0xe1 - 0xc0);
	if (state.modifiers & HidKeyboardModifier_LeftAlt)
		keys[3] |= 1ULL << (0xe2 - 0xc0);
	if (state.modifiers & HidKeyboardModifier_Gui)
		keys[3] |= 1ULL << (0xe3 - 0xc0);
	if (state.modifiers & HidKeyboardModifier_RightAlt)
		keys[3] |= 1ULL << (0xe6 - 0xc0);
	/* Modifiers down first and up last, so that they are held around the
	 * keys that came with them. */
	for (int pass = 0; pass < 3; pass++)
		for (int usage = 4; usage < 256; usage++) {
			int modifier = usage >= 0xe0 && usage <= 0xe7;
			int now = (int)(keys[usage / 64] >> (usage % 64)) & 1;
			int before = (int)(was[usage / 64] >> (usage % 64)) & 1;
			int key = modifier ? hid_modifier_keys[usage - 0xe0] : usage < 0x70 ? hid_keys[usage] : 0;
			/* 0: modifiers down, 1: the other keys, 2: modifiers up */
			int its_pass = !modifier ? 1 : now ? 0 : 2;

			if (now == before || !key || pass != its_pass)
				continue;
			push(now ? CDP_KEY_DOWN : CDP_KEY_UP, key, 0);
		}
	memcpy(was, keys, sizeof(was));
}

/* Everything held is let go: when the overlay opens, or the mode changes. */
static void game_release(void)
{
	for (int i = 0; i < GX_INPUTS; i++)
		if (game_held & game_buttons[i])
			game_key(game_bindings[i], 0);
	game_held = 0;
}

static void game_input(PadState *pad)
{
	static u64 last;
	static float carry_x, carry_y;
	u64 held = padGetButtons(pad), now = armGetSystemTick();
	HidAnalogStickState stick = padGetStickPos(pad, 1);
	float seconds = armTicksToNs(now - last) / 1e9f, v[2] = { stick.x / 32767.0f, -stick.y / 32767.0f };

	for (int i = 0; i < GX_INPUTS; i++)
		if ((held ^ game_held) & game_buttons[i])
			game_key(game_bindings[i], !!(held & game_buttons[i]));
	game_held = held;
	/* The right stick moves the mouse: slowly near the middle, up to 1000
	 * pixels a second, however often the pad is looked at. */
	last = now;
	if (seconds > 0.05f)
		seconds = 0.05f;
	for (int i = 0; i < 2; i++) {
		float a = fabsf(v[i]);

		a = a < 0.12f ? 0 : (a - 0.12f) / 0.88f;
		v[i] = copysignf(a * a * 10.0f * overlay_settings()->stick_speed * seconds, v[i]);
	}
	carry_x += v[0];
	carry_y += v[1];
	if ((int)carry_x || (int)carry_y) {
		push(CDP_MOTION, (int)carry_x, (int)carry_y);
		carry_x -= (int)carry_x;
		carry_y -= (int)carry_y;
	}
}

/*
 * Controller mode (chosen in the overlay): pages see the pad as a game
 * controller, through the Gamepad API. Chromium finds controllers the way it
 * does on any Linux: devices of the input subsystem in sysfs that udev has
 * marked as joysticks, read through joydev (/dev/input/js*). So the kernel
 * is given one (uinput) when it starts, before Chromium looks, and what udev
 * would have written about it is written here (there is no udev). It says it
 * is an Xbox 360 pad, with the buttons and axes of Linux's driver for one, so
 * that Chromium maps it as a standard controller. The buttons go by where they
 * are: the Switch's B is the Xbox's A.
 */
#define UI_DEV_CREATE 0x5501
#define UI_DEV_SETUP 0x405c5503
#define UI_ABS_SETUP 0x401c5504
#define UI_SET_EVBIT 0x40045564
#define UI_SET_KEYBIT 0x40045565
#define UI_SET_ABSBIT 0x40045567
#define EV_SYN 0
#define EV_KEY 1
#define EV_ABS 3

static int gamepad_fd = -1;

/* Linux's buttons of an Xbox 360 pad, in the order joydev numbers them, and
 * the Switch buttons that press them (0: none, the Xbox button). */
static const struct {
	int code;
	u64 button;
} gamepad_buttons[] = {
	{ 0x130, HidNpadButton_B },       /* BTN_A */
	{ 0x131, HidNpadButton_A },       /* BTN_B */
	{ 0x133, HidNpadButton_Y },       /* BTN_X */
	{ 0x134, HidNpadButton_X },       /* BTN_Y */
	{ 0x136, HidNpadButton_L },       /* BTN_TL */
	{ 0x137, HidNpadButton_R },       /* BTN_TR */
	{ 0x13a, HidNpadButton_Minus },   /* BTN_SELECT */
	{ 0x13b, 0 },                     /* BTN_START: + let go quickly, see gamepad_input() */
	{ 0x13c, 0 },                     /* BTN_MODE */
	{ 0x13d, HidNpadButton_StickL },  /* BTN_THUMBL */
	{ 0x13e, HidNpadButton_StickR },  /* BTN_THUMBR */
};
/* Its axes: the sticks, the triggers (0 to 255), the d-pad (-1 to 1). */
enum { AX_X, AX_Y, AX_Z, AX_RX, AX_RY, AX_RZ, AX_HAT_X, AX_HAT_Y, AXES };
static const int gamepad_axis_codes[AXES] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x10, 0x11 };
static int gamepad_state[sizeof(gamepad_buttons) / sizeof(gamepad_buttons[0]) + AXES];

static void read_small_file(const char *path, char *out, size_t room)
{
	int fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
	long n = fd >= 0 ? lkl_sys_read(fd, out, room - 1) : 0;

	out[n > 0 ? n : 0] = 0;
	if (fd >= 0)
		lkl_sys_close(fd);
}

static void write_small_file(const char *path, const char *text)
{
	int fd = lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);

	if (fd >= 0) {
		lkl_sys_write(fd, text, strlen(text));
		lkl_sys_close(fd);
	}
}

static void gamepad_create(void)
{
	struct {
		uint16_t bustype, vendor, product, version;
		char name[80];
		uint32_t ff_effects_max;
	} setup = { 0x03, 0x045e, 0x028e, 0x0114, "Microsoft X-Box 360 pad", 0 };
	struct {
		uint16_t code, pad;
		int32_t value, minimum, maximum, fuzz, flat, resolution;
	} axis;
	char path[64], dev[32];
	int fd;

	lkl_sys_mknod("/dev/uinput", LKL_S_IFCHR | 0600, 10 << 8 | 223);
	fd = lkl_sys_open("/dev/uinput", LKL_O_WRONLY | LKL_O_NONBLOCK, 0);
	if (fd < 0) {
		host_log("gx: no controller for pages: no uinput (%d)\n", fd);
		return;
	}
	lkl_sys_ioctl(fd, UI_SET_EVBIT, EV_KEY);
	for (size_t i = 0; i < sizeof(gamepad_buttons) / sizeof(gamepad_buttons[0]); i++)
		lkl_sys_ioctl(fd, UI_SET_KEYBIT, gamepad_buttons[i].code);
	lkl_sys_ioctl(fd, UI_SET_EVBIT, EV_ABS);
	for (int i = 0; i < AXES; i++) {
		memset(&axis, 0, sizeof(axis));
		axis.code = gamepad_axis_codes[i];
		axis.minimum = i == AX_Z || i == AX_RZ ? 0 : i >= AX_HAT_X ? -1 : -32768;
		axis.maximum = i == AX_Z || i == AX_RZ ? 255 : i >= AX_HAT_X ? 1 : 32767;
		lkl_sys_ioctl(fd, UI_SET_ABSBIT, axis.code);
		lkl_sys_ioctl(fd, UI_ABS_SETUP, (long)&axis);
	}
	if (lkl_sys_ioctl(fd, UI_DEV_SETUP, (long)&setup) < 0 || lkl_sys_ioctl(fd, UI_DEV_CREATE, 0) < 0) {
		host_log("gx: no controller for pages: uinput said no\n");
		lkl_sys_close(fd);
		return;
	}
	gamepad_fd = fd;
	/* Its nodes in /dev, and udev's word that they are a joystick. */
	lkl_sys_mkdir("/dev/input", 0755);
	lkl_sys_mkdir("/run/udev", 0755);
	lkl_sys_mkdir("/run/udev/data", 0755);
	for (int kind = 0; kind < 2; kind++)
		for (int n = 0; n < 8; n++) {
			unsigned major, minor;

			snprintf(path, sizeof(path), "/sys/class/input/%s%d/dev", kind ? "event" : "js", n);
			read_small_file(path, dev, sizeof(dev));
			if (sscanf(dev, "%u:%u", &major, &minor) != 2)
				continue;
			snprintf(path, sizeof(path), "/dev/input/%s%d", kind ? "event" : "js", n);
			lkl_sys_mknod(path, LKL_S_IFCHR | 0666, major << 8 | minor);
			snprintf(path, sizeof(path), "/run/udev/data/c%u:%u", major, minor);
			write_small_file(path, "I:1000000\nE:ID_INPUT=1\nE:ID_INPUT_JOYSTICK=1\n"
					       "E:ID_BUS=usb\nE:ID_VENDOR_ID=045e\nE:ID_MODEL_ID=028e\n");
			host_log("gx: a controller for pages: /dev/input/%s%d (%u:%u)\n", kind ? "event" : "js", n,
				 major, minor);
		}
}

static void gamepad_send(int type, int code, int value)
{
	struct {
		int64_t seconds, microseconds;
		uint16_t type, code;
		int32_t value;
	} event = { 0, 0, (uint16_t)type, (uint16_t)code, value };

	lkl_sys_write(gamepad_fd, (const char *)&event, sizeof(event));
}

/* The pad as it is now (neutral: nothing pressed), to Chromium. + pressed
 * and let go within half a second is Start, held longer the overlay. */
static u64 gamepad_start_until;   /* Start is pressed until then (gamepad_plus()) */

static void gamepad_input(PadState *pad, int neutral)
{
	const int buttons = sizeof(gamepad_buttons) / sizeof(gamepad_buttons[0]);
	u64 held = neutral ? 0 : padGetButtons(pad), now = armGetSystemTick();
	HidAnalogStickState left = neutral ? (HidAnalogStickState){ 0 } : padGetStickPos(pad, 0);
	HidAnalogStickState right = neutral ? (HidAnalogStickState){ 0 } : padGetStickPos(pad, 1);
	int state[sizeof(gamepad_state) / sizeof(gamepad_state[0])], changed = 0;

	if (gamepad_fd < 0)
		return;
	for (int i = 0; i < buttons; i++)
		state[i] = gamepad_buttons[i].button && (held & gamepad_buttons[i].button);
	state[7] = !neutral && gamepad_start_until && now < gamepad_start_until;   /* Start */
	if (!state[7])
		gamepad_start_until = 0;
	state[buttons + AX_X] = left.x;
	state[buttons + AX_Y] = -left.y;
	state[buttons + AX_RX] = right.x;
	state[buttons + AX_RY] = -right.y;
	state[buttons + AX_Z] = held & HidNpadButton_ZL ? 255 : 0;
	state[buttons + AX_RZ] = held & HidNpadButton_ZR ? 255 : 0;
	state[buttons + AX_HAT_X] = (held & HidNpadButton_Right ? 1 : 0) - (held & HidNpadButton_Left ? 1 : 0);
	state[buttons + AX_HAT_Y] = (held & HidNpadButton_Down ? 1 : 0) - (held & HidNpadButton_Up ? 1 : 0);
	for (int i = 0; i < buttons + AXES; i++) {
		if (state[i] == gamepad_state[i])
			continue;
		if (i < buttons)
			gamepad_send(EV_KEY, gamepad_buttons[i].code, state[i]);
		else
			gamepad_send(EV_ABS, gamepad_axis_codes[i - buttons], state[i]);
		gamepad_state[i] = state[i];
		changed = 1;
	}
	if (changed)
		gamepad_send(EV_SYN, 0, 0);
}

/* + in controller mode: 1 when it has been held long enough to open the
 * overlay; let go sooner, it presses Start for a tenth of a second. */
static int gamepad_plus(PadState *pad, u64 down)
{
	static u64 since;
	static int used;
	u64 now = armGetSystemTick();

	if (padGetButtons(pad) & HidNpadButton_Plus) {
		/* Only a press seen from its start: not the + that closed the
		 * overlay, still held. */
		if (!since && !(down & HidNpadButton_Plus))
			return 0;
		if (!since) {
			since = now;
			used = 0;
		}
		if (!used && armTicksToNs(now - since) > 500000000ULL) {
			used = 1;
			return 1;
		}
		return 0;
	}
	if (since && !used)
		gamepad_start_until = now + armNsToTicks(100000000ULL);
	since = 0;
	return 0;
}

/*
 * -F: the window goes full screen by itself, as the + menu does it, once it is
 * there. 1 when F11 is to be pressed. A key pressed before the window's own
 * shortcuts are loaded is lost: again, every 6 s until it is full screen. (Two
 * of them taken one after the other undo each other: it is looked at for a
 * while longer when there were several.)
 */
static int full_screen_at_start(void)
{
	static u64 seen, pressed, full;
	static int presses;
	u64 now = host_now_ns();

	if (!start_full_screen || guest_is_chromium)
		return 0;
	if (!seen) {
		if (wl_has_window())
			seen = now;
		return 0;
	}
	if (wl_full_screen()) {
		if (!full)
			full = now;
		if (presses < 2 || now - full > 8000000000ULL)
			start_full_screen = 0;
		return 0;
	}
	full = 0;
	if (now - seen < 4000000000ULL || (pressed && now - pressed < 6000000000ULL))
		return 0;
	if (presses >= 8) {
		start_full_screen = 0;
		return 0;
	}
	pressed = now;
	presses++;
	host_log("gx: full screen asked for (%d)\n", presses);
	return 1;
}

/* The overlay's settings changed (overlay.c): what is not read where it is
 * used, the keyboard's layout, is said to wl.c. Also once at the start. */
static void settings_taken_up(void)
{
	static int layout = -1;

	if (layout != overlay_settings()->layout && queue_count < QUEUED) {
		layout = overlay_settings()->layout;
		push(CDP_KEYMAP, layout, 0);
		snprintf(queued[(queue_head + queue_count - 1) % QUEUED].text, sizeof(queued[0].text), "%s",
			 overlay_layout_code(layout));
	}
}

/* What the Settings page says of the console: its memory. */
static void settings_info(void)
{
	u64 total = 0, used = 0;
	char line[160];

	svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
	svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
	snprintf(line, sizeof(line), "Memory: %lu MB free of %lu MB", (unsigned long)((total - used) >> 20),
		 (unsigned long)(total >> 20));
	overlay_info(line);
}

/* What was chosen in the overlay; it closes. */
static int overlay_chose(int what, struct cdp_input *in)
{
	if (what == OVERLAY_NONE)
		return 0;
	/* From the Settings page, which stays open. */
	if (what == OVERLAY_SETTINGS) {
		settings_taken_up();
		return 0;
	}
	if (what == OVERLAY_ZOOM_IN || what == OVERLAY_ZOOM_OUT) {
		/* Control and a notch of the wheel: Firefox's zoom, whatever
		 * the keyboard's layout. */
		push(CDP_KEY_DOWN, 29, 0);
		push(CDP_SCROLL, 0, what == OVERLAY_ZOOM_IN ? -53 : 53);
		push(CDP_KEY_UP, 29, 0);
		return 0;
	}
	if (what == OVERLAY_ZOOM_RESET) {
		in->type = CDP_CONTROL_KEY;
		in->x = 11;   /* 0 */
		return 1;
	}
	overlay_close();
	switch (what) {
	case OVERLAY_FULL_SCREEN:
		in->type = CDP_KEY;
		in->x = 87;   /* F11 */
		return 1;
	case OVERLAY_ORIENTATION:
		wl_set_portrait(!wl_portrait());
		return 0;
	case OVERLAY_COPY:
	case OVERLAY_PASTE:
		in->type = CDP_CONTROL_KEY;
		in->x = what == OVERLAY_COPY ? 46 /* C */ : 47 /* V */;
		return 1;
	case OVERLAY_PICKED: {
		/* The card is /root/SD in the guest (mount_home()). */
		char path[1100];

		snprintf(path, sizeof(path), "/root/SD/%s", overlay_picked() + strlen("sdmc:/"));
		cdp_file_chosen(path);
		return 0;
	}
	case OVERLAY_KEYBOARD:
		if (ask_text("Text to type", "", in->text, sizeof(in->text))) {
			in->type = CDP_TEXT;
			return 1;
		}
		return 0;
	case OVERLAY_LAUNCHER:
		to_launcher = 1;
		/* fall through */
	case OVERLAY_QUIT:
		__atomic_store_n(&quit_wanted, 1, __ATOMIC_SEQ_CST);
		return 0;
	}
	return 0;
}

/* The browser's controls (overlay mode Browser): the left stick moves a
 * mouse pointer, which A clicks with while it is shown; the right stick
 * scrolls, both ways. The pointer is drawn over the screen by glwin.c
 * (gl_cursor()); it goes when a finger or the d-pad is used. */
static int cursor_shown, a_is_click, zr_is_click;
static u64 cursor_moved;   /* when it last moved or went: the page is drawn meanwhile */

static void cursor_hide(u64 now)
{
	if (cursor_shown) {
		cursor_shown = 0;
		cursor_moved = now;
	}
}

#ifdef __SWITCH2__
/*
 * The Joy-Con 2 as a mouse (libounce's PadPointer): slid on a table, its
 * sensor moves the pointer, its L/ZL or R/ZR click (left, and right or
 * middle if the system says so) and its stick is the wheel. The system
 * reports a Joy-Con as a pointer even in the hand, so the mouse is in use
 * once it has really moved (MOUSE_START units), and until it has done
 * nothing for MOUSE_IDLE_NS; meanwhile L, R, ZL and ZR are its buttons and
 * not the browser's keys. Positions are in the window's units (wl.h).
 */
#define MOUSE_START 6
#define MOUSE_IDLE_NS 3000000000ULL

static PadPointer joycon;
static int joycon_state;      /* 0 not yet, 1 ready, -1 none */
static u64 joycon_last;       /* when it last moved or clicked, in use */
static u32 joycon_held;       /* the buttons the page was told are down */

static int joycon_mouse(PadState *pad, u64 now)
{
	static int travel;
	static u64 travel_since;
	static int said;
	static const struct { u32 bit; int code; } buttons[] = {
		{ HidMouseButton_Left, 0x110 }, { HidMouseButton_Right, 0x111 }, { HidMouseButton_Middle, 0x112 },
	};
	int moved, in_use;

	if (!joycon_state) {
		Result rc = padPointerInitialize(&joycon, wl_width, wl_height);

		joycon_state = R_SUCCEEDED(rc) ? 1 : -1;
		host_log("gx: Joy-Con mouse: %s (%#x)\n", joycon_state > 0 ? "ready" : "none", rc);
	}
	if (joycon_state < 0)
		return 0;
	padPointerUpdate(&joycon, pad);
	if (!joycon.active)
		return 0;
	moved = abs(joycon.delta_x) + abs(joycon.delta_y);
	in_use = joycon_last && armTicksToNs(now - joycon_last) < MOUSE_IDLE_NS;
	if (!in_use && moved) {
		/* Out of use: enough of a slide, and not a tremble in the hand. */
		if (armTicksToNs(now - travel_since) > 300000000ULL)
			travel = 0;
		if (!travel)
			travel_since = now;
		travel += moved;
		if (travel >= MOUSE_START) {
			in_use = 1;
			travel = 0;
			if (said < 3 && ++said)
				host_log("gx: Joy-Con mouse in use (%s)\n",
					 joycon.side == PadPointerSide_Left ? "left" : "right");
		}
	}
	if (!in_use) {
		/* Out of use, what it held is let go. */
		for (unsigned i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++)
			if (joycon_held & buttons[i].bit)
				push(CDP_BUTTON, buttons[i].code, 0);
		joycon_held = 0;
		return 0;
	}
	if (moved || joycon.wheel_delta_y || joycon.buttons_cur != joycon_held)
		joycon_last = now;
	if (moved) {
		/* The overlay's Joy-Con mouse speed. */
		static float carry_x, carry_y;
		float k = overlay_settings()->joycon_speed / 100.0f;

		cursor_shown = 1;
		cursor_moved = now;
		carry_x += joycon.delta_x * k;
		carry_y += joycon.delta_y * k;
		if ((int)carry_x || (int)carry_y) {
			push(CDP_MOTION, (int)carry_x, (int)carry_y);
			carry_x -= (int)carry_x;
			carry_y -= (int)carry_y;
		}
	}
	if (joycon.wheel_delta_y) {
		/* The stick, each update: 1 just pushed to 9 or so all the way.
		 * As a wheel's notches (53 pixels each), a touch of it went down
		 * a page. As the right stick scrolls (browser_sticks()): from a
		 * fifth of Wayland's unit a step to 3, the further the faster. */
		int w = joycon.wheel_delta_y;
		float a = abs(w) > 10 ? 1 : abs(w) / 10.0f;
		int fine = (int)((0.2f + 2.8f * a * a) * 256 * overlay_settings()->scroll_speed / 100);

		if (overlay_settings()->reverse_scroll)
			fine = -fine;
		push(CDP_SCROLL_FINE, 0, w > 0 ? -fine : fine);
	}
	for (unsigned i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++)
		if ((joycon.buttons_cur ^ joycon_held) & buttons[i].bit) {
			cursor_shown = 1;
			cursor_moved = now;
			push(CDP_BUTTON, buttons[i].code, !!(joycon.buttons_cur & buttons[i].bit));
		}
	joycon_held = joycon.buttons_cur;
	return 1;
}
#endif

/*
 * A USB mouse (the system's HID mouse): it moves the pointer, its buttons
 * click and its wheel scrolls, in every mode of the + menu. Its position is
 * the system's, on a screen of 1280 x 720 as the window's units are; its
 * moves are taken, as the Joy-Con's.
 */
static void usb_mouse(u64 now)
{
	static int ready, said;
	static u64 seen;
	static u32 held;
	static float carry_x, carry_y;
	static const struct { u32 bit; int code; } buttons[] = {
		{ HidMouseButton_Left, 0x110 }, { HidMouseButton_Right, 0x111 }, { HidMouseButton_Middle, 0x112 },
		{ HidMouseButton_Back, 0x113 }, { HidMouseButton_Forward, 0x114 },   /* BTN_SIDE, BTN_EXTRA: back, forward */
	};
	HidMouseState states[17];
	size_t count;
	int wheel_x = 0, wheel_y = 0, dx = 0, dy = 0;
	u32 now_buttons;

	if (!ready) {
		hidInitializeMouse();
		ready = 1;
	}
	/* Every sample since the last look (the newest first): a notch of the
	 * wheel is in one only, and the pad is looked at less often. */
	count = hidGetMouseStates(states, 17);
	if (!count || !(states[0].attributes & HidMouseAttribute_IsConnected) || states[0].sampling_number == seen)
		return;
	for (size_t i = 0; i < count && states[i].sampling_number > seen; i++) {
		dx += states[i].delta_x;
		dy += states[i].delta_y;
		wheel_x += states[i].wheel_delta_x;
		wheel_y += states[i].wheel_delta_y;
	}
	seen = states[0].sampling_number;
	now_buttons = states[0].buttons;
	if (!said && ++said)
		host_log("gx: a USB mouse\n");
	if (dx || dy) {
		/* The overlay's USB mouse speed. */
		float k = overlay_settings()->mouse_speed / 100.0f;

		cursor_shown = 1;
		cursor_moved = now;
		carry_x += dx * k;
		carry_y += dy * k;
		if ((int)carry_x || (int)carry_y) {
			push(CDP_MOTION, (int)carry_x, (int)carry_y);
			carry_x -= (int)carry_x;
			carry_y -= (int)carry_y;
		}
	}
	if (wheel_x || wheel_y) {
		static int told;

		if (told < 12 && ++told)
			host_log("gx: USB mouse wheel: x %d, y %d\n", wheel_x, wheel_y);
	}
	/* A notch: 120ths of one, or one. A wheel is the wheel: not reversed.
	 * The HID service's WheelDeltaX is the wheel that turns up and down
	 * (as SDL reads it); WheelDeltaY, a wheel's tilt to the sides. */
	if (wheel_x) {
		int notches = abs(wheel_x) >= 120 ? wheel_x / 120 : wheel_x;

		push(CDP_SCROLL, 0, -notches * 53);
	}
	if (wheel_y) {
		int notches = abs(wheel_y) >= 120 ? wheel_y / 120 : wheel_y;

		push(CDP_SCROLL, notches * 53, 0);
	}
	for (unsigned i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++)
		if ((now_buttons ^ held) & buttons[i].bit) {
			cursor_shown = 1;
			cursor_moved = now;
			push(CDP_BUTTON, buttons[i].code, !!(now_buttons & buttons[i].bit));
		}
	held = now_buttons;
}

static void browser_sticks(PadState *pad, u64 now)
{
	static u64 last, last_scroll;
	static float carry_x, carry_y;
	HidAnalogStickState l = padGetStickPos(pad, 0), r = padGetStickPos(pad, 1);
	float seconds = last ? armTicksToNs(now - last) / 1e9f : 0, v[2] = { l.x / 32767.0f, -l.y / 32767.0f };
	int moving = 0;

	/* Portrait: the console is held turned, its left side up. */
	if (wl_portrait()) {
		HidAnalogStickState t = l;

		v[0] = t.y / 32767.0f;
		v[1] = t.x / 32767.0f;
		t = r;
		r.x = t.y;
		r.y = -t.x;
	}

	last = now;
	if (seconds > 0.05f)
		seconds = 0.05f;
	for (int i = 0; i < 2; i++) {
		float a = fabsf(v[i]);

		a = a < 0.15f ? 0 : (a - 0.15f) / 0.85f;
		moving |= a > 0;
		/* Up to 900 pixels a second, slowly near the middle (and the
		 * overlay's Stick pointer speed). */
		v[i] = copysignf(a * a * 9.0f * overlay_settings()->stick_speed * seconds, v[i]);
	}
	if (moving) {
		cursor_shown = 1;
		cursor_moved = now;
		carry_x += v[0];
		carry_y += v[1];
		if ((int)carry_x || (int)carry_y) {
			push(CDP_MOTION, (int)carry_x, (int)carry_y);
			carry_x -= (int)carry_x;
			carry_y -= (int)carry_y;
		}
	}
	/* The right stick: sixty steps a second at most, one per picture. A
	 * step of Wayland's unit is about 13 pixels to Chromium, so the steps
	 * are fractions of one: from a fifth (150 pixels a second) just past
	 * the middle to 3.2 (2400 a second) pushed all the way. Whole units,
	 * the slowest was 800 a second and the fastest too fast to read. */
	if (armTicksToNs(now - last_scroll) > 16000000ULL &&
	    (abs(r.x) > 6000 || abs(r.y) > 6000)) {
		float sx = abs(r.x) > 6000 ? (abs(r.x) - 6000) / 26767.0f : 0;
		float sy = abs(r.y) > 6000 ? (abs(r.y) - 6000) / 26767.0f : 0;
		int speed = overlay_settings()->scroll_speed;
		int fx = abs(r.x) > 6000 ? (int)((0.2f + 3.0f * sx * sx) * 256 * speed / 100) : 0;
		int fy = abs(r.y) > 6000 ? (int)((0.2f + 3.0f * sy * sy) * 256 * speed / 100) : 0;

		if (overlay_settings()->reverse_scroll) {
			fx = -fx;
			fy = -fy;
		}
		last_scroll = now;
		push(CDP_SCROLL_FINE, r.x > 0 ? fx : -fx, r.y > 0 ? -fy : fy);
	}
}

/* The page drawn at every frame while something of ours over it changes:
 * the overlay, or the pointer moving (cdp_repaint()); and for a while after
 * the console went into its dock or out of it, when the screen is made
 * again and shows nothing until it is drawn on (tv_screen()). */
#ifdef __SWITCH2__
/*
 * The pointer shown at the pace it moves whatever the page does: drawn over
 * the page's last picture by a thread of ours (glwin_repaint()) when the
 * guest has drawn nothing for POINTER_LATE_NS. Over the guest's pictures
 * only, it went at the pace of the page, which was a slow one while a page
 * loaded or ran a lot of script. The overlay the same way.
 */
/* Looked at every 4 ms; a picture when nothing was shown for 10 (ours or
 * the guest's): at 60 a second the guest's carry the pointer, slower and
 * ours go between them. Waiting 20 ms after the guest's, it was late. */
#define POINTER_TICK_NS 4000000ULL
#define POINTER_LATE_NS 10000000ULL

static volatile int painter_works;   /* glwin_repaint() has shown the screen */

static void pointer_painter(void *arg)
{
	u64 shown = 0, report = 0, ours = 0;
	int failures = 0;
	unsigned pictures = 0, popups_shown = 0, badge_shown = 0;
	int open_shown = 0;

	(void)arg;
	for (;;) {
		u64 now_ns = host_now_ns();
		u64 moved = cursor_moved;
		int open = overlay_is_open();
		unsigned popups = wl_popup_version;   /* a menu's picture (wl.c) */
		/* The microphone's badge put up or taken down, and the overlay
		 * just closed: once more, else what was over the page stays
		 * until the page draws (a page doing nothing, a long while). */
		unsigned badge = 0;
		int bx, by, bw, bh;

		if (!overlay_badge(&bx, &by, &bw, &bh, &badge))
			badge = ~0u;

		if (now_ns - report > 10000000000ULL) {
			if (pictures)
				host_log("gx: gl: %u pictures of ours in 10 s (the pointer, the overlay)\n", pictures);
			pictures = 0;
			report = now_ns;
		}
		svcSleepThread(POINTER_TICK_NS);
		if ((moved == shown && !open && !open_shown && popups == popups_shown && badge == badge_shown) ||
		    now_ns - gl_last_ns < POINTER_LATE_NS || now_ns - ours < POINTER_LATE_NS)
			continue;
		if (glwin_repaint()) {
			shown = moved;
			popups_shown = popups;
			open_shown = open;
			badge_shown = badge;
			ours = host_now_ns();
			failures = 0;
			pictures++;
			if (!painter_works) {
				painter_works = 1;
				host_log("gx: gl: the pointer is shown apart from the page\n");
			}
		} else if (++failures == 50 && painter_works) {
			/* Back to the page's pictures (update_repaint()). */
			painter_works = 0;
			host_log("gx: gl: the pointer is no longer shown apart\n");
		}
	}
}

static void pointer_painter_start(void)
{
	static Thread thread;
	static int started;

	if (started)
		return;
	started = 1;
	if (R_FAILED(threadCreate(&thread, pointer_painter, NULL, NULL, 0x100000, 0x2C, -2))) {
		host_log("gx: no thread for the pointer\n");
		return;
	}
	svcSetThreadCoreMask(thread.handle, -3, cores);
	know_thread(thread.handle, "pointer");
	keep_thread(&thread);
	threadStart(&thread);
}
#endif

static void update_repaint(u64 now)
{
	static int on;
	int ours = overlay_is_open() || (cursor_moved && armTicksToNs(now - cursor_moved) < 500000000ULL);
	int want = (screen_changed && armTicksToNs(now - screen_changed) < 2000000000ULL);

#ifdef __SWITCH2__
	pointer_painter_start();
	/* Shown by our thread: the page need not be drawn for it. */
	if (painter_works)
		ours = 0;
#endif
	want |= ours;
	if (want != on) {
		cdp_repaint(want);
		on = want;
	}
}

static const uint32_t *gl_cursor(int *x, int *y, int *width, int *height)
{
	if (!cursor_shown || overlay_is_open() || !wl_pointer_at(x, y))
		return NULL;
	return overlay_cursor(width, height);
}

static int poll_input(struct cdp_input *in)
{
	static PadState pad;
	static int ready, overlay_finger;
	static u64 last_scroll;
	HidTouchScreenState touch = { 0 };
	HidAnalogStickState left, right;
	u64 down, now = armGetSystemTick();
	int dy;

	if (!ready) {
		padInitializeAny(&pad);
		hidInitializeTouchScreen();
		ready = 1;
	}
	memset(in, 0, sizeof(*in));
	if (wayland) {
		/* A page wants a file: the picker (overlay.c), over anything. */
		if (cdp_file_wanted()) {
			overlay_close();
			game_release();
			overlay_picker_open();
		}
		update_repaint(now);
	}

	/* The fingers on the touch screen, each told apart (two pinch: the page
	 * zooms). Without a window, only the first. */
	{
		static struct {
			int used, x, y;
			u32 id;
		} fingers[WL_FINGERS];
		int count = hidGetTouchScreenStates(&touch, 1) ? (int)touch.count : 0, any = 0;
		int xs[16], ys[16];

		if (count > 16)
			count = 16;
		if (!wayland && count > 1)
			count = 1;
		for (int i = 0; i < count; i++) {
			xs[i] = touch.touches[i].x;
			ys[i] = touch.touches[i].y;
#ifdef __SWITCH2__
			/* The Switch 2's screen is 1920 x 1080. Whether its touch
			 * screen comes in those pixels or in the Switch's 1280 x 720
			 * is not known for every program: a touch past 1280 or 720
			 * says, and from then on it is brought to the window's
			 * 1280 x 720 units. */
			{
				static int touch_1080p;

				if (!touch_1080p && (xs[i] >= WL_SCREEN_WIDTH || ys[i] >= WL_SCREEN_HEIGHT)) {
					touch_1080p = 1;
					host_log("gx: the touch screen is in 1920 x 1080 pixels\n");
				}
				if (touch_1080p) {
					xs[i] = xs[i] * WL_SCREEN_WIDTH / 1920;
					ys[i] = ys[i] * WL_SCREEN_HEIGHT / 1080;
				}
			}
#endif
			/* Portrait: the picture's top is on the screen's left (gl_screen()). */
			if (wayland && wl_portrait()) {
				int t = xs[i];

				xs[i] = WL_SCREEN_HEIGHT - 1 - ys[i];
				ys[i] = t;
			}
		}
		for (int f = 0; f < WL_FINGERS; f++)
			any |= fingers[f].used;
		if (count) {
			cursor_hide(now);
			/* A finger put down while the overlay is open is the
			 * overlay's, and all of them until they are lifted. */
			if (!any && !overlay_finger && overlay_is_open()) {
				overlay_finger = 1;
				return overlay_chose(overlay_touch(xs[0], ys[0]), in);
			}
			if (overlay_finger)
				return 0;
		} else {
			overlay_finger = 0;
		}
		/* Lifted. */
		for (int f = 0; f < WL_FINGERS; f++) {
			int still = 0;

			for (int i = 0; i < count && fingers[f].used; i++)
				still |= touch.touches[i].finger_id == fingers[f].id;
			if (fingers[f].used && !still) {
				fingers[f].used = 0;
				push_touch(CDP_TOUCH_UP, f, fingers[f].x, fingers[f].y);
			}
		}
		/* Put down, or moved. */
		for (int i = 0; i < count; i++) {
			int f = -1;

			for (int j = 0; j < WL_FINGERS && f < 0; j++)
				if (fingers[j].used && fingers[j].id == touch.touches[i].finger_id)
					f = j;
			if (f < 0) {
				for (int j = 0; j < WL_FINGERS && f < 0; j++)
					if (!fingers[j].used)
						f = j;
				if (f < 0)
					continue;   /* more fingers than are told apart */
				fingers[f].used = 1;
				fingers[f].id = touch.touches[i].finger_id;
				fingers[f].x = xs[i];
				fingers[f].y = ys[i];
				push_touch(CDP_TOUCH_DOWN, f, xs[i], ys[i]);
			} else if (abs(xs[i] - fingers[f].x) + abs(ys[i] - fingers[f].y) >= 2) {
				fingers[f].x = xs[i];
				fingers[f].y = ys[i];
				push_touch(CDP_TOUCH_MOVE, f, xs[i], ys[i]);
			}
		}
		/* The pad is not looked at while fingers are down. */
		if (count || any)
			return 0;
	}

	if (wayland && !overlay_is_open() && full_screen_at_start()) {
		in->type = CDP_KEY;
		in->x = 87;   /* F11 */
		return 1;
	}
	if (wayland && !overlay_is_open())
		keyboard_poll();
	padUpdate(&pad);
	down = padGetButtonsDown(&pad);
	/* + opens the overlay (overlay.c), which has the pad until it closes;
	 * held, in controller mode, where a short press is Start. */
	if (wayland && !overlay_is_open() &&
	    (overlay_mode() == OVERLAY_CONTROLLER ? gamepad_plus(&pad, down) :!!(down & HidNpadButton_Plus))) {
		game_release();
		gamepad_input(&pad, 1);
		settings_info();
		overlay_open(wl_full_screen());
		return 0;
	}
	if (wayland && overlay_is_open()) {
		overlay_full_screen(wl_full_screen());
		return overlay_chose(overlay_pad(down), in);
	}
	if (wayland) {
		settings_taken_up();   /* once: the layout of the settings */
		usb_mouse(now);
	}
#ifdef __SWITCH2__
	/* A Joy-Con slid as a mouse: its triggers are its buttons. */
	if (wayland && overlay_mode() != OVERLAY_CONTROLLER && joycon_mouse(&pad, now))
		down &= ~(HidNpadButton_L | HidNpadButton_R | HidNpadButton_ZL | HidNpadButton_ZR);
#endif
	if (wayland && overlay_mode() == OVERLAY_KEYBOARD_MOUSE) {
		game_input(&pad);
		return 0;
	}
	if (game_held)
		game_release();
	if (wayland && overlay_mode() == OVERLAY_CONTROLLER) {
		gamepad_input(&pad, 0);
		return 0;
	}
	if (wayland) {
		u64 up = padGetButtonsUp(&pad);

		browser_sticks(&pad, now);
		/* A is the mouse's button while the pointer is shown, held as
		 * long as A is (a drag). */
		if (cursor_shown && (down & HidNpadButton_A)) {
			push(CDP_BUTTON, 0x110, 1);
			a_is_click = 1;
			down &= ~HidNpadButton_A;
		}
		if (a_is_click && (up & HidNpadButton_A)) {
			push(CDP_BUTTON, 0x110, 0);
			a_is_click = 0;
		}
		/* And ZR its right button (the page's menu), which the browser
		 * has no other use for. */
		if (cursor_shown && (down & HidNpadButton_ZR)) {
			push(CDP_BUTTON, 0x111, 1);
			zr_is_click = 1;
			cursor_moved = now;
		}
		if (zr_is_click && (up & HidNpadButton_ZR)) {
			push(CDP_BUTTON, 0x111, 0);
			zr_is_click = 0;
		}
		if (down & (HidNpadButton_Up | HidNpadButton_Down | HidNpadButton_Left | HidNpadButton_Right))
			cursor_hide(now);
	}
	if ((down & HidNpadButton_B) && tv_mode) {
		in->type = CDP_KEY;
		in->x = 1;   /* Escape */
	} else if (down & HidNpadButton_B) {
		in->type = CDP_BACK;
	} else if (down & HidNpadButton_X) {
		in->type = CDP_RELOAD;
	} else if (down & HidNpadButton_R) {
		in->type = CDP_ENTER;
	} else if (down & HidNpadButton_L) {
		in->type = CDP_BACKSPACE;
	} else if (wayland && (down & HidNpadButton_A)) {
		/* What has the focus is chosen: a link is followed, a button
		 * pressed, and text gets the keyboard. */
		in->type = CDP_ACTIVATE;
	} else if (wayland && (down & HidNpadButton_Y)) {
		/* The keyboard, on the address of the window (none in TV mode). */
		if (!tv_mode || !guest_is_chromium)
			in->type = CDP_KEYBOARD;
	} else if (wayland && (down & (HidNpadButton_Up | HidNpadButton_Down | HidNpadButton_Left |
				       HidNpadButton_Right))) {
		/* The arrow keys, which move the focus from one thing of the
		 * page to the next in that direction (Chromium is started with
		 * --enable-spatial-navigation). */
		in->type = CDP_KEY;
		in->x = (down & HidNpadButton_Up) ? 103 : (down & HidNpadButton_Down) ? 108 :
			(down & HidNpadButton_Left) ? 105 : 106;
		/* Portrait, the console turned: its up is the picture's right. */
		if (wl_portrait())
			in->x = in->x == 103 ? 106 : in->x == 106 ? 108 : in->x == 108 ? 105 : 103;
	} else if (wayland && (down & (HidNpadButton_B | HidNpadButton_X))) {
		/* Nothing: the window has buttons of its own for those. */
	} else if (down & HidNpadButton_Y) {
		if (ask_text("Address", "https://", in->text, sizeof(in->text)))
			in->type = CDP_NAVIGATE;
	} else if (down & HidNpadButton_A) {
		if (ask_text("Text to type", "", in->text, sizeof(in->text)))
			in->type = CDP_TEXT;
	} else if (down & (HidNpadButton_Up | HidNpadButton_Down)) {
		in->type = CDP_SCROLL;
		in->y = (down & HidNpadButton_Down) ? 240 : -240;
	} else if (!wayland && armTicksToNs(now - last_scroll) > 16000000ULL) {
		/* The sticks, sixty times a second while they are pushed: at
		 * most one step per picture the screen can show. */
		left = padGetStickPos(&pad, 0);
		right = padGetStickPos(&pad, 1);
		dy = abs(left.y) > abs(right.y) ? left.y : right.y;
		if (abs(dy) > 6000) {
			last_scroll = now;
			in->type = CDP_SCROLL;
			in->y = -dy / 1200;
		}
	}
	return in->type != CDP_NONE;
}

/*
 * -xi: a script of what a user does, gx-input.txt next to the program,
 * one action a line, at its time in milliseconds after the first look:
 *   <ms> tap <x> <y> | drag <x1> <y1> <x2> <y2> | text <words> | key <n>
 *   <ms> pinch <x> <y> <from> <to>   (two fingers, from and to apart)
 *   <ms> touch down|move|up <finger> <x> <y>   (one event, for gestures in time)
 * In the window's units (1280 x 720). For tests on the console, where the
 * touches a remote control gives are not always seen.
 */
static int input_script_on;

static int input_script(struct cdp_input *in)
{
	static FILE *script;
	static u64 start;
	static long due = -1;
	static char action[600];
	static int done;
	long elapsed;
	int x1, y1, x2, y2;

	if (done || !input_script_on)
		return 0;
	if (!script) {
		script = fopen(gx_app_path("gx-input.txt"), "r");
		if (!script) {
			done = 1;
			return 0;
		}
		start = armGetSystemTick();
		host_log("gx: input from gx-input.txt\n");
	}
	if (due < 0) {
		char line[700];

		if (!fgets(line, sizeof(line), script)) {
			done = 1;
			return 0;
		}
		line[strcspn(line, "\r\n")] = 0;
		if (sscanf(line, "%ld %599[^\n]", &due, action) != 2) {
			due = -1;
			return 0;
		}
	}
	elapsed = (long)(armTicksToNs(armGetSystemTick() - start) / 1000000);
	if (elapsed < due)
		return 0;
	due = -1;
	host_log("gx: input: %s\n", action);
	if (sscanf(action, "tap %d %d", &x1, &y1) == 2) {
		push_touch(CDP_TOUCH_DOWN, 0, x1, y1);
		push_touch(CDP_TOUCH_UP, 0, x1, y1);
	} else if (sscanf(action, "drag %d %d %d %d", &x1, &y1, &x2, &y2) == 4) {
		push_touch(CDP_TOUCH_DOWN, 0, x1, y1);
		for (int i = 1; i <= 12; i++)
			push_touch(CDP_TOUCH_MOVE, 0, x1 + (x2 - x1) * i / 12, y1 + (y2 - y1) * i / 12);
		push_touch(CDP_TOUCH_UP, 0, x2, y2);
	} else if (sscanf(action, "pinch %d %d %d %d", &x1, &y1, &x2, &y2) == 4) {
		push_touch(CDP_TOUCH_DOWN, 0, x1 - x2 / 2, y1);
		push_touch(CDP_TOUCH_DOWN, 1, x1 + x2 / 2, y1);
		for (int i = 1; i <= 12; i++) {
			int d = x2 + (y2 - x2) * i / 12;

			push_touch(CDP_TOUCH_MOVE, 0, x1 - d / 2, y1);
			push_touch(CDP_TOUCH_MOVE, 1, x1 + d / 2, y1);
		}
		push_touch(CDP_TOUCH_UP, 0, x1 - y2 / 2, y1);
		push_touch(CDP_TOUCH_UP, 1, x1 + y2 / 2, y1);
	} else if (sscanf(action, "touch down %d %d %d", &x2, &x1, &y1) == 3) {
		push_touch(CDP_TOUCH_DOWN, x2, x1, y1);
	} else if (sscanf(action, "touch move %d %d %d", &x2, &x1, &y1) == 3) {
		push_touch(CDP_TOUCH_MOVE, x2, x1, y1);
	} else if (sscanf(action, "touch up %d %d %d", &x2, &x1, &y1) == 3) {
		push_touch(CDP_TOUCH_UP, x2, x1, y1);
	} else if (sscanf(action, "key %d", &x1) == 1) {
		push(CDP_KEY, x1, 0);
	} else if (!strncmp(action, "text ", 5) && queue_count < QUEUED) {
		push(CDP_TEXT, 0, 0);
		snprintf(queued[(queue_head + queue_count - 1) % QUEUED].text,
			 sizeof(queued[0].text), "%s", action + 5);
	}
	if (!queue_count)
		return 0;
	*in = queued[queue_head];
	queue_head = (queue_head + 1) % QUEUED;
	queue_count--;
	return 1;
}

static int input_next(struct cdp_input *in);

/* When the user last did something (the pad, a finger, a key, the mouse):
 * the processor is boosted while they do (boost_tick(), last_input_ns). */
int host_input(struct cdp_input *in)
{
	int got = input_next(in);

	if (got && in->type != CDP_KEYMAP)
		last_input_ns = host_now_ns();
	return got;
}

static int input_next(struct cdp_input *in)
{
	host_tick();
	if (!queue_count && input_script(in))
		return 1;
	if (!queue_count && poll_input(in))
		return 1;
	if (!queue_count)
		return 0;
	*in = queued[queue_head];
	queue_head = (queue_head + 1) % QUEUED;
	queue_count--;
	return 1;
}

static const char *export_path;   /* a guest file to copy to sdmc:/gx when the guest exits */

static void export_file(void)
{
	static char buf[1 << 16];
	const char *name = export_path ? strrchr(export_path, '/') : NULL;
	char host[512];
	FILE *out;
	long n;
	int in;

	if (!name)
		return;
	in = lkl_sys_open(export_path, LKL_O_RDONLY, 0);
	if (in < 0) {
		host_log("gx: the guest left no %s\n", export_path);
		return;
	}
	snprintf(host, sizeof(host), "%s%s", gx_app_dir(), name);
	out = fopen(host, "wb");
	while (out && (n = lkl_sys_read(in, buf, sizeof(buf))) > 0)
		fwrite(buf, 1, n, out);
	if (out)
		fclose(out);
	host_log("gx: %s copied to %s\n", export_path, host);
	if (strlen(host) > 4 && !strcmp(host + strlen(host) - 4, ".png"))
		show_picture(host);
}

/* ---------- aborts ---------- */

extern char _start[];

/* These replace libnx's and newlib's, which end the process on the spot: an
 * abort of host code (libnx, Mesa, newlib) would otherwise leave no trace. */
static void report_kernel_use(void);

/* Only the thread that aborted stops: the others may still say something. */
static void stop_here(void)
{
	report_kernel_use();
	host_log("This thread stops here. Press + to quit.\n");
	sync_log();
	crashed = 1;
	for (;;)
		svcSleepThread(1000000000ULL);
}

void diagAbortWithResult(Result res)
{
	/* Not on the screen if it is the console that fails: this very thread
	 * is the one that would have shown it. */
	if (res == MAKERESULT(Module_Libnx, LibnxError_BadGfxDequeueBuffer))
		console_on = 0;
	host_log("\ngx: the host aborted with result %#x (module %u, description %u), called from %p"
		 " (gx is at %p)\n",
		 res, R_MODULE(res), R_DESCRIPTION(res), __builtin_return_address(0), _start);
	stop_here();
	__builtin_unreachable();
}

void abort(void)
{
	host_log("\ngx: the host called abort(), from %p\n", __builtin_return_address(0));
	stop_here();
	__builtin_unreachable();
}

/* ---------- sysroot import ---------- */

static int import_tree(const char *host, const char *guest)
{
	static char buf[1 << 16];
	DIR *d = opendir(host);
	struct dirent *e;

	if (!d) {
		host_log("gx: cannot read %s\n", host);
		return -1;
	}
	while ((e = readdir(d))) {
		char hp[768], gp[768];
		struct stat st;

		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		snprintf(hp, sizeof(hp), "%s/%s", host, e->d_name);
		snprintf(gp, sizeof(gp), "%s/%s", guest, e->d_name);
		if (stat(hp, &st))
			continue;
		if (S_ISDIR(st.st_mode)) {
			lkl_sys_mkdir(gp, 0755);
			import_tree(hp, gp);
		} else if (S_ISREG(st.st_mode)) {
			FILE *in = fopen(hp, "rb");
			int out = lkl_sys_open(gp, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0755);
			size_t n;

			if (!in || out < 0) {
				host_log("gx: cannot import %s (%d)\n", hp, out);
				if (in)
					fclose(in);
				continue;
			}
			while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
				lkl_sys_write(out, buf, n);
			fclose(in);
			lkl_sys_close(out);
		}
	}
	closedir(d);
	return 0;
}

/* ---------- the menu and the run ---------- */

#define MAX_COMMANDS 24
#define MAX_ARGS 64

static char commands[MAX_COMMANDS][4096];
static const char *root_image_name;   /* @<image>: an ext4 image next to the program as the root */
static const char *profile_name;      /* =<image>: one that is the guest's /root, and written */
static int browser;                   /* -b: the program is a Chromium to drive (cdp.c) */
static int cpu_count;                 /* -c<n>: processors the guest is told about */
static int profiling;                 /* -p: see profiler() */
static const char *experiment = "";   /* -x<letters>: b no kernel priority, h the kernel tickless */
static int command_count;
static char *guest_argv[MAX_ARGS + 1];
static int guest_argc;

static void read_commands(void)
{
	FILE *f = fopen(gx_app_path("launch.txt"), "r");
	char line[4096];

	/* What the launcher (gx/launcher) chose, once: it then loaded us in its
	 * place. Started otherwise, programs.txt as before. */
	if (f) {
		if (fgets(line, sizeof(line), f)) {
			line[strcspn(line, "\r\n")] = 0;
			if (line[0])
				strcpy(commands[command_count++], line);
		}
		fclose(f);
		remove(gx_app_path("launch.txt"));
		/* gx-extra.txt, for trials: its words before the launcher's
		 * (-p to profile, GX_ words...), kept from one start to the next. */
		f = command_count ? fopen(gx_app_path("gx-extra.txt"), "r") : NULL;
		if (f) {
			char extra[512];

			if (fgets(extra, sizeof(extra), f)) {
				extra[strcspn(extra, "\r\n")] = 0;
				if (extra[0] && strlen(extra) + strlen(commands[0]) + 2 < sizeof(line)) {
					snprintf(line, sizeof(line), "%s %s", extra, commands[0]);
					strcpy(commands[0], line);
				}
			}
			fclose(f);
		}
		if (command_count)
			return;
	}
	f = fopen(gx_app_path("programs.txt"), "r");

	while (f && command_count < MAX_COMMANDS && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (line[0] && line[0] != '#')
			strcpy(commands[command_count++], line);
	}
	if (f)
		fclose(f);
	/* No list: the default, without a menu (see main()). */
	if (!command_count) {
		strcpy(commands[0], DEFAULT_COMMAND);
		command_count = 1;
	}
}

/* The system's error dialog, over the browser's last picture. */
static void say_crashed(void)
{
	ErrorApplicationConfig c;

	if (R_FAILED(errorApplicationCreate(&c,
			ran_out ? "Firefox Ounce ran out of memory and has to close."
				: "Firefox Ounce stopped working and has to close.",
			ran_out ? "The page needed more memory than Firefox Ounce has.\n\n"
				  "The log is " GX_LOG ", next to the program."
				: "The log is " GX_LOG ", next to the program.")))
		return;
	errorApplicationShow(&c);
}

/* Returns the command chosen with the d-pad and A, or -1 if + was pressed. */
static int menu(PadState *pad)
{
	int choice = 0, drawn = -1;

	while (appletMainLoop()) {
		u64 down;

		if (drawn != choice) {
			consoleClear();
			printf("Firefox Ounce\n\n");
			for (int i = 0; i < command_count; i++) {
				/* "[label] command" shows as its label. */
				char *end = commands[i][0] == '[' ? strchr(commands[i], ']') : NULL;

				if (end)
					printf(" %c %.*s\n", i == choice ? '>' : ' ',
					       (int)(end - commands[i] - 1), commands[i] + 1);
				else
					printf(" %c %.74s\n", i == choice ? '>' : ' ', commands[i]);
			}
			printf("\nUp/Down: choose   A: run   +: quit\n");
			drawn = choice;
		}
		consoleUpdate(NULL);
		padUpdate(pad);
		down = padGetButtonsDown(pad);
		if (down & HidNpadButton_Plus)
			return -1;
		if (down & HidNpadButton_A)
			return choice;
		if (down & HidNpadButton_AnyDown)
			choice = (choice + 1) % command_count;
		if (down & HidNpadButton_AnyUp)
			choice = (choice + command_count - 1) % command_count;
		svcSleepThread(16666666ULL);
	}
	return -1;
}

static void kernel_print(const char *str, int len)
{
	host_console_write(2, str, len);
}

/* Lets a thread run on any of the three cores, keeping the one it prefers.
 * Horizon does not share a core between threads of one priority: whoever runs
 * keeps it until it waits for something, and the others tied to that core
 * wait for as long. A start that hung now and then, + doing nothing, was
 * that: the main thread, the kernel's threads and ours were all tied to one
 * core. */
static void free_cores(Handle thread)
{
	svcSetThreadCoreMask(thread, -3, cores);
}

static lkl_thread_t (*kernel_thread_create)(void (*)(void *), void *);
void lkl_lean_threads(void);   /* gx/lkl/kernel/syscalls.c */

static lkl_thread_t create_kernel_thread(void (*fn)(void *), void *arg)
{
	lkl_thread_t t = kernel_thread_create(fn, arg);

	/* Refused when the program's 96 threads are all taken: the kernel
	 * does not live through it. Waited for a while, as ours are. */
	for (int tries = 0; !t && tries < 100; tries++) {
		if (!tries)
			host_log("gx: a kernel thread refused, with %d of them: waiting for one\n",
				 count_threads());
		svcSleepThread(100000000ULL);
		bury_threads();
		t = kernel_thread_create(fn, arg);
		if (t)
			host_log("gx: a kernel thread started after %d ms\n", (tries + 1) * 100);
	}
	/* What nx_host.c hands out is a Thread of libnx. */
	if (t) {
		free_cores(((Thread *)t)->handle);
		know_thread(((Thread *)t)->handle, "kernel");
	}
	return t;
}

/* What a syscall of the kernel costs here, alone and with a second thread
 * making them at the same time: the floor under everything the guest does. */
static volatile int bench_other_run;

static void bench_other(void *arg)
{
	host_in_kernel(1);
	while (bench_other_run)
		lkl_sys_getppid();
	bench_other_run = -1;
	host_thread_exit();
}

/* The floor: two threads that wake each other in turn, with what LKL's
 * semaphores are made of (a mutex and a condition variable). */
static struct { Mutex m; CondVar cv; int turn; } pingpong;

static void bench_pong(void *arg)
{
	int n = (int)(long)arg;

	for (int i = 0; i < n; i++) {
		mutexLock(&pingpong.m);
		while (pingpong.turn != 1)
			condvarWait(&pingpong.cv, &pingpong.m);
		pingpong.turn = 0;
		condvarWakeAll(&pingpong.cv);
		mutexUnlock(&pingpong.m);
	}
	host_thread_exit();
}

static void bench_pingpong(void)
{
	int n = 1000;
	uint64_t t0;

	mutexInit(&pingpong.m);
	condvarInit(&pingpong.cv);
	if (host_thread_start(bench_pong, (void *)(long)n))
		return;
	t0 = host_now_ns();
	for (int i = 0; i < n; i++) {
		mutexLock(&pingpong.m);
		pingpong.turn = 1;
		condvarWakeAll(&pingpong.cv);
		while (pingpong.turn != 0)
			condvarWait(&pingpong.cv, &pingpong.m);
		mutexUnlock(&pingpong.m);
	}
	host_log("gx: a thread wakes another in %lu ns\n",
		 (unsigned long)((host_now_ns() - t0) / n / 2));
}

/* How fast the processor goes: a chain of dependent additions is one a
 * cycle on a Cortex-A57. */
static void bench_clock(const char *where)
{
	uint64_t t0 = host_now_ns(), x = 0;

	for (int i = 0; i < 10000000; i++)
		__asm__ volatile("add %0, %0, #1\n\tadd %0, %0, #1\n\tadd %0, %0, #1\n\tadd %0, %0, #1\n\t"
				 "add %0, %0, #1\n\tadd %0, %0, #1\n\tadd %0, %0, #1\n\tadd %0, %0, #1"
				 : "+r"(x));
	host_log("gx: %s: the processor runs at about %lu MHz\n", where,
		 (unsigned long)(80000000ULL * 1000 / (host_now_ns() - t0)));
}

static void bench_syscalls(void)
{
	uint64_t t0;
	int n = 2000;

	bench_clock("one thread");
	bench_pingpong();
	host_in_kernel(1);
	lkl_sys_getppid();
	t0 = host_now_ns();
	for (int i = 0; i < n; i++)
		lkl_sys_getppid();
	host_log("gx: a syscall of the kernel takes %lu ns alone\n",
		 (unsigned long)((host_now_ns() - t0) / n));
	bench_other_run = 1;
	if (host_thread_start(bench_other, NULL))
		return;
	svcSleepThread(20000000ULL);
	{
		extern unsigned long nx_counts[6];
		unsigned long before[6], calls = 0;

		memcpy(before, nx_counts, sizeof(before));
		t0 = host_now_ns();
		for (int i = 0; i < n; i++)
			lkl_sys_getppid();
		host_log("gx: and %lu ns with another thread making them too\n",
			 (unsigned long)((host_now_ns() - t0) / n));
		/* Both threads' calls: about twice ours. */
		calls = 2 * n;
		host_log("gx: per syscall then: %lu.%02lu sem_up, %lu.%02lu sem_down (%lu.%02lu waited), "
			 "%lu.%02lu timer_set, %lu.%02lu mutex_lock, %lu thread_create\n",
			 (nx_counts[0] - before[0]) / calls, (nx_counts[0] - before[0]) * 100 / calls % 100,
			 (nx_counts[1] - before[1]) / calls, (nx_counts[1] - before[1]) * 100 / calls % 100,
			 (nx_counts[2] - before[2]) / calls, (nx_counts[2] - before[2]) * 100 / calls % 100,
			 (nx_counts[3] - before[3]) / calls, (nx_counts[3] - before[3]) * 100 / calls % 100,
			 (nx_counts[4] - before[4]) / calls, (nx_counts[4] - before[4]) * 100 / calls % 100,
			 nx_counts[5] - before[5]);
	}
	bench_other_run = 0;
	while (bench_other_run != -1)
		svcSleepThread(1000000ULL);
	host_in_kernel(0);
}

/* --disable-background-networking let go when there are extensions (see
 * background_networking_off). With the root and the profile in place. */
static void extensions_networking(void)
{
	char ids[MAX_EXTENSIONS][33];
	int kept = 0, count = read_extension_list(ids);

	for (int i = 0; i < guest_argc; i++) {
		if (!strcmp(guest_argv[i], "--disable-background-networking")) {
			if (count)
				continue;
			background_networking_off = 1;
		}
		guest_argv[kept++] = guest_argv[i];
	}
	guest_argv[kept] = NULL;
	guest_argc = kept;
	if (count)
		host_log("gx: %d extensions: the browser's background networking is on\n", count);
	/* In a single process, a "bad message" from a renderer ends the
	 * renderer, which is the whole browser: a page of a second extension
	 * (a popup, an offscreen document) is refused there, the process being
	 * an other extension's (RFH_CAN_COMMIT_URL_BLOCKED), and Chromium NX
	 * stopped at once (seen with uBlock's popup and Bitwarden). Said and
	 * refused, not killed; with -P, a renderer ends as it should. */
	if (!multi_process && guest_argc > 0 && guest_argc < MAX_ARGS && strstr(guest_argv[0], "chromium")) {
		memmove(guest_argv + 2, guest_argv + 1, guest_argc * sizeof(guest_argv[0]));
		guest_argv[1] = "--disable-kill-after-bad-ipc";
		guest_argc++;
	}
}

/* NAME=value words of launch.txt, before the program: more of its
 * environment (Firefox's MOZ_ ones). */
#define MAX_EXTRA_ENV 16
static char *extra_env[MAX_EXTRA_ENV];
static int extra_envc;
/* Whether the guest program is Chromium (main()), for run(). */
static int guest_is_chromium = 1;

#if defined(__SWITCH2__) && defined(GX_PROBE_MIC)
/* A trial: which of the services for sound the game's process may open, and
 * the microphones audin:u knows (Firefox has none: guest/asound.c only plays).
 * Mario Kart World's NPDM lists aud:u and chat:u, not audin:u nor audout:u. */
static void probe_sound_services(void)
{
	/* Only names the Switch 2 has: sm waits for one it does not have
	 * (audrec:u), and gx stopped there. audin:u, audout:u and audren:u
	 * open through Mario Kart World. */
	static const char *names[] = { "audin:u" };

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		Service srv;
		Result rc = smGetService(&srv, names[i]);

		host_log("gx: sound service %s: %s (%#x)\n", names[i], R_SUCCEEDED(rc) ? "opened" : "refused", rc);
		if (R_SUCCEEDED(rc))
			serviceClose(&srv);
	}
	{
		Result rc = audinInitialize();

		host_log("gx: audin: %#x\n", rc);
		if (R_SUCCEEDED(rc)) {
			static char devs[8][0x100];
			u32 count = 0;

			rc = audinListAudioIns(&devs[0][0], 8, &count);
			host_log("gx: audin: %u microphone(s) (%#x)\n", count, rc);
			for (u32 i = 0; i < count && i < 8; i++)
				host_log("gx: audin:   \"%.255s\"\n", devs[i]);
			/* Five seconds of the default microphone: only how loud it is,
			 * every half second (the sound itself is not kept). */
			rc = count ? audinStartAudioIn() : 1;
			host_log("gx: audin: start %#x, %u Hz, %u channel(s), format %d\n", rc, audinGetSampleRate(),
				 audinGetChannelCount(), (int)audinGetPcmFormat());
			if (R_SUCCEEDED(rc)) {
				static s16 pcm[2][0x5000 / 2] __attribute__((aligned(0x1000)));
				static AudioInBuffer buf[2];
				u64 sum = 0, n = 0;
				int peak = 0, got = 0, lost = 0;

				for (int b = 0; b < 2; b++) {
					buf[b].buffer = pcm[b];
					buf[b].buffer_size = sizeof(pcm[b]);
					buf[b].data_size = 19200;   /* 100 ms of 48 kHz, two channels of 16 bits */
					buf[b].data_offset = 0;
					audinAppendAudioInBuffer(&buf[b]);
				}
				for (int i = 0; i < 50;) {
					AudioInBuffer *done = NULL;
					u32 released = 0;

					if (R_FAILED(audinWaitCaptureFinish(&done, &released, 500000000ULL)) || !done) {
						if (++lost > 4) {
							host_log("gx: audin: nothing captured\n");
							break;
						}
						continue;
					}
					for (u32 k = 0; k < done->data_size / 2; k++) {
						int v = ((s16 *)done->buffer)[k];

						v = v < 0 ? -v : v;
						if (v > peak)
							peak = v;
						sum += (u64)v * v;
						n++;
					}
					got++;
					audinAppendAudioInBuffer(done);
					if (++i % 5 == 0) {
						u64 mean = n ? sum / n : 0, r = 0;

						while ((r + 1) * (r + 1) <= mean)
							r++;
						host_log("gx: audin: %d.%d s: peak %d, level %lu (of 32767)\n", i / 10, i % 10,
							 peak, (unsigned long)r);
						peak = 0;
						sum = n = 0;
					}
				}
				audinStopAudioIn();
				host_log("gx: audin: %d buffers captured\n", got);
			}
			audinExit();
		}
	}
}
#endif

static void run(void *arg)
{
	static char *guest_env[16 + MAX_EXTRA_ENV] = {
		"PATH=/bin:/usr/bin", "HOME=/root", "LD_LIBRARY_PATH=/lib", "TMPDIR=/tmp",
		/* A browser's H.264 goes to the console's decoder (guest/video.c);
		 * a root without the library says so and goes on. */
		"LD_PRELOAD=/lib/libgxvideo.so",
		/* Where wl.c is, for the programs that look for a display. */
		"XDG_RUNTIME_DIR=/run", "WAYLAND_DISPLAY=wayland-0", NULL,
	};

	/* -P: and gx's fork() (guest/process.c), which this program carries. */
	if (multi_process) {
		extern const unsigned char gx_libgxproc[];
		extern const unsigned int gx_libgxproc_len;

		guest_env[4] = "LD_PRELOAD=/lib/libgxvideo.so:/run/libgxproc.so";
		multi_process_lib = gx_libgxproc;
		multi_process_lib_len = gx_libgxproc_len;
	}
	/* libgxvideo is Chromium's (its root has it; Firefox's said it could
	 * not be preloaded, in every process). */
	if (!guest_is_chromium)
#ifdef __SWITCH2__
		/* librt.so.1 (empty): by the only way that reaches Firefox's
		 * processes, which it gives a LD_LIBRARY_PATH of its own. */
		guest_env[4] = multi_process ? "LD_PRELOAD=/run/libgxproc.so:/run/gx/librt.so.1" : "LD_PRELOAD=";
#else
		guest_env[4] = multi_process ? "LD_PRELOAD=/run/libgxproc.so" : "LD_PRELOAD=";
#endif
	struct __lkl__kernel_timespec now = { .tv_sec = time(NULL) };
	long params[6] = { LKL_CLOCK_REALTIME, (long)&now };
	int ret, net_id = -1, disk_id = -1, profile_id = -1;

	host_log("gx: starting the kernel (%s)\n", strchr(experiment, 'h') ? KERNEL_ARGS_NOHZ : KERNEL_ARGS);
	/* Where LKL's virtio devices tell the kernel they exist. */
	lkl_host_ops.virtio_devices = lkl_virtio_devs;
	/* The kernel's messages go where ours do. The function nx_host.c has
	 * for them writes to the console whether there is one or not, and the
	 * console's memory is gone once a program has the screen: a kernel
	 * warning in the middle of a web page then stopped everything. */
	lkl_host_ops.print = kernel_print;
	if (multi_process)
		lkl_lean_threads();   /* threads for the browser's processes */
	kernel_thread_create = lkl_host_ops.thread_create;
	lkl_host_ops.thread_create = create_kernel_thread;
	ret = lkl_init(&lkl_host_ops);
	if (!ret)
		net_id = net_add();
	if (!ret && root_image_name) {
		char path[512];

		snprintf(path, sizeof(path), "%s/%s", gx_app_dir(), root_image_name);
		root_image.file = fopen(path, "rb");
		if (root_image.file) {
			FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");

			if (sd && R_SUCCEEDED(fsFsOpenFile(sd, path + strlen("sdmc:"), FsOpenMode_Read,
							   &root_image.direct)))
				root_image.has_direct = 1;
			/* The SD card is slow by small pieces. */
			setvbuf(root_image.file, NULL, _IOFBF, 1 << 20);
			disk_id = lkl_disk_add(&root_disk);
		}
		if (disk_id < 0) {
			host_log("gx: cannot use %s as a disk (%d)\n", path, disk_id);
			host_exit(1);
		}
	}
	/* The profile is an image, made the first time from the one in the
	 * program; the downloads are a folder of the card (hostfs_nx.c). */
	if (hostfs_nx_init())
		host_log("gx: the SD card cannot be shared with the kernel: no downloads folder\n");
	if (!ret && profile_name && disk_id >= 0) {
		snprintf(old_profile_path, sizeof(old_profile_path), "%s/%s", gx_app_dir(), profile_name);
		profile_image.file = fopen(old_profile_path, "r+b");
		if (!profile_image.file) {
			unpack_profile(old_profile_path);
			profile_image.file = fopen(old_profile_path, "r+b");
		}
		if (profile_image.file) {
			setvbuf(profile_image.file, NULL, _IOFBF, 1 << 16);
			profile_grow_file(&profile_image);
			profile_id = lkl_disk_add(&profile_disk);
		}
		if (profile_id < 0)
			host_log("gx: cannot use %s as a disk: nothing will be kept\n", old_profile_path);
	}
	if (!ret)
		ret = lkl_start_kernel(strchr(experiment, 'h') ? KERNEL_ARGS_NOHZ : KERNEL_ARGS);
	if (ret) {
		host_log("gx: the kernel did not start (%d)\n", ret);
		host_exit(1);
	}
	kernel_running = 1;
	/* The kernel has no clock to read the date from and starts in 1970. */
	lkl_syscall(__lkl__NR_clock_settime, params);
	if (net_id >= 0)
		net_up(net_id);

	if (disk_id >= 0) {
		static const char node[] = "/gx-root-disk", mnt[] = "/gx-root";
		long mknod_args[6] = { LKL_AT_FDCWD, (long)node, LKL_S_IFBLK | 0600 };
		uint32_t dev = 0;

		/* By hand rather than with lkl_mount_dev(): LKL's wrappers pass
		 * the device number as a dev_t, which is 16 bits here and loses
		 * the major number of virtio disks. */
		ret = lkl_get_virtio_blkdev(disk_id, 0, &dev);
		mknod_args[3] = dev;
		if (!ret)
			ret = lkl_syscall(__lkl__NR_mknodat, mknod_args);
		if (!ret)
			ret = lkl_sys_mkdir(mnt, 0755);
		if (!ret)
			ret = lkl_sys_mount((char *)node, (char *)mnt, "ext4", LKL_MS_RDONLY, NULL);
		/* Before the root is the root: its /root is where the profile
		 * goes, and nothing can be made on a root that is read-only. */
		if (!ret)
			mount_home(profile_id);
		if (!ret)
			ret = lkl_sys_chroot(mnt);
		if (!ret)
			ret = lkl_sys_chdir("/");
		if (ret) {
			host_log("gx: cannot mount %s (%d)\n", root_image_name, ret);
			host_exit(1);
		}
		host_log("gx: root is %s\n", root_image_name);
	} else {
		host_log("gx: copying %s\n", gx_app_path("sysroot"));
		if (import_tree(gx_app_path("sysroot"), ""))
			host_exit(1);
	}
	populate_root();
	extensions_networking();
	if (wayland) {
		/* Before the browser looks for controllers, which it does once. */
		gamepad_create();
		overlay_bindings(game_bindings);
	}
	if (disk_id >= 0) {
		/* The card reads large pieces far faster than small ones, and what
		 * is read of the root is mostly whole programs and libraries. */
		int fd = lkl_sys_open("/sys/block/vda/queue/read_ahead_kb", LKL_O_WRONLY, 0);

		if (fd >= 0) {
			lkl_sys_write(fd, "2048\n", 5);
			lkl_sys_close(fd);
		}
	}
	if (profile_mounted) {
		unlock_profile();
		check_last_session();
	}
	if (wayland)
		system_title_bar();
	if (cpu_count)
		gx_set_cpus(cpu_count);
	if (profiling)
		bench_syscalls();
	/* Descriptors 0-2 are the console; keep the kernel from handing those
	 * numbers out. */
	for (int i = 0; i < 3; i++)
		lkl_sys_open("/tmp/.stdio", LKL_O_RDWR | LKL_O_CREAT, 0644);

	if (gmem_init()) {
		host_log("gx: cannot set up the guest address space\n");
		host_exit(1);
	}
	/* The pipe first: it wants the descriptors Chromium knows it by. */
	if (browser && cdp_start(wayland))
		host_log("gx: cannot set up the pipe to Chromium\n");
	if (wayland && wl_start())
		host_log("gx: cannot open the Wayland display\n");
#ifdef __SWITCH2__
	host_log("gx: no faults on the Switch 2: V8 without compiled code (--jitless)\n");
#endif
	/* -xf: does a memory fault reach gx here (its exception handler)? If so,
	 * the Switch 1's way of running compiled code works and JIT is possible.
	 * It depends on the process kaiHEN runs in (its launch method): a game's
	 * does not hand its exceptions to the program. The read below faults; if
	 * it reaches gx, the fault dump ("gx: fault, exception ...") is logged
	 * and the program stops; if not, the program stops without a word, the
	 * log ending at the line before. Either way it stops: a test only. */
	/* -xv: a Linux system call as a program has it, svc #0 (getpid), left as
	 * it is. Horizon has no system call 0: does that reach gx (its exception
	 * handler), so that a program could run unchanged? A test only, like -xf. */
	if (strchr(experiment, 'v')) {
		register uint64_t x8 __asm__("x8") = 172;
		register uint64_t x0 __asm__("x0") = 0x5a5a;

		host_log("gx: svc test: about to run svc #0 as Linux would\n");
		sync_log();
		__asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory", "cc");
		host_log("gx: svc test: came back, x0 = %#lx\n", (unsigned long)x0);
		sync_log();
		host_exit(0);
	}
	if (strchr(experiment, 'f')) {
		volatile unsigned v;

		host_log("gx: fault test: about to read an unmapped address (0x10000)\n");
		sync_log();
		v = *(volatile unsigned *)(uintptr_t)0x10000;
		host_log("gx: fault test: the read did not fault (%#x); try another address\n", v);
		sync_log();
		host_exit(0);
	}
	{
		int n = 0;

		while (guest_env[n])
			n++;
		for (int i = 0; i < extra_envc; i++)
			guest_env[n++] = extra_env[i];
		guest_env[n] = NULL;
	}
#if defined(__SWITCH2__) && defined(GX_PROBE_MIC)
	/* A trial only: it listens to the microphone for five seconds. */
	probe_sound_services();
#endif
	host_log("gx: running %s\n\n", guest_argv[0]);
	gx_exec(guest_argv[0], guest_argc, guest_argv, guest_env);
	host_exit(1);
}

/* What the process costs the kernel: it keeps a record per run of pages that
 * are mapped alike, out of a store that every program on the console shares,
 * and things start failing (IPC first) when the store runs dry. */
static void report_kernel_use(void)
{
	u64 addr = 0, end = 0, size = 0, blocks = 0, code = 0, shared = 0, heap = 0;
	/* The guest's, by size (up to 16 KB, 256 KB, 2 MB, and above) and by
	 * what may be done with them (nothing, read, write, run). */
	unsigned long sizes[4] = { 0 }, perms[4] = { 0 };
	int handles = 0;

	svcGetInfo(&addr, InfoType_AslrRegionAddress, CUR_PROCESS_HANDLE, 0);
	svcGetInfo(&size, InfoType_AslrRegionSize, CUR_PROCESS_HANDLE, 0);
	end = addr + size;
	while (addr < end) {
		MemoryInfo info;
		u32 page_info;

		if (R_FAILED(svcQueryMemory(&info, &page_info, addr)) || !info.size)
			break;
		addr = info.addr + info.size;
		if (info.type == MemType_Unmapped || info.type == MemType_Reserved)
			continue;
		blocks++;
		if (info.type == MemType_ModuleCodeStatic || info.type == MemType_ModuleCodeMutable) {
			code++;
			sizes[info.size <= 0x4000 ? 0 : info.size <= 0x40000 ? 1 : info.size <= 0x200000 ? 2 : 3]++;
			perms[(info.perm & Perm_X) ? 3 : (info.perm & Perm_W) ? 2 : (info.perm & Perm_R) ? 1 : 0]++;
		} else if (info.type == MemType_SharedMem)
			shared++;
		else if (info.type == MemType_Heap)
			heap++;
	}
	for (int i = 0; i < MAX_SHARED_HANDLES; i++)
		handles += shared_handles[i] != 0;
	kernel_blocks = blocks;
	host_log("gx: kernel memory blocks: %lu (%lu guest, %lu shared, %lu heap); "
		 "%d shared objects; %lu MB of the pool free\n",
		 (unsigned long)blocks, (unsigned long)code, (unsigned long)shared,
		 (unsigned long)heap, handles, (unsigned long)(pool_free >> 8));
	host_log("gx: guest blocks by size: %lu up to 16 KB, %lu to 256 KB, %lu to 2 MB, %lu larger; "
		 "by use: %lu nothing, %lu read, %lu write, %lu run\n",
		 sizes[0], sizes[1], sizes[2], sizes[3], perms[0], perms[1], perms[2], perms[3]);
	{
		/* What the host itself uses of the heap it kept (HEAP_KEPT):
		 * all in use but the pool and the kernel's memory. */
		struct mallinfo mi = mallinfo();
		size_t used = mi.uordblks - pool_pages * GX_PAGE - kernel_mem;

		if (used > peak_host_heap && used < ((size_t)1 << 40))
			peak_host_heap = used;
		if ((size_t)mi.uordblks > peak_heap_all)
			peak_heap_all = mi.uordblks;
		host_log("gx: host heap: %lu MB in use (at most %lu MB), %lu MB free in it; all told, with the "
			 "images' pool and the kernel's memory, %lu MB (at most %lu MB)\n",
			 (unsigned long)(used >> 20), (unsigned long)(peak_host_heap >> 20),
			 (unsigned long)(mi.fordblks >> 20), (unsigned long)(mi.uordblks >> 20),
			 (unsigned long)(peak_heap_all >> 20));
	}
}

/* Where one thread is: paused for the time it takes to read its registers. */
static void report_where(Handle handle, const char *what)
{
	ThreadContext ctx;
	const char *name = "";
	u64 fp;
	Result rc;

	if (R_FAILED(svcSetThreadActivity(handle, ThreadActivity_Paused)))
		return;
	rc = svcGetThreadContext3(&ctx, handle);
	svcSetThreadActivity(handle, ThreadActivity_Runnable);
	if (R_FAILED(rc))
		return;
	for (int i = 0; i < GX_MAX_THREADS; i++)
		if (gx_tp_tab[i].guest_tp != ~0UL && gx_tp_tab[i].thread &&
		    gx_tp_tab[i].thread->host_id == handle)
			name = gx_tp_tab[i].thread->name;
	host_log(" thread %#x (%s%s%s)\n", handle, what, name[0] ? " " : "", name);
	report_address("pc", ctx.pc.x);
	report_address("lr", ctx.lr);
	/* Who called whom, as far as the frames of the stack tell. */
	fp = ctx.fp;
	for (int depth = 0; depth < 10; depth++) {
		MemoryInfo info;
		u32 page_info;
		u64 next, lr;

		if (!fp || (fp & 15) || R_FAILED(svcQueryMemory(&info, &page_info, fp)) ||
		    !(info.perm & Perm_R) || fp + 16 > info.addr + info.size)
			break;
		next = ((u64 *)fp)[0];
		lr = ((u64 *)fp)[1];
		if (!lr)
			break;
		report_address("  from", lr);
		if (next <= fp)
			break;
		fp = next;
	}
}

/* Everything has stopped: where every thread is, for gx.map to give names to
 * the addresses in the host (they are counted from where gx is loaded). */
static void report_stuck(void)
{
	Handle self = threadGetCurHandle();

	{
		extern void lkl_gx_dump(void);   /* gx/lkl/cpu-dump.c */

		lkl_gx_dump();
	}
	host_log("gx: where the threads are (gx is loaded at %p):\n", _start);
	for (int i = 0; i < known_count && i < MAX_KNOWN; i++)
		if (known[i].handle && known[i].handle != self)
			report_where(known[i].handle, known[i].what);
	host_log("gx: that was all of them\n");
	sync_log();
}

/* Asks the kernel how its memory is, when the watchdog says so: on a thread
 * of its own, since a kernel that has stopped never answers and whoever asks
 * waits with it. */
static volatile int kernel_asked, leaving, left;

static void kernel_probe(void *arg)
{
	for (;;) {
		if (kernel_asked) {
			if (kernel_running)
				gx_report_kernel_memory();
			kernel_asked = 0;
		}
		if (leaving && !left) {
			/* The user quits: what the kernel still has in memory of
			 * the profile goes to its image first. Asked here because
			 * the main thread cannot ask the kernel anything. */
			long none[6] = { 0 };

			if (profile_mounted && kernel_running) {
				int fd;

				lkl_syscall(__lkl__NR_sync, none);
				/* Frozen, its journal is empty and its image clean:
				 * it cannot be unmounted, files of it are open. */
				fd = lkl_sys_open("/root", LKL_O_RDONLY, 0);
				if (fd >= 0) {
					long r = lkl_sys_ioctl(fd, 0xC0045877 /* FIFREEZE */, 0);

					host_log("gx: the profile is put in order: %ld\n", r);
				}
			}
			hostfs_nx_flush();
			left = 1;
		}
		svcSleepThread(100000000ULL);
	}
}

/*
 * -p: where the processor goes. Every few milliseconds each guest thread that
 * is not in a syscall is paused for as long as it takes to read where it is;
 * every ten seconds the places seen most, by 4 KB page of code, go to the log.
 * Guest addresses are found in the "code of" lines gmem.c writes, the host's
 * in gx.map (counted from where gx is loaded).
 */
#define PROF_SLOTS 8192
static struct { uint64_t page; unsigned count; } prof[PROF_SLOTS];
static unsigned prof_samples, prof_in_syscall;

static int prof_in_host(uint64_t pc)
{
	return pc >= (uint64_t)_start && pc < (uint64_t)_start + (64UL << 20);
}

/* By page in the guest; in the host, by instruction, and who called it (an
 * address with its lowest bit set). */
static void prof_count(uint64_t pc)
{
	uint64_t page = prof_in_host(pc & ~1UL) ? pc : pc & ~0xfffUL;
	unsigned h = (unsigned)((page >> 12) * 2654435761u) % PROF_SLOTS;

	for (int i = 0; i < 64; i++, h = (h + 1) % PROF_SLOTS) {
		if (prof[h].page == page || !prof[h].page) {
			prof[h].page = page;
			prof[h].count++;
			return;
		}
	}
}

static void prof_sample(struct gx_thread *t)
{
	ThreadContext ctx;
	Result rc;

	if (!t || !t->host_id)
		return;
	if (t->nr >= 0) {
		prof_in_syscall++;
		return;
	}
	if (R_FAILED(svcSetThreadActivity((Handle)t->host_id, ThreadActivity_Paused)))
		return;
	rc = svcGetThreadContext3(&ctx, (Handle)t->host_id);
	svcSetThreadActivity((Handle)t->host_id, ThreadActivity_Runnable);
	if (R_SUCCEEDED(rc)) {
		prof_count(ctx.pc.x);
		if (prof_in_host(ctx.pc.x))
			prof_count(ctx.lr | 1);
		prof_samples++;
	}
}

/* The watchdog's rounds, begun and done: one it does not finish is a lock it
 * waits for (the guest memory's, the syscalls') that some thread keeps. */
static volatile int watch_begun, watch_done;
static void report_stuck(void);

static void prof_report(void)
{
	uint64_t self = (uint64_t)_start;
	static int stuck_round, told;

	if (watch_begun != watch_done && stuck_round == watch_begun && !told++) {
		host_log("gx: the report of %d s is not done 10 s later: a lock is kept\n", watch_begun * 10);
		report_stuck();
	}
	stuck_round = watch_begun != watch_done ? watch_begun : 0;
	if (gx_memory_stuck() && !told++) {
		host_log("gx: a thread has been in a syscall on memory for 10 s\n");
		report_stuck();
	}

	host_log("gx: profile: %u samples in code, %u in syscalls; the busiest pages:\n",
		 prof_samples, prof_in_syscall);
	for (int n = 0; n < 30; n++) {
		int best = -1;

		for (int i = 0; i < PROF_SLOTS; i++)
			if (prof[i].count && (best < 0 || prof[i].count > prof[best].count))
				best = i;
		if (best < 0 || prof[best].count * 200 < prof_samples)
			break;
		if (prof_in_host(prof[best].page & ~1UL))
			host_log("  %5u  host %s+%#lx\n", prof[best].count,
				 (prof[best].page & 1) ? "called from " : "",
				 (unsigned long)((prof[best].page & ~1UL) - self));
		else if (prof[best].page & 1)
			host_log("  %5u  called from %#lx\n", prof[best].count,
				 (unsigned long)(prof[best].page & ~1UL));
		else
			host_log("  %5u  %#lx\n", prof[best].count, (unsigned long)prof[best].page);
		prof[best].count = 0;
	}
	memset(prof, 0, sizeof(prof));
	prof_samples = prof_in_syscall = 0;
}

static void profiler(void *arg)
{
	for (uint64_t next = host_now_ns() + 10000000000ULL;;) {
		svcSleepThread(3000000ULL);
		if (gx_main_thread)
			prof_sample(gx_main_thread);
		for (int i = 0; i < GX_MAX_THREADS; i++)
			if (gx_tp_tab[i].guest_tp != ~0UL && gx_tp_tab[i].thread != gx_main_thread)
				prof_sample(gx_tp_tab[i].thread);
		if (host_now_ns() >= next) {
			prof_report();
			next += 10000000000ULL;
		}
	}
}

/* Every so often, says in the log where the guest's threads are and what the
 * process costs: a guest that hangs leaves nothing else to go by. Nothing
 * here may wait on the kernel or, for long, on the lock of the log: those
 * are what hangs. */
/* GX_LOG_THREAD=1: the log served on the network by a thread of its own,
 * for a browser whose loop stops before it dies. */
/* The kernel's records of the process, all of them (free gaps too), quickly:
 * what report_kernel_use() counts every 10 s, without the rest. */
static void count_kernel_blocks(u64 *mapped, u64 *all)
{
	u64 addr = 0, size = 0, end;

	*mapped = *all = 0;
	svcGetInfo(&addr, InfoType_AslrRegionAddress, CUR_PROCESS_HANDLE, 0);
	svcGetInfo(&size, InfoType_AslrRegionSize, CUR_PROCESS_HANDLE, 0);
	end = addr + size;
	while (addr < end) {
		MemoryInfo info;
		u32 page_info;

		if (R_FAILED(svcQueryMemory(&info, &page_info, addr)) || !info.size)
			break;
		addr = info.addr + info.size;
		(*all)++;
		if (info.type != MemType_Unmapped && info.type != MemType_Reserved)
			(*mapped)++;
	}
}

static void log_thread(void *arg)
{
	u64 last_left = ~0ULL;

	(void)arg;
	for (int i = 0; !finished; i++) {
		log_tick();
		svcSleepThread(20000000ULL);
		if (!(i % 25)) {
			/* What is left of the console's memory, twice a second
			 * when it moves: what a death without a word comes after. */
			u64 total = 0, used = 0;

			svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
			svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
			if ((total - used) >> 23 != last_left >> 23) {
				last_left = total - used;
				host_log("gx: memory left %lu MB\n", (unsigned long)(last_left >> 20));
			}
			{
				/* And the kernel's records: their highest so far. */
				static u64 most;
				u64 mapped, all;

				count_kernel_blocks(&mapped, &all);
				if (all > most + 100 || all + 2000 < most) {
					host_log("gx: kernel records %lu (%lu mapped), most %lu\n", (unsigned long)all,
						 (unsigned long)mapped, (unsigned long)(all > most ? all : most));
					if (all > most)
						most = all;
				}
			}
		}
	}
}

/*
 * GX_PC_TRACE=1 (a trial): every 20 ms, where each guest thread that runs
 * its own code is, said in the log (served on the network by its own
 * thread with GX_LOG_THREAD): on the Switch 2 a fault ends the process
 * without a word, and the last of these lines are what it was running.
 * pid, tid, pc and lr, and the image the pc is in (its base) if any.
 */
static void pc_tracer(void *arg)
{
	/* GX_PC_TRACE=main: the first process's main thread alone, every 2 ms. */
	int main_only = getenv("GX_PC_TRACE") && !strcmp(getenv("GX_PC_TRACE"), "main");
	/* GX_PC_TRACE=busy: every thread that runs the guest's code (not in a
	 * syscall), every 2 ms. */
	int busy = getenv("GX_PC_TRACE") && !strcmp(getenv("GX_PC_TRACE"), "busy");
	/* GX_PC_TRACE=regs: as busy, every 1 ms, and for a thread in code that is
	 * no file's (a JIT's, WebAssembly's) its registers x18-x28 too. */
	int regs = getenv("GX_PC_TRACE") && !strcmp(getenv("GX_PC_TRACE"), "regs");
	/* GX_PC_TRACE=jump: running threads every 0.2 ms, said only when the
	 * page of their pc changes (where a loop is left for, before an end). */
	int jump = getenv("GX_PC_TRACE") && !strcmp(getenv("GX_PC_TRACE"), "jump");
	static uint64_t last_page[GX_MAX_THREADS + 1];

	busy |= regs | jump;
	(void)arg;
	while (!finished) {
		svcSleepThread(jump ? 200000ULL : regs ? 1000000ULL : main_only || busy ? 2000000ULL : 20000000ULL);
		for (int i = -1; i < (main_only ? 0 : GX_MAX_THREADS); i++) {
			/* -1: the first process's main thread, which is not in the
			 * table (the profiler's way, prof_sample()). */
			struct gx_thread *t = i < 0 ? gx_main_thread : gx_tp_tab[i].thread;
			ThreadContext ctx;
			Result rc;
			uint64_t base = 0;
			int kind;

			if (i >= 0 && (gx_tp_tab[i].guest_tp == ~0UL || t == gx_main_thread))
				continue;
			if (!t || !t->host_id || (busy && t->nr >= 0))
				continue;
			if (R_FAILED(svcSetThreadActivity((Handle)t->host_id, ThreadActivity_Paused)))
				continue;
			rc = svcGetThreadContext3(&ctx, (Handle)t->host_id);
			svcSetThreadActivity((Handle)t->host_id, ThreadActivity_Runnable);
			if (R_FAILED(rc))
				continue;
			kind = gmem_describe(ctx.pc.x, &base);
			if (jump) {
				uint64_t pg = ctx.pc.x >> 12;

				if (last_page[i + 1] == pg)
					continue;
				last_page[i + 1] = pg;
				/* Out of code that is no file's (a JIT's): who called,
				 * by the frame pointers, as far as they go in the
				 * guest's memory. */
				if (kind == 2 || kind == 0) {
					uint64_t fp = ctx.fp, chain[8] = { 0 };
					int depth = 0;

					while (depth < 8 && fp && !(fp & 7) && gmem_describe(fp, &(uint64_t){ 0 }) &&
					       gmem_accessible(fp, 16, 0)) {
						chain[depth++] = ((uint64_t *)fp)[1];
						fp = ((uint64_t *)fp)[0];
					}
					host_log("fp [%d %d] %#lx: %#lx %#lx %#lx %#lx %#lx %#lx %#lx %#lx\n",
						 t->proc ? t->proc->pid : 0, t->tid, (unsigned long)ctx.pc.x,
						 (unsigned long)chain[0], (unsigned long)chain[1], (unsigned long)chain[2],
						 (unsigned long)chain[3], (unsigned long)chain[4], (unsigned long)chain[5],
						 (unsigned long)chain[6], (unsigned long)chain[7]);
				}
			}
			if (regs && kind == 1) {
				host_log("rg [%d %d] pc %#lx x18 %#lx x19 %#lx x20 %#lx x21 %#lx x22 %#lx x23 %#lx "
					 "x24 %#lx x25 %#lx x26 %#lx x27 %#lx x28 %#lx fp %#lx sp %#lx\n",
					 t->proc ? t->proc->pid : 0, t->tid, (unsigned long)ctx.pc.x,
					 (unsigned long)ctx.cpu_gprs[18].x, (unsigned long)ctx.cpu_gprs[19].x,
					 (unsigned long)ctx.cpu_gprs[20].x, (unsigned long)ctx.cpu_gprs[21].x,
					 (unsigned long)ctx.cpu_gprs[22].x, (unsigned long)ctx.cpu_gprs[23].x,
					 (unsigned long)ctx.cpu_gprs[24].x, (unsigned long)ctx.cpu_gprs[25].x,
					 (unsigned long)ctx.cpu_gprs[26].x, (unsigned long)ctx.cpu_gprs[27].x,
					 (unsigned long)ctx.cpu_gprs[28].x, (unsigned long)ctx.fp, (unsigned long)ctx.sp);
				continue;
			}
			host_log("pc [%d %d %s] %#lx lr %#lx sp %#lx k%d base %#lx\n",
				 t->proc ? t->proc->pid : 0, t->tid, t->name, (unsigned long)ctx.pc.x,
				 (unsigned long)ctx.lr, (unsigned long)ctx.sp, kind, (unsigned long)base);
		}
	}
}

static void watchdog(void *arg)
{
	unsigned swaps = 0;
	int told = 0;

	for (int seconds = 10;; seconds += 10) {
		int locked = 0;

		svcSleepThread(10000000000ULL);
		if (finished)
			break;
		/* Three seconds for the screen (stage 1), which is where a
		 * thread never comes back from; a minute for the card (stage
		 * 3), which is only slow when a program is being read from it:
		 * the others that wait for the lock would wait for good once
		 * it is made anew. */
		for (int i = 0; i < 6000 && !(locked = mutexTryLock(&print_lock)); i++) {
			if (i >= 300 && print_stage != 3)
				break;
			svcSleepThread(10000000ULL);
		}
		if (locked) {
			mutexUnlock(&print_lock);
		} else {
			/* Its holder is not coming back: without it then. */
			int stage = print_stage;

			mutexInit(&print_lock);
			console_on = 0;
			host_log("\ngx: a thread kept the log to itself for 3 s, at stage %d\n", stage);
			if (!told++)
				report_stuck();
		}
		host_log("gx: after %d s\n", seconds);
		watch_begun = seconds / 10;
		bury_threads();
		video_report();
		gmem_report();
#ifdef GX_STOCK_MEMORY
		host_log("gx: RO's mappings of code: %d, %d at most, of 3500\n", jit_count, jit_peak);
#endif
		/* Horizon gives the process 96: gx's count of those it knows of
		 * (not the libraries', the GL driver's). */
		host_log("gx: threads of the host gx knows: %d (%d at most)\n", count_threads(), threads_peak);
		host_log("gx: threads paused for code still running at first: %lu, never off: %lu; "
			 "at most %d paused at once, depth %d\n", pauses_late, pauses_never, paused_most,
			 gx_pause_depth());
		host_log("gx: JITs' code: %ld MB committed, %ld MB at most, from %#lx to %#lx\n",
			 jit_pages >> 8, jit_pages_peak >> 8, (unsigned long)jit_lowest, (unsigned long)jit_highest);
		host_log("gx: disk: %lu MB read in %lu ms (%lu requests, %lu pieces)\n", (unsigned long)(disk_read_bytes >> 20),
			 (unsigned long)(disk_read_ns / 1000000), (unsigned long)disk_read_requests,
			 (unsigned long)disk_read_pieces);
		if (gl_swaps != swaps) {
			host_log("gx: gl: %u pictures in 10 s; %u gaps over 50 ms, %u over 100, "
				 "the longest %lu ms\n", gl_swaps - swaps, gl_gaps50, gl_gaps100,
				 (unsigned long)(gl_gap_max / 1000000));
			swaps = gl_swaps;
			gl_gaps50 = gl_gaps100 = 0;
			gl_gap_max = 0;
		}
		report_kernel_use();
		host_log("gx: host threads: %d\n", count_threads() + 1);   /* and this one */
#if defined(GX_STOCK_MEMORY) && !defined(GX_RO_MEMORY)
		{
			/* What of the stack region is not the images' window: the
			 * threads' stacks (STACKS_LEFT is kept for them). */
			u64 stack = 0, stack_size = 0, used = 0, at;

			svcGetInfo(&stack, InfoType_StackRegionAddress, CUR_PROCESS_HANDLE, 0);
			svcGetInfo(&stack_size, InfoType_StackRegionSize, CUR_PROCESS_HANDLE, 0);
			for (at = stack; at < stack + stack_size;) {
				MemoryInfo mi = { 0 };
				u32 pi;

				if (R_FAILED(svcQueryMemory(&mi, &pi, at)) || !mi.size)
					break;
				if (mi.type != MemType_Unmapped && (mi.addr + mi.size <= image_lo || mi.addr >= image_hi))
					used += mi.size;
				at = mi.addr + mi.size;
			}
			host_log("gx: stack region outside the images' window: %lu MB used\n",
				 (unsigned long)(used >> 20));
		}
#endif
		host_system_resource_log("10 s");
		gx_report_threads();
		gx_report_syscall_cost();
		hostfs_nx_report();
		hostfs_nx_flush();   /* what the profile gathered: on the card within 10 s */
		watch_done = seconds / 10;
		if (kernel_asked) {
			host_log("gx: the kernel has not answered for 10 s\n");
			if (!told++)
				report_stuck();
		} else {
			kernel_asked = 1;
		}
		sync_log();
	}
}

#ifdef __SWITCH2__
/* On the Switch 2 a fault ends the process without a word, and the browser
 * was seen to end about 13 s in, whatever it was doing: from 10 s to 30 s,
 * where every guest thread is, twice a second, so that the last of these
 * in the log is from just before. */
static void beacon(void *arg)
{
	u64 start = armGetSystemTick();

	svcSleepThread(10000000000ULL);
	while (!finished && armTicksToNs(armGetSystemTick() - start) < 30000000000ULL) {
		host_log("gx: beacon at %lu ms\n",
			 (unsigned long)(armTicksToNs(armGetSystemTick() - start) / 1000000));
		gx_report_threads();
		sync_log();
		svcSleepThread(500000000ULL);
	}
}
#endif

/* The only thread that draws: consoleUpdate() is not thread-safe, and the
 * console may stop for good in there (see console_off()). */
static void display(void *arg)
{
	for (;;) {
		mutexLock(&screen_lock);
		if (console_on)
			consoleUpdate(NULL);
		mutexUnlock(&screen_lock);
		svcSleepThread(16666666ULL);
	}
}

#ifdef __SWITCH2__
/* ---------- leaving to the Homebrew loader ----------
 *
 * The program ends by returning to the Homebrew loader, in the same process
 * (the game hbmenu was started from), which then starts hbmenu or the
 * launcher: so it must leave the process as it found it. Its threads
 * ended, the guest's memory given back, every file closed, the heap as the
 * loader made it; libounce's own way out (__libnx_exit()) closes the
 * services, the GPU's and the window. Ended with svcExitProcess() instead,
 * the game went with it: the HOME menu, and the game started again with R
 * held to have hbmenu.
 *
 * Threads cannot be ended from outside: each ends itself where it waits.
 * Every wait goes through the three calls wrapped below (build-nx.sh,
 * --wrap): while leaving, a thread that comes to one, or wakes in one, ends
 * there (svcExitThread(): its keys' destructors may wait, which would come
 * back here; its stack is then free for threadClose()).
 * Those waiting are woken: a condition variable's waiters signalled (each
 * says its key in wait_slots), a handle's cancelled. A thread waking with
 * its condition variable's mutex lets it go first.
 */
static volatile int dying;
static Thread *main_self;   /* the one that does the leaving, never ended */

#define WAIT_SLOTS 1024
static volatile Handle wait_owner[WAIT_SLOTS];
static u32 *volatile wait_key[WAIT_SLOTS];

Result __real_svcWaitProcessWideKeyAtomic(u32 *mutex, u32 *key, u32 tag, u64 timeout);
Result __real_svcWaitSynchronization(s32 *index, const Handle *handles, s32 count, u64 timeout);
void __real_svcSleepThread(s64 nano);

static inline int must_die(void)
{
	return __atomic_load_n(&dying, __ATOMIC_RELAXED) && threadGetSelf() != main_self;
}

static void NX_NORETURN die_here(u32 *mutex)
{
	if (mutex)
		mutexUnlock((Mutex *)mutex);
	svcExitThread();
	__builtin_unreachable();
}

static int wait_slot_take(u32 *key)
{
	Handle h = threadGetCurHandle();
	u32 first = (h * 2654435761u) >> 22;

	for (int i = 0; i < 32; i++) {
		int s = (first + i) & (WAIT_SLOTS - 1);
		Handle expected = 0;

		if (__atomic_compare_exchange_n(&wait_owner[s], &expected, h, 0, __ATOMIC_SEQ_CST,
						__ATOMIC_SEQ_CST)) {
			wait_key[s] = key;
			return s;
		}
	}
	return -1;
}

static void wait_slot_give(int s)
{
	if (s < 0)
		return;
	wait_key[s] = NULL;
	__atomic_store_n(&wait_owner[s], 0, __ATOMIC_SEQ_CST);
}

Result __wrap_svcWaitProcessWideKeyAtomic(u32 *mutex, u32 *key, u32 tag, u64 timeout)
{
	int s;
	Result rc;

	if (must_die())
		die_here(mutex);   /* held, about to be let go by the wait */
	s = wait_slot_take(key);
	rc = __real_svcWaitProcessWideKeyAtomic(mutex, key, tag, timeout);
	wait_slot_give(s);
	if (must_die())
		die_here(R_SUCCEEDED(rc) ? mutex : NULL);   /* signalled: held again */
	return rc;
}

Result __wrap_svcWaitSynchronization(s32 *index, const Handle *handles, s32 count, u64 timeout)
{
	int s;
	Result rc;

	if (must_die())
		die_here(NULL);
	s = wait_slot_take(NULL);
	rc = __real_svcWaitSynchronization(index, handles, count, timeout);
	wait_slot_give(s);
	if (must_die())
		die_here(NULL);
	return rc;
}

void __wrap_svcSleepThread(s64 nano)
{
	if (must_die())
		die_here(NULL);
	/* Long sleeps (the watchdog's ten seconds) in pieces: leaving does
	 * not wait for their end. */
	while (nano > 200000000LL) {
		__real_svcSleepThread(100000000LL);
		nano -= 100000000LL;
		if (must_die())
			die_here(NULL);
	}
	__real_svcSleepThread(nano);
	if (must_die())
		die_here(NULL);
}

/* For a thread that waits in nothing wrapped (nat.c's, in poll()): it ends
 * here while leaving, holding no lock. */
void host_end_if_leaving(void)
{
	if (must_die())
		die_here(NULL);
}

int nx_threads_sweep(int close, Handle *handles, int max, int *count);
void hostfs_close_all(void);

/*
 * A thread ended by die_here() (svcExitThread(), not threadExit()) is still
 * on libounce's list of threads and has its TLS array: threadClose() then
 * refuses it (0x1759), and its stack stays mapped. What threadExit() would
 * have done, done here for it once every other thread has ended (nothing
 * else touches the list then).
 */
void gx_thread_unlink(Thread *t)
{
	if (t->prev_next)
		*t->prev_next = t->next;
	if (t->next)
		t->next->prev_next = t->prev_next;
	t->tls_array = NULL;
	t->next = NULL;
	t->prev_next = NULL;
}

static int thread_ended(Handle h)
{
	Result rc;

	if (!h || h == envGetMainThreadHandle())
		return 1;
	rc = waitSingleHandle(h, 0);
	return R_SUCCEEDED(rc) || R_VALUE(rc) == KERNELRESULT(InvalidHandle);
}

/* Where a thread that will not end is: its pc and lr from gx's start (gx.map
 * names them). */
static void say_where(Handle h)
{
	extern char _start[];
	ThreadContext ctx;

	if (R_FAILED(svcSetThreadActivity(h, ThreadActivity_Paused)))
		return;
	for (int i = 0; i < 1000 && R_FAILED(svcGetThreadContext3(&ctx, h)); i++)
		__real_svcSleepThread(1000000);
	if (R_SUCCEEDED(svcGetThreadContext3(&ctx, h)))
		host_log("gx: leaving: thread %#x at gx+%#lx, from gx+%#lx\n", h,
			 (unsigned long)(ctx.pc.x - (u64)_start), (unsigned long)(ctx.lr - (u64)_start));
	svcSetThreadActivity(h, ThreadActivity_Runnable);
}

/* The threads not ended, their handles in alive (as many as fit); with say,
 * which they are in the log. */
static int threads_left(Handle *alive, int max, int say)
{
	int n = 0, count = 0, left;
	Handle nx[64];

	for (int i = 0; i < known_count && i < MAX_KNOWN; i++)
		if (!thread_ended(known[i].handle)) {
			if (n < max)
				alive[n] = known[i].handle;
			n++;
			if (say) {
				host_log("gx: leaving: %s thread %#x still there\n", known[i].what, known[i].handle);
				say_where(known[i].handle);
			}
		}
	for (int i = 0; i < START_SLOTS; i++) {
		struct start *s = start_slots[i];

		if (s && !thread_ended(s->thread.handle)) {
			if (n < max)
				alive[n] = s->thread.handle;
			n++;
		}
	}
	for (int i = 0; i < kept_count; i++)
		if (!thread_ended(kept_threads[i]->handle)) {
			if (n < max)
				alive[n] = kept_threads[i]->handle;
			n++;
		}
	left = nx_threads_sweep(0, nx, 64, &count);
	for (int i = 0; i < count && n < max; i++) {
		alive[n++] = nx[i];
		if (say)
			say_where(nx[i]);
	}
	if (say && left)
		host_log("gx: leaving: %d of the kernel's threads still there\n", left);
	return n + (left - count > 0 ? left - count : 0);
}

/* Every thread but this one ended; how many would not (0: all did). */
static int threads_stop(void)
{
	Handle alive[512];
	u64 start = armGetSystemTick();
	int n = 0;

	__atomic_store_n(&dying, 1, __ATOMIC_SEQ_CST);
	for (int round = 0; round < 300; round++) {
		n = threads_left(alive, 512, 0);
		if (!n)
			break;
		/* Paused ones (the guest's, around a change of code) go on, to
		 * their next wait. */
		for (int i = 0; i < n && i < 512; i++)
			svcSetThreadActivity(alive[i], ThreadActivity_Runnable);
		for (int s = 0; s < WAIT_SLOTS; s++) {
			Handle owner = wait_owner[s];
			u32 *key = wait_key[s];

			if (!owner)
				continue;
			if (key)
				svcSignalProcessWideKey(key, -1);
			else
				svcCancelSynchronization(owner);
		}
		__real_svcSleepThread(10000000ULL);
	}
	host_log("gx: leaving: threads ended in %lu ms, %d left\n",
		 (unsigned long)(armTicksToNs(armGetSystemTick() - start) / 1000000), n);
	if (n)
		threads_left(alive, 512, 1);
	return n;
}

/* The ended threads' records and stacks given back. */
static void threads_close(void)
{
	Handle unused[1];
	int count, n[4] = { 0 }, failed[4] = { 0 };
	Result first_rc = 0;

#define CLOSE(kind, t) do { \
		Result rc_; \
		gx_thread_unlink(t); \
		rc_ = threadClose(t); \
		n[kind]++; \
		if (R_FAILED(rc_)) { \
			failed[kind]++; \
			if (!first_rc) \
				first_rc = rc_; \
		} \
	} while (0)
	bury_threads();
	for (int i = 0; i < START_SLOTS; i++) {
		struct start *s = start_slots[i];

		if (s && thread_ended(s->thread.handle)) {
			start_slots[i] = NULL;
			CLOSE(0, &s->thread);
		}
	}
	for (int i = 0; i < kept_count; i++)
		if (kept_threads[i]->handle && thread_ended(kept_threads[i]->handle)) {
			CLOSE(1, kept_threads[i]);
			kept_threads[i]->handle = 0;
		}
	n[2] = nx_threads_sweep(1, unused, 0, &count);
	/* Libraries' threads, made through pthread: a joined one was closed
	 * by its library already (its handle then invalid). */
	for (int i = 0; i < LIBRARY_THREADS; i++) {
		Thread *t = library_threads[i];

		if (t && t->handle && R_SUCCEEDED(waitSingleHandle(t->handle, 0))) {
			CLOSE(3, t);
			t->handle = 0;
		}
		library_threads[i] = NULL;
	}
#undef CLOSE
	host_log("gx: leaving: closed %d of ours (%d failed), %d of the host's (%d), %d libraries' (%d), "
		 "%d kernel's not ended; first failure %#x\n", n[0], failed[0], n[1], failed[1], n[3], failed[3],
		 n[2], first_rc);
}

/* The guest's memory given back: the images (code through RO), and the data
 * of the alias region. */
static int memory_give_back(void)
{
	u64 data = 0, failed = 0;
	int images_failed = 0;

	if (image_hi > image_lo && host_decommit_inner((void *)image_lo, image_hi - image_lo)) {
		host_log("gx: leaving: the images were not all given back\n");
		images_failed = 1;
	}
	for (u64 addr = alias_lo; addr < alias_hi;) {
		MemoryInfo mi = { 0 };
		u32 pi;
		u64 lo, hi;

		if (R_FAILED(svcQueryMemory(&mi, &pi, addr)) || !mi.size)
			break;
		lo = mi.addr < addr ? addr : mi.addr;
		hi = mi.addr + mi.size < alias_hi ? mi.addr + mi.size : alias_hi;
		if ((mi.type & 0xff) != MemType_Unmapped) {
			if (mi.perm != Perm_Rw)
				svcSetMemoryPermission((void *)lo, hi - lo, Perm_Rw);
			if (R_SUCCEEDED(svcUnmapPhysicalMemory((void *)lo, hi - lo))) {
				data += hi - lo;
			} else {
				if (!failed)
					host_log("gx: leaving: %#lx+%#lx (type %#x) not given back\n",
						 (unsigned long)lo, (unsigned long)(hi - lo), mi.type);
				failed += hi - lo;
			}
		}
		addr = hi;
	}
	host_log("gx: leaving: %lu MB of data given back, %lu MB not\n", (unsigned long)(data >> 20),
		 (unsigned long)(failed >> 20));
	return images_failed || failed ? -1 : 0;
}

/* What the process has, by kind, and what of the heap is not plain memory
 * (lent to a service, mapped elsewhere): what would be in the next program's
 * way. 0 when nothing is. */
static int mapped_blocks, mapped_blocks_at_start = -1;   /* stacks: threads not closed */

static int memory_report(const char *when)
{
	static const char *const names[] = { "free", "io", "normal", "code", "code data", "heap",
		"shared", "alias", "module", "module data", "ipc", "mapped (stacks)", "tls", "transfer (isolated)",
		"transfer", "process", "reserved", "ipc 1", "ipc 3", "kernel stack", "code ro", "code rw" };
	u64 heap = 0, heap_size = 0, size[32] = { 0 }, total = 0, used = 0;
	int count[32] = { 0 }, odd = 0;

	svcGetInfo(&heap, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
	svcGetInfo(&heap_size, InfoType_HeapRegionSize, CUR_PROCESS_HANDLE, 0);
	for (u64 addr = 0, guard = 0; guard < 200000; guard++) {
		MemoryInfo mi = { 0 };
		u32 pi, type;

		if (R_FAILED(svcQueryMemory(&mi, &pi, addr)) || !mi.size)
			break;
		type = mi.type & 0xff;
		if (type < 32) {
			count[type]++;
			size[type] += mi.size;
		}
		if (type != MemType_Unmapped && mi.addr >= heap && mi.addr < heap + heap_size &&
		    (type != MemType_Heap || mi.attr || mi.perm != Perm_Rw)) {
			if (odd < 80)
				host_log("gx: %s: heap %#lx+%#lx type %#x attr %#x perm %#x\n", when,
					 (unsigned long)mi.addr, (unsigned long)mi.size, mi.type, mi.attr, mi.perm);
			odd++;
		}
		if (type == MemType_MappedMemory)
			host_log("gx: %s: mapped %#lx+%#lx\n", when, (unsigned long)mi.addr, (unsigned long)mi.size);
		if (mi.addr + mi.size <= addr)
			break;
		addr = mi.addr + mi.size;
	}
	for (int t = 0; t < 32; t++)
		if (count[t] && t != MemType_Unmapped)
			host_log("gx: %s: %s: %d blocks, %lu KB\n", when, t < 22 ? names[t] : "?", count[t],
				 (unsigned long)(size[t] >> 10));
	svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
	svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
	{
		u64 res = 0, res_used = 0;

		svcGetInfo(&res, InfoType_SystemResourceSizeTotal, CUR_PROCESS_HANDLE, 0);
		svcGetInfo(&res_used, InfoType_SystemResourceSizeUsed, CUR_PROCESS_HANDLE, 0);
		host_log("gx: %s: %lu MB used of %lu, %d odd blocks in the heap, system resource %lu KB of %lu, "
			 "RO's code mappings %d (%d at most, %lu made, %lu taken away)\n", when,
			 (unsigned long)(used >> 20), (unsigned long)(total >> 20), odd,
			 (unsigned long)(res_used >> 10), (unsigned long)(res >> 10), jit_count, jit_peak,
			 jit_made, jit_unmade);
	}
	mapped_blocks = count[MemType_MappedMemory];
	if (mapped_blocks_at_start < 0)
		mapped_blocks_at_start = mapped_blocks;
	return odd;
}

/* Everything of ours ended and given back; 0 when the process is as the
 * loader left it but for the heap's size (loader_return()). */
static int loader_exit(void)
{
	int left, log_fd = log_file ? fileno(log_file) : -1;

	left = threads_stop();
	threads_close();
	if (left)
		return -1;
	/* A lock a thread held when it ended is never let go. */
	if (!mutexTryLock(&mem_lock)) {
		host_log("gx: leaving: the memory's lock is held\n");
		return -1;
	}
	mutexUnlock(&mem_lock);
	hostfs_close_all();
	if (profile_image.file) {
		fflush(profile_image.file);
		fsync(fileno(profile_image.file));
		fclose(profile_image.file);
		profile_image.file = NULL;
	}
	for (int fd = 3; fd < 1024; fd++)
		if (fd != log_fd && fd != log_listener && fd != log_client)
			close(fd);
	if (memory_give_back())
		return -1;
	memory_report("leaving");
	/* The services whose memory is ours (lent to them): the network's, the
	 * sound's, the microphone's. libounce's way out closes them too. */
#define STEP(what) do { \
		host_log("gx: leaving: %s\n", what); \
		if (log_file) \
			fflush(log_file); \
		log_tick(); \
	} while (0)
	/* What the system keeps for the process, which goes on in the loader:
	 * the processor back at its usual speed (its boost slows the GPU:
	 * hbmenu and the launcher stayed black after a Quit that came while
	 * boosted), and no video playing (it keeps the console awake). */
	STEP("the processor's speed");
	appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
	appletSetMediaPlaybackState(false);
	STEP("the sound");
	if (audio_started) {
		audoutStopAudioOut();
		audoutExit();
	}
	STEP("the microphone");
	if (capture_on) {
		audinStopAudioIn();
		audinExit();
	}
	STEP("the network");
	log_listener = log_client = -1;
	socketExit();
	STEP("done");
#undef STEP
	memory_report("services closed");
	/* Every thread's stack given back (the main thread's alone, as at the
	 * start): what is left in the heap is the GPU's and the window's, which
	 * libounce's way out closes. */
	return mapped_blocks > mapped_blocks_at_start ? -1 : 0;
}
#endif

#ifdef __SWITCH2__

/* Back to the Homebrew loader, after loader_exit(): the heap as it made it
 * (__libnx_initheap() made it smaller for the guest), the launcher next or
 * hbmenu, and libounce's way out (services, GPU, window) without the C
 * library's destructors, whose threads are gone. */
static void NX_NORETURN leave(void);

static void NX_NORETURN loader_return(int launcher)
{
	extern void NX_NORETURN __libnx_exit(int rc);

	if (envHasHeapOverride()) {
		u64 region = 0;
		void *base;

		svcGetInfo(&region, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
		if (R_FAILED(svcSetHeapSize(&base, (u64)envGetHeapOverrideAddr() + envGetHeapOverrideSize() - region)))
			leave();
	}
	if (launcher) {
		static char args[FS_MAX_PATH + 8];

		snprintf(args, sizeof(args), "\"%s\"", gx_self());
		envSetNextLoad(gx_self(), args);
	}
	__libnx_exit(0);
}
#endif

/* Ends the process. An application (Chromium NX installed as a forwarder) has
 * to tell AM it is leaving, as the Homebrew Loader does when a program
 * returns: ended with svcExitProcess() alone, the HOME menu says "the
 * software was closed because an error occurred". AM then ends us. */
static void NX_NORETURN leave(void)
{
	AppletType type = appletGetAppletType();

	if (type == AppletType_Application || type == AppletType_SystemApplication) {
		Service *self = appletGetServiceSession_SelfController();

		if (self && serviceIsActive(self) && R_SUCCEEDED(serviceDispatch(self, 0)))
			for (int i = 0; i < 500; i++)
				svcSleepThread(10000000ULL);
	}
	svcExitProcess();
	__builtin_unreachable();
}

/* Chromium reserves more addresses than a program started the usual way has:
 * the Homebrew Loader gives its programs 36 bits of them (64 GB), and a
 * program installed as a title of its own can be given 39 (512 GB). Says so
 * and waits for + if this is the small kind; returns whether it is large. */
static int enough_addresses(PadState *pad)
{
	u64 size = 0;

	svcGetInfo(&size, InfoType_AslrRegionSize, CUR_PROCESS_HANDLE, 0);
	if (size >= (256ULL << 30))
		return 1;
	printf("Firefox Ounce\n\n"
	       "Firefox needs a 39-bit address space, and this one is smaller\n"
	       "(%lu GB of addresses, 512 GB are needed).\n\n"
	       "Install Firefox Ounce as a forwarder with Sphaira, choosing a\n"
	       "39-bit address space for it, then start it from the HOME menu.\n\n"
	       "+: quit\n", (unsigned long)(size >> 30));
	while (appletMainLoop()) {
		consoleUpdate(NULL);
		padUpdate(pad);
		if (padGetButtonsDown(pad) & HidNpadButton_Plus)
			break;
		svcSleepThread(16666666ULL);
	}
	return 0;
}

int main(int argc, char **argv)
{
	static Thread display_thread, watchdog_thread, probe_thread;
	PadState pad;
	int choice;

#ifdef __SWITCH2__
	main_self = threadGetSelf();
#endif
	cores_init();
	if (!browser_mode) {
		extern int launcher_main(int argc, char **argv);

		return launcher_main(argc, argv);
	}
#if defined(GX_STOCK_MEMORY) && !defined(GX_RO_MEMORY)
	/* Before any thread: their stacks go anywhere in the stack region. */
	images_reserve();
#endif
	consoleInit(NULL);
	/* Any number of players, so that Joy-Con taken off, put back or paired
	 * while we run are let in (with one, only the HOME menu takes them);
	 * all of them read as one pad. */
	padConfigureInput(8, HidNpadStyleSet_NpadStandard);
	padInitializeAny(&pad);
	if (!enough_addresses(&pad)) {
		consoleExit(NULL);
		leave();   /* not a return: see __libnx_initheap() */
	}
	mkdir(gx_app_dir(), 0777);
	read_commands();
	/* A menu only when there is something to choose, or when L is held. */
	padUpdate(&pad);
	choice = command_count > 1 || (padGetButtons(&pad) & HidNpadButton_L) ? menu(&pad) : 0;
	if (choice < 0) {
		consoleExit(NULL);
		leave();   /* not a return: see __libnx_initheap() */
	}
	consoleClear();
	log_file = fopen(gx_app_path(GX_LOG), "w");
	/* Written in large pieces once things run: see host_console_write(). */
	if (log_file)
		setvbuf(log_file, NULL, _IOFBF, 64 << 10);
#ifdef __SWITCH2__
	memory_report("at the start");   /* what leaving compares with */
#if defined(GX_STOCK_MEMORY) && !defined(GX_RO_MEMORY)
	{
		u64 stack = 0, stack_size = 0, window = 0;

		svcGetInfo(&stack, InfoType_StackRegionAddress, CUR_PROCESS_HANDLE, 0);
		svcGetInfo(&stack_size, InfoType_StackRegionSize, CUR_PROCESS_HANDLE, 0);
		for (int i = 0; i < image_piece_count; i++)
			window += image_pieces[i].end - image_pieces[i].start;
		host_log("gx: stack region %lu MB, %lu MB of it free; the images' window %lu MB in %d pieces\n",
			 (unsigned long)(stack_size >> 20), (unsigned long)(images_run >> 20),
			 (unsigned long)(window >> 20), image_piece_count);
	}
#endif
#endif
	booster_start();   /* its thread logs: once there is a log */
	host_log("gx: %d cores (mask %#lx)\n", core_count, (unsigned long)cores);
#ifdef __SWITCH2__
	/* What the GL driver (OunceVK, Mesa) says goes to stderr: into the log,
	 * with its EGL messages in full, while EGL on the Switch 2 is new. */
	{
		static const devoptab_t dotab_log = { .name = "log", .write_r = stderr_to_log };

		devoptab_list[STD_ERR] = &dotab_log;
		setenv("EGL_LOG_LEVEL", "debug", 1);
		/* NVK's own errors, with the stage the GPU failed to open at. */
		setenv("NVK_DEBUG", "errors", 1);
	}
#endif

	if (commands[choice][0] == '[' && strchr(commands[choice], ']'))
		memmove(commands[choice], strchr(commands[choice], ']') + 1,
			strlen(strchr(commands[choice], ']')));
	game_bindings_parse(NULL);
	/* The options, before the program (launch.txt, from the launcher):
	 *   -w / -b       a Wayland display / the browser's debugging pipe
	 *   @img / =img   the root image / the profile image, next to the NRO
	 *   -c<n>         processors the guest is told about
	 *   -T            YouTube's TV page, full screen
	 *   -F / -R       start full screen / in portrait (My sites)
	 *   -M<n>         the pad's mode: 0 browser, 1 keyboard and mouse, 2 controller
	 *   -K<k>,...     the keyboard and mouse keys, in keys.h's order
	 *   -N<url>       a page to go to once open (chrome:// ones)
	 *   -A<l>,<t>,<r>,<b>  where the address bar is
	 *   -l            720p on a TV too
	 *   -4            4K on a TV (3840 x 2160), not 1080p
	 *   -S<MB>        the profile's image made that large (never smaller)
	 *   -p            diagnostics in the log; -t traces every syscall
	 *   -x<letters>   experiments (b, h, p, d: see below) */
	for (char *word = strtok(commands[choice], " "); word && guest_argc < MAX_ARGS;
	     word = strtok(NULL, " ")) {
		/* Before the program: -t, -b, @<root image>, ><guest file to copy out>. */
		if (!guest_argc && !strcmp(word, "-t"))
			gx_trace = 1;
		else if (!guest_argc && !strcmp(word, "-b"))
			browser = 1;
		else if (!guest_argc && !strcmp(word, "-w"))
			wayland = 1;
		else if (!guest_argc && !strcmp(word, "-T"))
			tv_mode = 1;
		else if (!guest_argc && !strcmp(word, "-l"))
			stay_720p = 1;   /* not 1080p on a TV: faster */
		else if (!guest_argc && !strcmp(word, "-4"))
			tv_4k = 1;   /* 4K on a TV: three pixels to the unit */
		else if (!guest_argc && !strncmp(word, "-S", 2))
			profile_size_mb = atoi(word + 2);   /* the profile's size (profile_grow_file()) */
		else if (!guest_argc && !strcmp(word, "-F"))
			start_full_screen = 1;   /* a site of the launcher's, full screen */
		else if (!guest_argc && !strncmp(word, "-M", 2))
			overlay_set_mode(atoi(word + 2));   /* the pad's mode from the start */
		else if (!guest_argc && !strcmp(word, "-R"))
			wl_set_portrait(1);   /* a site of the launcher's, in portrait */
		else if (!guest_argc && !strncmp(word, "-N", 2))
			cdp_start_url(word + 2);   /* a page Chromium will not open from its command line */
		else if (!guest_argc && !strncmp(word, "-K", 2))
			game_bindings_parse(word + 2);   /* the keyboard and mouse mode's keys */
		else if (!guest_argc && !strcmp(word, "-P")) {
#if defined(GX_STOCK_MEMORY) && !defined(GX_RO_MEMORY)
			/* Not on the Switch 2 yet: no shared memory between the
			 * processes (gmem.c) and 127 GB of addresses; the browser
			 * stopped without a word as it started. */
			host_log("gx: several processes, in the window of the images\n");
			multi_process = 1;
			gx_hibernate = 1;   /* threads that wait long: see gsys.c */
#else
			/* Every process reserves tens of gigabytes (PartitionAlloc
			 * alone 32, and 64 for a moment to align them): all the
			 * addresses there are, at a byte a page for gx. */
			multi_process = 1;
			gmem_keep_big_places = 1;
			cdp_store_button = 0;   /* the store's own works then */
			gx_arena_want = 448UL << 30;
			gx_hibernate = 1;   /* threads that wait long: see gsys.c */
#endif
		}
		else if (!guest_argc && !strcmp(word, "-p"))
			profiling = cdp_network_log = 1;
		else if (!guest_argc && (isalpha((unsigned char)word[0]) || word[0] == '_') &&
			 strchr(word, '=') && extra_envc < MAX_EXTRA_ENV)
		{
			extra_env[extra_envc++] = word;   /* NAME=value: the program's environment */
			/* And gx's own knobs (GX_WL_TRACE...), which it reads, and
			 * the GL driver's (ZINK_DEBUG...: Mesa is in gx). */
			if (!strncmp(word, "GX_", 3) || !strncmp(word, "ZINK_", 5) || !strncmp(word, "NVK_", 4) ||
			    !strncmp(word, "NAK_", 4) || !strncmp(word, "MESA_", 5)) {
				char *eq = strchr(word, '=');

				*eq = 0;
				setenv(word, eq + 1, 1);
				*eq = '=';
			}
		}
		else if (!guest_argc && !strncmp(word, "-x", 2)) {
			experiment = word + 2;
			tmp_in_memory = !!strchr(experiment, 't');
			no_kernel_prio = !!strchr(experiment, 'b');
			gx_no_priorities = !!strchr(experiment, 'p');
			lkl_blk_sync = !!strchr(experiment, 'd');
			log_every_line = !!strchr(experiment, 's');
			input_script_on = !!strchr(experiment, 'i');   /* -xi: gx-input.txt */
			/* -xg: each GL and EGL call of the guest's in the log. */
			if (strchr(experiment, 'g'))
				gx_hostcall_tracing = 1;
		}
		else if (!guest_argc && !strncmp(word, "-A", 2)) {
			int l, t, r, b;   /* -A<left>,<top>,<right>,<bottom>: the address bar */

			if (sscanf(word + 2, "%d,%d,%d,%d", &l, &t, &r, &b) == 4)
				wl_address_bar(l, t, r, b);
		}
		else if (!guest_argc && !strncmp(word, "-c", 2) && word[2]) {
			cpu_count = atoi(word + 2);
#ifdef __SWITCH2__
			/* -c3 is the Switch 1's three cores: as many as there are. */
			if (cpu_count == 3 && core_count > 3)
				cpu_count = core_count;
#endif
		}
		else if (!guest_argc && word[0] == '@')
			root_image_name = word + 1;
		else if (!guest_argc && word[0] == '=')
			profile_name = word + 1;
		else if (!guest_argc && word[0] == '>')
			export_path = word + 1;
		else
			guest_argv[guest_argc++] = word;
	}
	if (!guest_argc)
		guest_argv[guest_argc++] = "/bin/hello";
	/* The options added below are Chromium's: another program (Firefox) took
	 * them for pages to open ("--renderer-process-limit=1" became a tab of
	 * 0.0.0.1). */
	int is_chromium = strstr(guest_argv[0], "chromium") != NULL;

	guest_is_chromium = is_chromium;

	/* Every client is told the screen's scale (wl_fractional, wl.h): Firefox
	 * with its GL draws at 1920 x 1080 too, its pages laid out at 1280.
	 * The address bar wl.c knows is Chromium's: another program's fields say
	 * themselves when they take the keys (text-input-v3), and a finger at
	 * Chromium's address opened the keyboard over Firefox's tabs. */
	if (!is_chromium) {
		wl_address_bar(0, 0, 0, 0);
		wl_output_pixels = 1;   /* Firefox: the output's size in pixels (wl.c) */
	}
	/* The console's theme, which Chromium has no way to ask about here (it
	 * asks GTK or the desktop over D-Bus): dark, its windows and the pages'
	 * prefers-color-scheme are dark too, as its "Device" setting means. */
	if (wayland && is_chromium && guest_argc < MAX_ARGS) {
		ColorSetId theme = ColorSetId_Light;

		if (R_SUCCEEDED(setsysInitialize())) {
			setsysGetColorSetId(&theme);
			setsysExit();
		}
		if (theme == ColorSetId_Dark)
			guest_argv[guest_argc++] = "--force-dark-mode";
	}
	/* On a TV (the console in its dock), 1080p: the screen is made
	 * 1920 x 1080 (gl_screen()) and Chromium is told to draw at one and a
	 * half times (wl.c, wp_fractional_scale_v1), so that pages are laid out
	 * as on the console's own screen, only sharper. It follows the console
	 * in and out of the dock (tv_screen()). */
	if (wayland && !stay_720p)
		tv_screen();
	if (start_full_screen && !tv_mode && is_chromium && guest_argc < MAX_ARGS)
		guest_argv[guest_argc++] = "--start-fullscreen";
	/* -P: the browser as several processes, gx's (gsys.c): its pages in a
	 * process of their own, one for all of them (each costs threads, and the
	 * console gives 96 in all: the browser alone uses 80), and the rest
	 * where it was. The network and sound services stay in the browser's
	 * process (their own would be two more), as the GPU's does
	 * (--in-process-gpu); no spare renderer started ahead, no thread to watch
	 * for hangs, one for rasterising. Chromium takes only the last
	 * --enable-features and --disable-features. */
	if (multi_process && is_chromium) {
		static char disabled[1024];
		int kept = 1;

		for (int i = 1; i < guest_argc; i++) {
			if (!strcmp(guest_argv[i], "--single-process"))
				continue;
			if (!strncmp(guest_argv[i], "--disable-features=", 19)) {
				snprintf(disabled, sizeof(disabled),
					 "%s,AudioServiceOutOfProcess,SpareRendererForSitePerProcess,EnableHangWatcher,"
					 "InitialWebUI,WebUIToolbar,WebUIReloadButton,WebUIBackForwardButton,"
					 "WebUIHomeButton,WebUILocationBar,WebUISplitTabsButton,PrewarmWebUIContents,"
					 "InstantUsesSpareRenderer,SpeculativeServiceWorkerWarmUp,PreloadTopChromeWebUI,"
					 "ProactivelySwapBrowsingInstance,MojoVideoCapture,"
					 "WebUIOmniboxPopup,WebUIOmniboxFullPopup,WebUIOmniboxAimPopup,"
					 "GPUPersistentCache",   /* an error of it ended the browser */
					 guest_argv[i]);
				guest_argv[i] = disabled;
			}
			guest_argv[kept++] = guest_argv[i];
		}
		guest_argc = kept;
		if (guest_argc + 5 <= MAX_ARGS) {
			/* Before the page to open, if there is one. */
			char *page = guest_argc > 1 && strncmp(guest_argv[guest_argc - 1], "--", 2) ?
					     guest_argv[--guest_argc] : NULL;

			guest_argv[guest_argc++] = "--renderer-process-limit=1";
			/* A worker more for each task that waits more than a
			 * moment (on a slow disk, most of them): 24 of them in three
			 * processes. Not before 30 s. */
			guest_argv[guest_argc++] = "--enable-features=NetworkServiceInProcess2,"
						   "ThreadPoolForegroundBlockingTimeouts:MayBlockThreshold/30s/"
						   "BlockedWorkersPoll/30s";
			guest_argv[guest_argc++] = "--disable-site-isolation-trials";   /* one renderer */
			guest_argv[guest_argc++] = "--num-raster-threads=1";
			if (page)
				guest_argv[guest_argc++] = page;
		}
		host_log("gx: the browser runs as several processes\n");
	}
	if (tv_mode && is_chromium && guest_argc + 2 <= MAX_ARGS) {
		static char features[1024];

		/* Nor does it say what Chromium it is in other headers (client
		 * hints). Chromium takes only the last --disable-features. */
		for (int i = 1; i < guest_argc; i++)
			if (!strncmp(guest_argv[i], "--disable-features=", 19)) {
				snprintf(features, sizeof(features), "%s,UserAgentClientHint", guest_argv[i]);
				guest_argv[i] = features;
			}
		guest_argv[guest_argc++] = "--user-agent=" TV_USER_AGENT;
		/* Full screen without the bubble that says how to leave it: since
		 * Chromium 151 a full screen whose bubble is not seen presented
		 * within 1.5 s is undone, and on the Switch 2 (and on the PC) it is
		 * not seen. There is nothing to leave it for here. */
		guest_argv[guest_argc++] = "--kiosk";
		wl_address_bar(0, 0, 0, 0);   /* none on the screen */
	}

	/* Everything runs on created threads: on the main thread of a homebrew,
	 * threadGetSelf() is not what LKL needs it to be (see nro/source/main.c). */
	free_cores(CUR_THREAD_HANDLE);
	know_thread(envGetMainThreadHandle(), "main");
	if (R_SUCCEEDED(threadCreate(&display_thread, display, NULL, NULL, 0x8000, 0x2C, -2))) {
		free_cores(display_thread.handle);
		know_thread(display_thread.handle, "display");
		keep_thread(&display_thread);
		threadStart(&display_thread);
	}
	/* These two at the guest's priority, the lowest: what they do every ten
	 * seconds (asking the kernel about every block of memory, writing the
	 * log to the card) took the processor from the guest's threads for as
	 * long, and a video being played stopped for a moment each time. */
	if (R_SUCCEEDED(threadCreate(&watchdog_thread, watchdog, NULL, NULL, 0x10000, GUEST_PRIO, -2))) {
		free_cores(watchdog_thread.handle);
		know_thread(watchdog_thread.handle, "watchdog");
		keep_thread(&watchdog_thread);
		threadStart(&watchdog_thread);
	}
	if (getenv("GX_PC_TRACE")) {
		static Thread pc_thread;

		if (R_SUCCEEDED(threadCreate(&pc_thread, pc_tracer, NULL, NULL, 0x10000, 0x2c, -2))) {
			know_thread(pc_thread.handle, "pc");
			keep_thread(&pc_thread);
			threadStart(&pc_thread);
			host_log("gx: where the guest's threads are, every 20 ms (GX_PC_TRACE)\n");
		}
	}
	if (getenv("GX_LOG_THREAD")) {
		static Thread log_net_thread;

		if (R_SUCCEEDED(threadCreate(&log_net_thread, log_thread, NULL, NULL, 0x10000, 0x2c, -2))) {
			log_threaded = 1;
			know_thread(log_net_thread.handle, "log");
			keep_thread(&log_net_thread);
			threadStart(&log_net_thread);
			host_log("gx: the network's log on a thread of its own (GX_LOG_THREAD)\n");
		}
	}
	if (R_SUCCEEDED(threadCreate(&probe_thread, kernel_probe, NULL, NULL, 0x10000, GUEST_PRIO, -2))) {
		free_cores(probe_thread.handle);
		know_thread(probe_thread.handle, "probe");
		keep_thread(&probe_thread);
		threadStart(&probe_thread);
	}
#ifdef __SWITCH2__
	{
		static Thread beacon_thread;

		/* Above the guest's threads, to be heard when they are busy. Only
		 * with GX_BEACON in the environment of gx: it is slow. */
		if (getenv("GX_BEACON") &&
		    R_SUCCEEDED(threadCreate(&beacon_thread, beacon, NULL, NULL, 0x10000, 0x2C, -2))) {
			free_cores(beacon_thread.handle);
			know_thread(beacon_thread.handle, "beacon");
			keep_thread(&beacon_thread);
			threadStart(&beacon_thread);
		}
	}
#endif
	if (profiling) {
		static Thread profiler_thread;

		/* Above the guest, to catch it where it is. */
		if (R_SUCCEEDED(threadCreate(&profiler_thread, profiler, NULL, NULL, 0x10000, 0x2C, -2))) {
			free_cores(profiler_thread.handle);
			know_thread(profiler_thread.handle, "profiler");
			keep_thread(&profiler_thread);
			threadStart(&profiler_thread);
		}
	}
	if (start_thread(run, NULL, MAIN_STACK))
		printf("gx: cannot start\n");

	while (appletMainLoop()) {
		padUpdate(&pad);
		if (wayland && !stay_720p)
			tv_screen();
		/* With a window, + opens the overlay and Quit is in it. */
		if (!wayland && (padGetButtonsDown(&pad) & HidNpadButton_Plus))
			break;
		if (__atomic_load_n(&quit_wanted, __ATOMIC_SEQ_CST))
			break;
		if (crashed) {
			svcSleepThread(1000000000ULL);   /* what the others have to say */
			say_crashed();
			/* Straight out: the way below asks the browser to close
			 * and waits on locks the dead thread may hold. The log
			 * was written when it died. */
			leave();
		}
#ifdef __SWITCH2__
		/* The browser ended by itself (its window's cross, a profile it
		 * could not load): out, to the HOME menu. Waiting for + left a
		 * black screen, with nothing drawn to say so. */
		if (finished)
			break;
#endif
		svcSleepThread(16666666ULL);
	}
	/* Kernel and guest threads cannot be stopped one by one; ending the
	 * process is the only clean way out (back to the HOME menu). */
	/* A browser first: asked to close, it writes what it was keeping in
	 * memory (cookies among it) and ends by itself. */
	if (wayland) {
		wl_close();
		for (int i = 0; i < 1000 && !finished && !wl_closed(); i++)
			svcSleepThread(10000000ULL);
		svcSleepThread(300000000ULL);
	}
	leaving = 1;
	for (int i = 0; i < 500 && profile_mounted && !left; i++)
		svcSleepThread(10000000ULL);   /* five seconds at most: the kernel may be stuck */
#ifdef __SWITCH2__
	/* Back to the Homebrew loader (hbmenu, or the launcher), as any
	 * homebrew: everything of ours ended and given back first. If it
	 * cannot be, the process ends as before (the HOME menu). */
	int to_loader = 0;

	if (!crashed) {
		to_loader = !loader_exit();
		host_log("gx: leaving: %s\n", !to_loader ? "not everything given back: the HOME menu" :
			 to_launcher ? "back to the launcher" : "back to hbmenu");
	}
#endif
	for (int i = 0; i < 100 && !mutexTryLock(&print_lock); i++)
		svcSleepThread(10000000ULL);   /* not for ever: its holder may be stuck */
	if (log_file)
		fclose(log_file);
	if (profile_image.file && mutexTryLock(&profile_image.lock)) {
		fflush(profile_image.file);
		fsync(fileno(profile_image.file));
		fclose(profile_image.file);
	}
#ifdef __SWITCH2__
	if (to_loader)
		loader_return(to_launcher);
#endif
	/* Back to the launcher: the program started again, as its title does
	 * it (no --browser, no launch.txt: the launcher). Only a title can; from
	 * the album, Quit. Not on the Switch 2, where the title is the game the
	 * Homebrew loader was started from (kaiHEN): the game would start. */
#ifdef __SWITCH2__
	to_launcher = 0;
#endif
	if (to_launcher && (appletGetAppletType() == AppletType_Application ||
			    appletGetAppletType() == AppletType_SystemApplication) &&
	    R_SUCCEEDED(appletRestartProgram(NULL, 0)))
		svcSleepThread(5000000000ULL);   /* the system ends this process meanwhile */
	leave();
	return 0;
}
