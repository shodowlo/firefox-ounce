/*
 * gsys.c - what a guest syscall becomes.
 *
 * Memory, threads, futexes and process exit are handled here, because LKL has
 * no MMU, no user processes and is built without futexes. Everything else
 * (files, pipes, sockets, time) goes to the kernel through lkl_syscall().
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include "gx.h"

#define CLONE_VM 0x100
#define CLONE_VFORK 0x4000
#define CLONE_THREAD 0x10000
#define CLONE_SETTLS 0x80000
#define CLONE_PARENT_SETTID 0x100000
#define CLONE_CHILD_CLEARTID 0x200000
#define CLONE_CHILD_SETTID 0x1000000

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_REQUEUE 3
#define FUTEX_CMP_REQUEUE 4
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_CLOCK_REALTIME 256

struct gx_tp_slot gx_tp_tab[GX_MAX_THREADS] = {
	[0 ... GX_MAX_THREADS - 1] = { ~0UL, NULL },
};
struct gx_thread *gx_main_thread;
int gx_trace;
/* A process to follow syscall by syscall for a while: the one other than the
 * first that reserved the code region of SpiderMonkey (1 to 2 GB), whose
 * pages then ended the console without a word (-xs keeps every line). */
static int focus_pid, focus_left;

/* The first process is the program gx was started with: pid 100, its parent
 * "1". The others are made by vfork (do_vfork()). */
struct gx_proc gx_procs[GX_MAX_PROCS] = {
	[0] = { .used = 1, .pid = 100, .ppid = 1, .threads = 1, .exec_done = 1 },
};
struct gx_stack_slot gx_stack_tab[GX_MAX_PROCS];

/* LKL, with gx's change (gx/lkl/kernel/syscalls.c). */
void *lkl_host_task(void);
void lkl_inherit_files(void *task);
void *lkl_task_detach(void);
void lkl_task_attach(void *task);

static int cpus = 1;

/* Programs size their thread pools on this. The kernel has one processor of
 * its own, so what it shows in /sys is covered with what we want read there;
 * the threads are the host's to schedule either way. */
void gx_set_cpus(int count)
{
	static const char dir[] = "/sys/devices/system/cpu";
	static const char *const files[] = { "online", "possible", "present" };
	char path[64], range[16];
	int len = 0;

	if (count < 1 || count > 64 || lkl_sys_mount("tmpfs", (char *)dir, "tmpfs", 0, NULL))
		return;
	cpus = count;
	range[len++] = '0';
	if (count > 1) {
		range[len++] = '-';
		if (count > 10)
			range[len++] = '0' + (count - 1) / 10;
		range[len++] = '0' + (count - 1) % 10;
	}
	range[len++] = '\n';
	for (int i = 0; i < 3; i++) {
		int fd;

		strcpy(path, dir);
		strcat(path, "/");
		strcat(path, files[i]);
		fd = lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT, 0444);
		if (fd >= 0) {
			lkl_sys_write(fd, range, len);
			lkl_sys_close(fd);
		}
	}
	for (int i = 0; i < count; i++) {
		int at;

		strcpy(path, dir);
		strcat(path, "/cpu");
		at = strlen(path);
		if (i >= 10)
			path[at++] = '0' + i / 10;
		path[at++] = '0' + i % 10;
		path[at] = 0;
		lkl_sys_mkdir(path, 0555);
	}
}

static struct gx_thread threads[GX_MAX_THREADS];
static int thread_used[GX_MAX_THREADS];
static int next_tid = 101;
static int live_threads = 1;
static struct host_lock *big_lock;

static void lock(void)
{
	if (!big_lock) {
		/* Still single-threaded the first time: clone() takes it first. */
		big_lock = host_lock_new();
	}
	host_lock_acquire(big_lock);
}

static void unlock(void) { host_lock_release(big_lock); }

/* ---------- futexes ---------- */

struct waiter {
	uint32_t *addr;
	uint32_t bitset;
	int woken;
	struct host_cond *cond;
	struct waiter *next;
	/* A hibernating thread's (on the heap, then): it, and when it is to
	 * be told its wait timed out (-1: never). */
	struct gx_thread *sleeper;
	int64_t deadline;
	struct gx_thread *owner;   /* whose wait it is, hibernating or not */
};
static struct waiter *waiters;

/*
 * Hibernation. Every guest thread is a thread of the host, and Horizon gives
 * a process 96 of them: the kernel's, gx's and a browser's took 80, and with a
 * process for pages, one for storage, the 96 went (pthread_create failed, and
 * the page with it). Most of a browser's threads are workers of its thread
 * pools that wait in a futex for work that seldom comes. A thread that has
 * waited a while (HIBERNATE_AFTER) gives its host thread back: its state is
 * the frame the trampoline left on its stack (tramp.S), and a new host thread
 * starts from it when the futex is woken, or the wait times out (keeper()).
 * The guest cannot tell, but for the time a wake-up takes then.
 */
#define HIBERNATE_AFTER hibernate_after()
/* 2 s, or GX_HIBERNATE_AFTER seconds (a trial: fewer threads coming and going). */
static int64_t hibernate_after(void)
{
	static int64_t after;

	if (!after) {
		const char *env = getenv("GX_HIBERNATE_AFTER");

		after = env && atoi(env) > 0 ? (int64_t)atoi(env) * 1000000000LL : 2000000000LL;
	}
	return after;
}
int gx_hibernate;
static int hibernating;                 /* how many, under the big lock */
static struct host_cond *keeper_cond;
static int keeper_started;
static struct gx_thread *resume_retry[GX_MAX_THREADS];   /* could not start: keeper() tries again */
static int resume_retries;

static void do_exit_thread(struct gx_thread *t, int code);

/*
 * Before a host thread goes into the guest's code other than back from a
 * syscall (a thread starting, or one back from hibernation): it says it runs,
 * then waits while code is being mapped anew, as a syscall's end does. Those
 * that mapped code paused only the threads they knew to be running: one of
 * these went in meanwhile, ran a JIT's code that was away for that moment,
 * and the fault ended the whole program on the Switch 2 (any page, at any
 * time, with SpiderMonkey's baseline interpreter remapping its stubs).
 */
static void enter_gate(struct gx_thread *t)
{
	if (!t->host_id)
		t->host_id = host_thread_self();
	__sync_synchronize();
	__atomic_store_n(&t->nr, -1, __ATOMIC_SEQ_CST);
	__sync_synchronize();
	while (__atomic_load_n(&gx_code_gate, __ATOMIC_SEQ_CST))
		host_yield();
}

static void resume_main(void *arg)
{
	struct gx_thread *t = arg;

	/* Its task in the kernel, as it left it; or a new one, at its first
	 * syscall, with its process's files. */
	if (t->ktask)
		lkl_task_attach(t->ktask);
	else if (t->proc && t->proc != &gx_procs[0])
		lkl_inherit_files(t->proc->files);
	t->ktask = NULL;
	t->host_id = host_thread_self();
	if (t->prio_level && !gx_no_priorities)
		host_thread_priority(t->host_id, t->prio_level);
	if (t->proc && t->proc != &gx_procs[0] && t->proc->killed)
		do_exit_thread(t, 0);
	enter_gate(t);
	gx_enter_frame(t->resume_frame, t);
}

/* A hibernating thread goes on, its futex_wait() returning result. Under
 * the big lock: a host thread is started, or keeper() will. */
static void resume_locked(struct gx_thread *t, long result)
{
	t->resume_frame->result = result;
	t->hibernated = 0;
	hibernating--;
	if (host_thread_start(resume_main, t)) {
		resume_retry[resume_retries++] = t;
		host_cond_signal(keeper_cond);
	}
}

/* Wakes the hibernating threads whose wait timed out, and starts those that
 * could not be started before. */
static void keeper(void *arg)
{
	(void)arg;
	lock();
	for (;;) {
		int64_t now = host_now_ns(), next = -1;

		for (struct waiter **p = &waiters; *p;) {
			struct waiter *w = *p;

			if (w->sleeper && w->deadline >= 0 && w->deadline <= now) {
				*p = w->next;
				resume_locked(w->sleeper, -GX_ETIMEDOUT);
				free(w);
				continue;
			}
			if (w->sleeper && w->deadline >= 0 && (next < 0 || w->deadline < next))
				next = w->deadline;
			p = &w->next;
		}
		while (resume_retries) {
			struct gx_thread *t = resume_retry[resume_retries - 1];

			if (host_thread_start(resume_main, t))
				break;
			resume_retries--;
		}
		if (resume_retries)
			host_cond_wait(keeper_cond, big_lock, 5000000);
		else
			host_cond_wait(keeper_cond, big_lock, next < 0 ? -1 : next - now);
	}
}

/* Under the big lock, from futex_wait(): the thread gives its host thread
 * back, its waiter moved to the heap. Does not return. */
static void hibernate(struct gx_thread *self, struct gx_frame *f, struct waiter *w, int64_t deadline)
{
	struct waiter *h = malloc(sizeof(*h)), **p;

	if (!h)
		return;
	*h = *w;
	h->cond = NULL;
	h->sleeper = self;
	h->deadline = deadline;
	for (p = &waiters; *p; p = &(*p)->next) {
		if (*p == w) {
			*p = h;
			break;
		}
	}
	if (!keeper_cond)
		keeper_cond = host_cond_new();
	if (!keeper_started) {
		keeper_started = 1;
		if (host_thread_start(keeper, NULL))
			keeper_started = 0;
	}
	if (deadline >= 0)
		host_cond_signal(keeper_cond);
	self->resume_frame = f;
	self->hibernated = 1;
	self->host_id = 0;
	/* Its task stays, without a thread: the kernel was seen to stop for
	 * good when ten threads ended theirs at once. */
	self->ktask = lkl_task_detach();
	hibernating++;
	unlock();
	host_thread_exit();
}

/*
 * clock_gettime() without the kernel. Linux programs read the clock all the
 * time (Chromium, tens of thousands of times a second) because it costs them
 * nothing there: the kernel answers in the program's own memory, without a
 * syscall. Here every syscall is a real one and they all take turns on the
 * one processor the kernel has. The kernel's clocks are the host's clock plus
 * a constant, measured once per clock.
 */
#define CLOCKS 12

/* Also read by tramp.S (its fast clock_gettime). */
int64_t gx_clock_offset[CLOCKS];
#define clock_offset gx_clock_offset
int gx_clock_known[CLOCKS];
#define clock_known gx_clock_known

static long fast_clock_gettime(long id, struct lkl_timespec *ts)
{
	uint64_t ns;

	if (id == 3 /* CLOCK_THREAD_CPUTIME_ID */) {
		ns = host_thread_cpu_ns(host_thread_self());
	} else if (id == 0 || id == 1 || (id >= 4 && id <= 7) /* real, monotonic, coarse, boot */) {
		if (!__atomic_load_n(&clock_known[id], __ATOMIC_ACQUIRE)) {
			struct lkl_timespec kernel;
			long params[6] = { id, (long)&kernel };
			uint64_t before = host_now_ns();
			long ret = lkl_syscall(__lkl__NR_clock_gettime, params);

			if (ret)
				return ret;
			/* Against the middle of the time the question took. */
			clock_offset[id] = (int64_t)kernel.tv_sec * 1000000000LL + kernel.tv_nsec -
					   (int64_t)(before + (host_now_ns() - before) / 2);
			__atomic_store_n(&clock_known[id], 1, __ATOMIC_RELEASE);
		}
		ns = host_now_ns() + clock_offset[id];
	} else {
		return 1;   /* the kernel's to answer */
	}
	ts->tv_sec = ns / 1000000000ULL;
	ts->tv_nsec = ns % 1000000000ULL;
	return 0;
}

static int64_t timeout_ns(const struct lkl_timespec *ts, int absolute, int clock)
{
	int64_t ns;

	if (!ts)
		return -1;
	ns = (int64_t)ts->tv_sec * 1000000000LL + ts->tv_nsec;
	if (absolute) {
		/* The deadline is on the clock the guest reads. */
		struct lkl_timespec now;

		if (fast_clock_gettime(clock, &now) == 0)
			ns -= (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
	}
	return ns < 0 ? 0 : ns;
}

static long futex_wait(struct gx_thread *self, struct gx_frame *f, uint32_t *addr, uint32_t val, int64_t ns,
		       uint32_t bitset)
{
	struct waiter w = { addr, bitset, 0, NULL, NULL, NULL, -1, self }, **p;
	long ret = 0;
	int64_t start = host_now_ns();
	/* Hibernating is for threads of gx's own: the first one is the host's
	 * main thread, which cannot end. */
	int may_hibernate = gx_hibernate && f && self != gx_main_thread && !self->pinned &&
			    (ns < 0 || ns > 2 * HIBERNATE_AFTER);

	lock();
	if (__atomic_load_n(addr, __ATOMIC_SEQ_CST) != val) {
		unlock();
		return -GX_EAGAIN;
	}
	if (!self->cond)
		self->cond = host_cond_new();
	w.cond = self->cond;
	w.next = waiters;
	waiters = &w;
	while (!w.woken) {
		if (may_hibernate) {
			int64_t awake = host_now_ns() - start;

			if (awake >= HIBERNATE_AFTER) {
				hibernate(self, f, &w, ns < 0 ? -1 : start + ns);
				may_hibernate = 0;   /* it could not: no memory */
				continue;
			}
			/* Woken or not, on until it may hibernate. */
			host_cond_wait(w.cond, big_lock, HIBERNATE_AFTER - awake);
			continue;
		}
		if (host_cond_wait(w.cond, big_lock, ns)) {
			ret = w.woken ? 0 : -GX_ETIMEDOUT;
			break;
		}
	}
	for (p = &waiters; *p; p = &(*p)->next) {
		if (*p == &w) {
			*p = w.next;
			break;
		}
	}
	unlock();
	return ret;
}

/* Wakes up to n waiters on addr and moves up to n2 of the others to addr2. */
static long futex_wake(uint32_t *addr, int n, uint32_t bitset, uint32_t *addr2, int n2)
{
	long count = 0;

	lock();
	for (struct waiter **p = &waiters; *p;) {
		struct waiter *w = *p;

		if (w->addr != addr || w->woken || !(w->bitset & bitset)) {
			p = &w->next;
			continue;
		}
		if (count < n) {
			count++;
			if (w->sleeper) {
				/* Hibernating: it goes on, on a new host thread. */
				*p = w->next;
				resume_locked(w->sleeper, 0);
				free(w);
				continue;
			}
			w->woken = 1;
			host_cond_signal(w->cond);
		} else if (addr2 && n2 > 0) {
			w->addr = addr2;
			n2--;
			count++;
		}
		p = &w->next;
	}
	unlock();
	return count;
}

static long do_futex(struct gx_frame *f, struct gx_thread *self)
{
	uint32_t *addr = (uint32_t *)f->x[0];
	int op = (int)f->x[1], cmd = op & 0x7f;
	uint32_t val = (uint32_t)f->x[2];
	int clock = (op & FUTEX_CLOCK_REALTIME) ? 0 : 1;

	switch (cmd) {
	case FUTEX_WAIT:
		return futex_wait(self, f, addr, val, timeout_ns((void *)f->x[3], 0, clock), ~0u);
	case FUTEX_WAIT_BITSET:
		return futex_wait(self, f, addr, val, timeout_ns((void *)f->x[3], 1, clock),
				  (uint32_t)f->x[5]);
	case FUTEX_WAKE:
		return futex_wake(addr, (int)val, ~0u, NULL, 0);
	case FUTEX_WAKE_BITSET:
		return futex_wake(addr, (int)val, (uint32_t)f->x[5], NULL, 0);
	case FUTEX_CMP_REQUEUE:
		if (__atomic_load_n(addr, __ATOMIC_SEQ_CST) != (uint32_t)f->x[5])
			return -GX_EAGAIN;
		/* fall through */
	case FUTEX_REQUEUE:
		return futex_wake(addr, (int)val, ~0u, (uint32_t *)f->x[4], (int)f->x[3]);
	}
	return -GX_ENOSYS;
}

/* ---------- threads ---------- */

static void proc_end(struct gx_proc *proc, int status);
static void proc_finish(struct gx_proc *proc);

static void thread_main(void *arg)
{
	struct gx_thread *t = arg;

	/* A thread of another process than the first: its kernel task, made
	 * at its first syscall, is to have that process's files. */
	if (t->proc && t->proc != &gx_procs[0])
		lkl_inherit_files(t->proc->files);
	enter_gate(t);
	gx_enter_frame(t->start, t);
}

static long do_vfork(struct gx_frame *f, struct gx_thread *self, uint64_t child_stack);

static long do_clone(struct gx_frame *f, struct gx_thread *self)
{
	uint64_t flags = f->x[0], stack = f->x[1], tls = f->x[3];
	int *ptid = (int *)f->x[2], *ctid = (int *)f->x[4];
	struct gx_thread *t = NULL;
	struct gx_frame *child;
	int slot = -1;

	/* clone(CLONE_VM | CLONE_VFORK) is a vfork whose child has a stack of
	 * its own: glibc's posix_spawn (Firefox starts glxtest and vaapitest
	 * so). */
	if ((flags & CLONE_VM) && (flags & CLONE_VFORK) && !(flags & CLONE_THREAD))
		return do_vfork(f, self, stack);
	if (!(flags & CLONE_VM) || !(flags & CLONE_THREAD) || !stack) {
		host_log("gx: clone(%#lx) asks for a process, which is not supported\n",
			 (unsigned long)flags);
		return -GX_ENOSYS;
	}
	lock();
	for (int i = 0; i < GX_MAX_THREADS; i++) {
		if (!thread_used[i]) {
			thread_used[i] = 1;
			t = &threads[i];
			slot = i;
			break;
		}
	}
	if (!t) {
		unlock();
		return -GX_EAGAIN;
	}
	t->clear_tid = NULL;
	t->nr = -1;
	t->host_id = 0;
	t->pinned = 0;
	t->prio_level = 0;
	t->hibernated = 0;
	t->resume_frame = NULL;
	t->ktask = NULL;
	t->name[0] = 0;
	t->syscalls = t->reported_syscalls = t->reported_cpu_ns = 0;
	t->tid = next_tid++;
	t->proc = self->proc;
	t->proc->threads++;
	live_threads++;
	unlock();

	/* The child resumes after the same svc as its parent: its frame is a copy
	 * of the parent's, placed under the two words the exit veneer pops. */
	stack &= ~15UL;
	memcpy((void *)(stack - 16), (uint8_t *)f + GX_FRAME_SIZE, 16);
	child = (struct gx_frame *)(stack - 16 - GX_FRAME_SIZE);
	memcpy(child, f, GX_FRAME_SIZE);
	child->result = 0;
	if (flags & CLONE_SETTLS)
		child->gtp = tls;
	t->start = child;
	if (flags & CLONE_PARENT_SETTID)
		*ptid = t->tid;
	if (flags & CLONE_CHILD_SETTID)
		*ctid = t->tid;
	if (flags & CLONE_CHILD_CLEARTID)
		t->clear_tid = ctid;
	gx_tp_tab[slot].thread = t;
	__atomic_store_n(&gx_tp_tab[slot].guest_tp, child->gtp, __ATOMIC_SEQ_CST);

	if (host_thread_start(thread_main, t)) {
		lock();
		gx_tp_tab[slot].guest_tp = ~0UL;
		thread_used[slot] = 0;
		live_threads--;
		t->proc->threads--;
		unlock();
		return -GX_EAGAIN;
	}
	return t->tid;
}

static void do_exit_thread(struct gx_thread *t, int code)
{
	int *clear_tid = t->clear_tid;
	int last;

	/* Out of the table first, then the joiner is told. Once told, the
	 * guest may give this thread's stack and TLS block to a new thread,
	 * which then has the same TLS pointer: tramp.S knows a thread by it,
	 * and found this one, still in the table, for the new thread's
	 * syscalls, which ran on this thread's host stack while it was still
	 * using it (seen as a crash in a lock, with its stack gone to zeroes,
	 * when a decoder made and ended threads by the dozen). */
	struct gx_proc *proc = t->proc ? t->proc : &gx_procs[0];

	lock();
	live_threads--;
	last = --proc->threads == 0;
	if (last && proc != &gx_procs[0])
		proc->finishing = 1;
	if (t != gx_main_thread) {
		int slot = t - threads;

		gx_tp_tab[slot].guest_tp = ~0UL;
		thread_used[slot] = 0;
	}
	if (proc->main == t && proc != &gx_procs[0]) {
		struct gx_stack_slot *s = &gx_stack_tab[proc - gx_procs];

		s->thread = NULL;
		s->lo = s->hi = 0;
	}
	unlock();
	if (clear_tid && !proc->killed) {
		*clear_tid = 0;
		futex_wake((uint32_t *)clear_tid, 1, ~0u, NULL, 0);
	}
	if (last && proc == &gx_procs[0])
		host_exit(code);
	if (last) {
		/* Its files close, then it is said to have ended (its parent
		 * may be waiting for either), then its memory goes. */
		lkl_sys_close_range(0, ~0U, 0);
		proc_end(proc, (code & 0xff) << 8);
		proc_finish(proc);
	}
	host_thread_exit();
}

/* ---------- processes ---------- */

/* GX_PROC_TRACE (or -t): what processes do, step by step. */
static int proc_trace = -1;
#define PTRACE(...) do { \
	if (proc_trace < 0) proc_trace = gx_trace || getenv("GX_PROC_TRACE"); \
	if (proc_trace) { host_log("gx: "); host_log(__VA_ARGS__); host_log("\n"); } \
} while (0)

static struct gx_proc *proc_of(int pid)
{
	for (int i = 0; i < GX_MAX_PROCS; i++)
		if (gx_procs[i].used && gx_procs[i].pid == pid)
			return &gx_procs[i];
	return NULL;
}

void gx_proc_started(struct gx_thread *main, uint64_t stack_lo, uint64_t stack_hi)
{
	struct gx_proc *proc = main->proc ? main->proc : &gx_procs[0];
	int slot = proc - gx_procs;

	proc->main = main;
	gx_stack_tab[slot].lo = stack_lo;
	gx_stack_tab[slot].hi = stack_hi;
	__atomic_store_n(&gx_stack_tab[slot].thread, main, __ATOMIC_SEQ_CST);
}

/*
 * A process ends (all its threads have, or it called exit_group, or it was
 * killed): its parent's wait() sees status, and a parent still waiting in
 * vfork goes on. Its threads that are elsewhere end at their next syscall
 * (killed); those asleep in the kernel stay there, a host thread each, until
 * gx ends. Its memory stays the arena's (it is not known whose it was).
 */
/* What is left of a process when its last thread has gone: its files close
 * (the end of a pipe its parent reads, which then sees it end; the kernel
 * would when the thread's task goes, which it did not always do in time), and
 * its memory is given back. On a thread that has the process's files. */
static void *first_files;   /* the first process's files in the kernel (gx_do_syscall()) */
void *lkl_task_files(void);

static void proc_finish(struct gx_proc *proc)
{
	/* Never the first process's: a thread whose task has them would
	 * close every file of the browser. */
	lkl_sys_getpid();   /* the task is there from the first syscall on */
	if (first_files && lkl_task_files() == first_files)
		host_log("gx: the last thread of process %d has the first process's files: not closed\n", proc->pid);
	else
		lkl_sys_close_range(0, ~0U, 0);
	gmem_release_owner(proc - gx_procs);
	proc->finishing = 0;
}

static void finish_main(void *arg)
{
	struct gx_proc *proc = arg;

	lkl_inherit_files(proc->files);
	proc_finish(proc);
	host_thread_exit();
}

static void proc_end(struct gx_proc *proc, int status)
{
	int was_dead, finish = 0;

	lock();
	was_dead = proc->dead;
	if (!was_dead) {
		proc->dead = 1;
		proc->status = status;
		proc->killed = 1;
		proc->exec_done = 1;
		/* Its main thread is still known by its stack until it has
		 * gone (do_exit_thread()): taken for the first process's, it
		 * ran on that thread's host stack. */
		/* Its threads end: at their next syscall, or as the one they
		 * are in returns (gx_do_syscall()). Those that wait in a futex
		 * are woken for that; those that hibernate there are no more. */
		for (struct waiter **p = &waiters; *p;) {
			struct waiter *w = *p;
			struct gx_thread *t = w->sleeper;

			if (t && t->proc == proc) {
				*p = w->next;
				free(w);
				t->hibernated = 0;
				t->ktask = NULL;   /* left as it is: see below */
				hibernating--;
				live_threads--;
				proc->threads--;
				gx_tp_tab[t - threads].guest_tp = ~0UL;
				thread_used[t - threads] = 0;
				if (proc->main == t) {
					struct gx_stack_slot *s = &gx_stack_tab[proc - gx_procs];

					s->thread = NULL;
					s->lo = s->hi = 0;
				}
				continue;
			}
			if (w->owner && w->owner->proc == proc && !w->woken) {
				w->woken = 1;
				host_cond_signal(w->cond);
			}
			p = &w->next;
		}
		/* None left (they all hibernated, and another process ended
		 * it): its files and memory go from a thread made for that. */
		if (!proc->threads && !proc->finishing)
			finish = proc->finishing = 1;
	}
	unlock();
	/* Their tasks are left as they are, without a thread, never to run
	 * again: ended (del_host_task(), here or on a thread of their own that
	 * goes), the kernel's processor went to a task whose host thread was no
	 * more, and everything waited for the kernel for good, as a data
	 * decoder ended (twice in three installs of an extension). A few KB
	 * each; their files are closed with the process's (proc_finish()). */
	if (!was_dead && proc->files) {
		/* And those that wait in the kernel. */
		long params[6] = { (long)proc->files };

		lkl_syscall(0x47580010 /* LKL_GX_INTERRUPT, lkl/kernel/syscalls.c */, params);
	}
	if (finish && host_thread_start(finish_main, proc))
		proc->finishing = 0;
	if (!was_dead)
		host_log("gx: process %d ended (%s %d), %d other threads of it still there\n", proc->pid,
			 (status & 0x7f) ? "signal" : "status",
			 (status & 0x7f) ? status & 0x7f : (status >> 8) & 0xff, proc->threads - 1);
}

/*
 * vfork, for fork() (the guest's is ours, guest/video.c): there is one address
 * space, and the child cannot have a copy of it. It runs, on a host thread of
 * its own, on its parent's stack, as a child of vfork does, while the parent
 * waits; what it writes there is put back when it has called execve (or
 * ended), from a copy made now. What it does in between is the little a
 * program does after fork() to start another (Chromium's LaunchProcess(): no
 * malloc, no locks): files, signals, then execve. Its files are a copy of its
 * parent's (unshare(CLONE_FILES) in the kernel).
 */
#define VFORK_BELOW (256UL << 10)   /* of the stack under the frame, the child's calls */
#define VFORK_ABOVE (256UL << 10)   /* and above it, the frames it returns to */

struct vfork_start {
	struct gx_thread *child;
	void *parent_files;
};

static void vfork_child_main(void *arg)
{
	struct vfork_start *s = arg;
	struct gx_thread *t = s->child;
	long ret;

	/* The first syscall of this host thread makes its kernel task, with the
	 * parent's files; then a copy of them of its own. */
	lkl_inherit_files(s->parent_files);
	ret = lkl_sys_unshare(0x400 /* CLONE_FILES */);
	if (ret)
		host_log("gx: process %d keeps its parent's files (%ld)\n", t->proc->pid, ret);
	t->proc->files = lkl_host_task();
	gx_enter_frame(t->start, t);
}

static long do_vfork(struct gx_frame *f, struct gx_thread *self, uint64_t child_stack)
{
	struct gx_proc *proc = NULL;
	struct gx_thread *t = NULL;
	struct vfork_start start;
	uint64_t lo, hi, swapped_tp = ~0UL;
	struct gx_thread **swapped = NULL, *was = NULL;
	uint8_t *copy;
	int slot = -1;

	/* A process is a copy of its program and more, 300 to 500 MB of a
	 * browser's: with less than a quarter of the memory left there is
	 * none for another, and the ones that are there would end with it.
	 * The program is told so, as when the system has no room. */
	/* Unless a process that is ending gives its back in a moment: a browser
	 * installing an extension starts a utility process as the last one ends
	 * (an unzipper, 430 MB, given back 150 ms after), and the install
	 * failed ("Could not unzip extension"). Three seconds at most. */
	if (host_memory_low()) {
		static struct host_cond *nap;
		static struct host_lock *nap_lock;

		if (!nap) {
			nap_lock = host_lock_new();
			nap = host_cond_new();
		}
		host_lock_acquire(nap_lock);
		for (int i = 0; i < 30 && host_memory_low(); i++)
			host_cond_wait(nap, nap_lock, 100000000LL);
		host_lock_release(nap_lock);
	}
	if (host_memory_low()) {
		host_log("gx: no memory for another process: fork refused\n");
		return -GX_ENOMEM;
	}
	/* What the child may write of the stack: as much as is there of it, and
	 * no more than the pages like the frame's (a stack's, not what is mapped
	 * next to it, which would be put back as it was). */
	{
		int state = gmem_page_state((uint64_t)f);

		lo = GX_PAGE_DOWN((uint64_t)f);
		hi = GX_PAGE_UP((uint64_t)f + GX_FRAME_SIZE);
		while (lo > GX_PAGE_DOWN((uint64_t)f) - VFORK_BELOW && gmem_page_state(lo - GX_PAGE) == state &&
		       gmem_accessible(lo - GX_PAGE, GX_PAGE, 1))
			lo -= GX_PAGE;
		while (hi < GX_PAGE_UP((uint64_t)f + GX_FRAME_SIZE) + VFORK_ABOVE &&
		       gmem_page_state(hi) == state && gmem_accessible(hi, GX_PAGE, 1))
			hi += GX_PAGE;
	}
	copy = malloc(hi - lo);
	if (!copy)
		return -GX_ENOMEM;
	memcpy(copy, (void *)lo, hi - lo);

	lock();
	/* Not the place of one that ended with threads of it still asleep in
	 * the kernel: they would wake up as the new one's. */
	for (int i = 1; i < GX_MAX_PROCS && !proc; i++)
		if (!gx_procs[i].used && !gx_procs[i].threads && !gx_procs[i].finishing)
			proc = &gx_procs[i];
	for (int i = 0; i < GX_MAX_THREADS && proc && !t; i++)
		if (!thread_used[i]) {
			thread_used[i] = 1;
			t = &threads[i];
			slot = i;
		}
	if (!proc || !t) {
		unlock();
		free(copy);
		host_log("gx: no room for another process\n");
		return -GX_EAGAIN;
	}
	memset(proc, 0, sizeof(*proc));
	memset(t, 0, sizeof(*t));
	proc->used = 1;
	proc->pid = t->tid = next_tid++;
	proc->ppid = self->proc->pid;
	proc->threads = 1;
	proc->main = t;
	t->proc = proc;
	t->nr = -1;
	strcpy(t->name, self->name);
	strcpy(proc->exe, self->proc->exe[0] ? self->proc->exe : gx_exe_path);
	live_threads++;
	/* The child's syscalls come with the parent's thread pointer, or from
	 * its stack: they are the child's until it lets the parent go. */
	for (int i = 0; i < GX_MAX_THREADS && !swapped; i++)
		if (gx_tp_tab[i].guest_tp == f->gtp && gx_tp_tab[i].thread == self) {
			swapped = &gx_tp_tab[i].thread;
			swapped_tp = f->gtp;
		}
	for (int i = 0; i < GX_MAX_PROCS && !swapped; i++)
		if (gx_stack_tab[i].thread == self)
			swapped = &gx_stack_tab[i].thread;
	if (swapped) {
		was = *swapped;
		__atomic_store_n(swapped, t, __ATOMIC_SEQ_CST);
	}
	unlock();
	(void)swapped_tp;
	if (!swapped)
		host_log("gx: vfork from a thread gx cannot tell apart (pid %d)\n", self->proc->pid);

	/* The child returns from the same svc with 0, on this stack; or, from
	 * clone(), on the stack it was given, with a copy of the frame placed
	 * as do_clone() places a thread's. */
	if (child_stack) {
		uint64_t sp = child_stack & ~15UL;
		struct gx_frame *c = (struct gx_frame *)(sp - 16 - GX_FRAME_SIZE);

		memcpy((void *)(sp - 16), (uint8_t *)f + GX_FRAME_SIZE, 16);
		memcpy(c, f, GX_FRAME_SIZE);
		c->result = 0;
		t->start = c;
		/* Its syscalls come with its parent's thread pointer, which is
		 * no one's in gx_tp_tab when the parent is a main thread: the
		 * child is told by this stack (until execve gives it another,
		 * gx_proc_started()). posix_spawn's is some tens of KB. */
		{
			struct gx_stack_slot *ss = &gx_stack_tab[proc - gx_procs];

			ss->lo = sp - (512UL << 10);
			ss->hi = sp;
			__atomic_store_n(&ss->thread, t, __ATOMIC_SEQ_CST);
		}
	} else {
		f->result = 0;
		t->start = f;
	}
	start.child = t;
	start.parent_files = lkl_host_task();
	PTRACE("vfork: process %d from %d, %lu KB of stack kept", proc->pid, self->proc->pid,
	       (unsigned long)((hi - lo) >> 10));
	if (host_thread_start(vfork_child_main, &start)) {
		lock();
		if (swapped)
			*swapped = was;
		thread_used[slot] = 0;
		proc->used = 0;
		live_threads--;
		unlock();
		free(copy);
		return -GX_EAGAIN;
	}
	/* Until the child has called execve or ended. */
	lock();
	if (!self->cond)
		self->cond = host_cond_new();
	while (!__atomic_load_n(&proc->exec_done, __ATOMIC_SEQ_CST))
		host_cond_wait(self->cond, big_lock, 20000000LL);
	if (swapped)
		__atomic_store_n(swapped, was, __ATOMIC_SEQ_CST);
	unlock();
	/* A child of clone() had a stack of its own: what it wrote on this one
	 * was meant for the parent (posix_spawn's error, when execve failed). */
	if (!child_stack)
		memcpy((void *)lo, copy, hi - lo);
	free(copy);
	PTRACE("vfork: %d goes on, child %d", self->proc->pid, proc->pid);
	return proc->pid;
}

/* The program of a process becomes another: only for the child of a vfork
 * (the first process cannot be replaced). */

/* ---------- WebAssembly's traps ---------- */

/*
 * SpiderMonkey ends a WebAssembly loop or call that must stop (an interrupt
 * the engine asked for: a worker's, every second or so; a stack check; a
 * real trap such as unreachable) on an undefined instruction, 0xd4a00000,
 * and its SIGILL handler sends the thread on to the engine's trap code. On
 * the Switch 2 no fault reaches gx: a worker running WebAssembly for more
 * than a second ended the whole browser without a word.
 *
 * So no such instruction is left to run. A process that reserves a
 * gigabyte or more for code (SpiderMonkey's 2 GB, anonymous, no access) gets
 * an island of 8 MB in front of it, of slots of 32 bytes that each enter
 * gx_svc_trampoline as a syscall veneer does, with their own number for
 * where to resume (bit 62 set: no address of gx is so). Code made executable
 * there (mprotect) has each 0xd4a00000 replaced by a branch to a slot of its
 * own (within the 128 MB a branch reaches: the engine fills its 2 GB from
 * the start). The slot taken, gx_do_trap() calls the guest's SIGILL handler
 * as Linux would, with the registers of the place in a ucontext, on the
 * thread's stack, and rt_sigreturn resumes where the handler said.
 */
#define TRAP_WORD 0xd4a00000u
#define ISLAND_SIZE (16UL << 20)
#define ISLAND_CHUNK 0x10000UL
/* Two instructions each: stp x16, x30, [sp, #-16]! and bl to the code at the
 * island's start, whose x30 then says which slot it was. A module of 9 MB
 * (Bitwarden's) has more traps than slots of 32 bytes could hold, and the
 * browser's own check then told it WebAssembly was not there. */
#define SLOT_SIZE 8
#define SLOTS_RESERVED 4   /* the common code, at the start of the first chunk */
#define SLOTS_PER_CHUNK (ISLAND_CHUNK / SLOT_SIZE)
#define ISLAND_CHUNKS (ISLAND_SIZE / ISLAND_CHUNK)
#define MAX_ISLANDS 64
#define TRAP_TAG (1UL << 62)

static long do_kill(struct gx_thread *self, long nr, int pid, int tid, int sig);
void gx_sig_enter(void);
void gx_sig_restorer(void);
void gx_sigreturn_stub(void);

struct island {
	int pid;
	uint64_t base;                 /* the slots */
	uint64_t lo, hi;               /* the reservation the guest has */
	unsigned chunks;               /* made, from base */
	unsigned next;                 /* next slot free */
	uint64_t *sites[ISLAND_CHUNKS];   /* by slot: where the trap was */
};
static struct island islands[MAX_ISLANDS];
static struct host_lock *island_lock;
static unsigned long traps_patched, traps_far, traps_taken;

static int proc_alive(int pid)
{
	for (int i = 0; i < GX_MAX_PROCS; i++)
		if (gx_procs[i].used && gx_procs[i].pid == pid && !gx_procs[i].dead)
			return 1;
	return 0;
}

static void island_add(int pid, uint64_t base, uint64_t lo, uint64_t hi)
{
	struct island *is = NULL;

	if (!island_lock)
		island_lock = host_lock_new();
	host_lock_acquire(island_lock);
	for (int i = 0; i < MAX_ISLANDS && !is; i++)
		if (!islands[i].base || !proc_alive(islands[i].pid))
			is = &islands[i];
	if (is) {
		for (unsigned c = 0; c < ISLAND_CHUNKS; c++)
			free(is->sites[c]);
		memset(is, 0, sizeof(*is));
		is->pid = pid;
		is->base = base;
		is->lo = lo;
		is->hi = hi;
		is->next = SLOTS_RESERVED;
	}
	host_lock_release(island_lock);
	host_log("gx: [%d] %lu MB for code at %#lx: traps go through %#lx%s\n", pid, (unsigned long)((hi - lo) >> 20),
		 (unsigned long)lo, (unsigned long)base, is ? "" : " (no room: not so)");
}

/* A slot of is for a trap at site, under island_lock; 0 when there is none. */
static uint64_t island_slot(struct island *is, uint64_t site)
{
	unsigned slot = is->next, c = slot / SLOTS_PER_CHUNK;
	uint64_t at;

	if (c >= ISLAND_CHUNKS)
		return 0;
	if (c >= is->chunks) {
		uint64_t chunk = is->base + c * ISLAND_CHUNK;
		uint32_t *w = (uint32_t *)chunk;

		is->sites[c] = calloc(SLOTS_PER_CHUNK, sizeof(uint64_t));
		if (!is->sites[c] || gmem_mmap(chunk, ISLAND_CHUNK, 3, 0x32, -1, 0) != (long)chunk)
			return 0;
		for (unsigned k = c ? 0 : SLOTS_RESERVED; k < SLOTS_PER_CHUNK; k++) {
			int64_t to = (int64_t)is->base - (int64_t)(chunk + k * SLOT_SIZE + 4);

			w[k * 2] = 0xa9bf7bf0;                                   /* stp x16, x30, [sp, #-16]! */
			w[k * 2 + 1] = 0x94000000u | (uint32_t)((to >> 2) & 0x3ffffff);   /* bl common */
		}
		if (!c) {
			/* common: x16 = the slot's end, tagged; x17 is a scratch
			 * register no code generated keeps anything in. */
			w[0] = 0xaa1e03f0;                                /* mov x16, x30 */
			w[1] = 0xb2420210;                                /* orr x16, x16, #1 << 62 */
			w[2] = 0x58000051;                                /* ldr x17, 1f */
			w[3] = 0xd61f0220;                                /* br x17 */
			*(uint64_t *)&w[4] = (uint64_t)gx_svc_trampoline; /* 1: */
		}
		if (gmem_mprotect(chunk, ISLAND_CHUNK, 5) < 0)
			return 0;
		is->chunks = c + 1;
	}
	at = is->base + (uint64_t)slot * SLOT_SIZE;
	is->sites[c][slot % SLOTS_PER_CHUNK] = site;
	is->next++;
	return at;
}

/* Code of a process about to be executable (mprotect): its traps go to
 * slots. Only where it is still writable, which is where it was written. */
static void patch_traps(struct gx_thread *self, uint64_t addr, uint64_t len)
{
	int pid = self->proc ? self->proc->pid : gx_procs[0].pid;
	struct island *is = NULL;

	if (!island_lock || len > (64UL << 20))
		return;
	for (int i = 0; i < MAX_ISLANDS && !is; i++)
		if (islands[i].base && islands[i].pid == pid && addr >= islands[i].lo && addr + len <= islands[i].hi)
			is = &islands[i];
	if (!is || !gmem_accessible(addr, len, 1))
		return;
	host_lock_acquire(island_lock);
	for (uint32_t *w = (uint32_t *)addr, *end = (uint32_t *)(addr + len); w < end; w++) {
		uint64_t slot;
		int64_t d;

		if (*w != TRAP_WORD)
			continue;
		d = (int64_t)(is->base + (uint64_t)is->next * SLOT_SIZE) - (int64_t)(uint64_t)w;
		if (d >= (1L << 27) || d < -(1L << 27)) {
			if (!traps_far++)
				host_log("gx: [%d] a trap at %#lx is too far from its slots\n", pid, (unsigned long)w);
			continue;
		}
		slot = island_slot(is, (uint64_t)w);
		if (!slot) {
			if (!traps_far++)
				host_log("gx: [%d] no slot left for a trap at %#lx\n", pid, (unsigned long)w);
			continue;
		}
		d = (int64_t)slot - (int64_t)(uint64_t)w;
		*w = 0x14000000u | (uint32_t)((d >> 2) & 0x3ffffff);   /* b slot */
		if (!traps_patched++)
			host_log("gx: [%d] WebAssembly traps go through gx (the first at %#lx)\n", pid,
				 (unsigned long)w);
	}
	host_lock_release(island_lock);
}

/* Linux's arm64 signal frame: siginfo (128), then the ucontext, whose
 * mcontext is at 176: fault address, x0-x30, sp, pc, pstate, and at 288 its
 * records (FP/SIMD, then a null one). */
#define SF_INFO 0
#define SF_UC 128
#define SF_MC (SF_UC + 176)
#define SF_FP (SF_MC + 288)
#define SF_SIZE (SF_MC + 288 + 4096)
#define SF_MAGIC_AT 120
#define SF_MAGIC 0x6778736967UL   /* "gisxg": a frame of gx_do_trap() */
#define FPSIMD_MAGIC 0x46508001u

static long do_sigreturn(struct gx_frame *f, struct gx_thread *self);

/* A slot taken (gx_do_syscall(): the frame's exit has TRAP_TAG). */
static long gx_do_trap(struct gx_frame *f)
{
	struct gx_thread *self = (struct gx_thread *)f->ctx;
	struct gx_proc *pr = self->proc ? self->proc : &gx_procs[0];
	uint64_t from = (f->exit & ~TRAP_TAG) - SLOT_SIZE;   /* the slot taken */
	uint64_t site = 0, *pushed = (uint64_t *)((uint64_t)f + GX_FRAME_SIZE);
	uint64_t sf, *mc;
	uint8_t *fp;

	self->nr = -1;
	for (int i = 0; i < MAX_ISLANDS && !site; i++)
		if (islands[i].base && from >= islands[i].base && from < islands[i].base + ISLAND_SIZE) {
			uint64_t slot = (from - islands[i].base) / SLOT_SIZE;

			if (islands[i].sites[slot / SLOTS_PER_CHUNK])
				site = islands[i].sites[slot / SLOTS_PER_CHUNK][slot % SLOTS_PER_CHUNK];
		}
	if (!site || pr->sigact[4][0] <= 1) {
		host_log("gx: [%d %d %s] a WebAssembly trap at %#lx and no SIGILL handler: the process ends\n",
			 pr->pid, self->tid, self->name, (unsigned long)site);
		return do_kill(self, 129, 0, 0, 4);
	}
	if (traps_taken++ < 20)
		host_log("gx: [%d %d %s] WebAssembly trap at %#lx (%lu so far)\n", pr->pid, self->tid, self->name,
			 (unsigned long)site, traps_taken);

	sf = ((uint64_t)f - SF_SIZE) & ~15UL;
	memset((void *)sf, 0, SF_SIZE);
	*(int32_t *)(sf + SF_INFO + 0) = 4;            /* si_signo: SIGILL */
	*(int32_t *)(sf + SF_INFO + 8) = 1;            /* si_code: ILL_ILLOPC */
	*(uint64_t *)(sf + SF_INFO + 16) = site;       /* si_addr */
	*(uint64_t *)(sf + SF_MAGIC_AT) = SF_MAGIC;
	mc = (uint64_t *)(sf + SF_MC);
	mc[0] = site;                                  /* fault_address */
	for (int i = 0; i < 16; i++)
		mc[1 + i] = f->x[i];
	mc[1 + 16] = pushed[0];
	mc[1 + 17] = 0;                                /* scratch: see the island */
	mc[1 + 18] = f->x18;
	mc[1 + 19] = f->x19;
	mc[1 + 20] = f->x20;
	mc[1 + 21] = f->x21;
	for (int i = 0; i < 8; i++)
		mc[1 + 22 + i] = f->x22_29[i];
	mc[1 + 30] = pushed[1];                        /* as it was: the slot pushed it */
	mc[32] = (uint64_t)f + GX_FRAME_SIZE + 16;     /* sp */
	mc[33] = site;                                 /* pc */
	mc[34] = f->nzcv & 0xf0000000UL;               /* pstate */
	fp = (uint8_t *)(sf + SF_FP);
	*(uint32_t *)(fp + 0) = FPSIMD_MAGIC;
	*(uint32_t *)(fp + 4) = 528;
	*(uint32_t *)(fp + 8) = (uint32_t)f->fpsr;
	*(uint32_t *)(fp + 12) = (uint32_t)f->fpcr;
	memcpy(fp + 16, f->q, sizeof(f->q));

	f->x[1] = sf + SF_INFO;
	f->x[2] = sf + SF_UC;
	f->x[3] = sf;
	f->x[4] = (uint64_t)gx_sig_restorer;
	f->x[5] = pr->sigact[4][0];
	f->exit = (uint64_t)gx_sig_enter;
	return 4;
}

/* rt_sigreturn, from gx_sig_restorer: the frame of gx_do_trap() is just
 * above this syscall's (16 bytes of the pushed x16/x17 between). */
static long do_sigreturn(struct gx_frame *f, struct gx_thread *self)
{
	uint64_t sf = (uint64_t)f + GX_FRAME_SIZE + 16, *mc = (uint64_t *)(sf + SF_MC);
	uint64_t *top = (uint64_t *)((uint64_t)f + GX_FRAME_SIZE);
	uint8_t *fp = (uint8_t *)(sf + SF_FP);

	if (*(uint64_t *)(sf + SF_MAGIC_AT) != SF_MAGIC) {
		host_log("gx: [%d] rt_sigreturn without a frame of gx\n", self->proc ? self->proc->pid : 0);
		return do_kill(self, 129, 0, 0, 11);
	}
	*(uint64_t *)(sf + SF_MAGIC_AT) = 0;
	for (int i = 0; i < 16; i++)
		f->x[i] = mc[1 + i];
	f->x18 = mc[1 + 18];
	f->x19 = mc[1 + 19];
	f->x20 = mc[1 + 20];
	f->x21 = mc[1 + 21];
	for (int i = 0; i < 8; i++)
		f->x22_29[i] = mc[1 + 22 + i];
	f->x30 = mc[1 + 30];
	f->nzcv = mc[34] & 0xf0000000UL;
	if (*(uint32_t *)fp == FPSIMD_MAGIC) {
		f->fpsr = *(uint32_t *)(fp + 8);
		f->fpcr = *(uint32_t *)(fp + 12);
		memcpy(f->q, fp + 16, sizeof(f->q));
	}
	top[0] = mc[33];   /* pc */
	top[1] = mc[32];   /* sp */
	f->exit = (uint64_t)gx_sigreturn_stub;
	return (long)mc[1];
}


static long do_execve(struct gx_frame *f, struct gx_thread *self)
{
	struct gx_proc *proc = self->proc;
	const char *path = (const char *)f->x[0];
	char **argv = (char **)f->x[1], **envp = (char **)f->x[2];
	static char *args[256], *envs[256];   /* under exec_lock */
	static struct host_lock *exec_lock;
	char exe[256];
	int argc = 0, envc = 0, fd;

	if (!proc || proc == &gx_procs[0] || proc->exec_done)
		return -GX_ENOSYS;
	if (!path || strlen(path) >= sizeof(exe))
		return -GX_ENOENT;
	/* The kernel's /proc/self/exe is nothing (it has no programs): the
	 * program of this process, its parent's until now (do_vfork()). */
	if (!strcmp(path, "/proc/self/exe") && proc->exe[0])
		path = proc->exe;
	fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
	if (fd < 0)
		return fd;
	lkl_sys_close(fd);
	/*
	 * Where code has a small window of its own (a stock kaiHEN), a process
	 * that would not fit in what is left of it is not started: one that
	 * found no room halfway through its libraries ended, and the whole
	 * browser with it seconds later (YouTube, with its extension process).
	 * Refused here, the browser goes on without it.
	 */
	{
		static long need = -1;
		long room = gmem_images_room(), this_need;
		int utility = 0, gmplugin = 0;

		if (need < 0) {
			const char *e = getenv("GX_EXEC_ROOM_MB");

			need = (e ? atol(e) : 520) << 20;
		}
		/* A utility process (Firefox's sound decoder) has no JIT and few
		 * libraries besides libxul: some 220 MB. Asked 520, it found no
		 * room with 490 MB left, and no video played. */
		for (int k = 0; argv && argv[k] && k < 255; k++)
			if (!strcmp(argv[k], "-sandboxingKind"))
				utility = 1;
			else if (!strcmp(argv[k], "gmplugin"))
				gmplugin = 1;   /* a media module's (EME): no JIT either */
		this_need = utility || gmplugin ? (300L << 20) : need;
		proc->maps_noted = gmplugin;
		gmem_maps_note(proc - gx_procs, gmplugin);
		if (gmplugin && getenv("GX_TRACE_GMP")) {   /* what a media module asks of the kernel (a trial) */
			focus_pid = proc->pid;
			focus_left = 60000;
		}
		if (room >= 0 && room < this_need) {
			/* Which: Firefox says it last (tab, rdd, utility...). */
			const char *what = "";
			int i = 0;

			while (argv && argv[i] && i < 255)
				i++;
			if (i > 1)
				what = argv[i - 1];
			host_log("gx: [%d] not started (%.16s): %ld MB left for code, %ld MB needed\n",
				 proc->pid, what, room >> 20, this_need >> 20);
			/* A utility process (Firefox's sound decoder, a page with a
			 * video) is not to end at once: its parent then took it for
			 * one that died before it was even launched, and Firefox
			 * stops itself there on purpose (MOZ_CRASH in
			 * UtilityProcessManager::OnProcessUnexpectedShutdown()),
			 * the whole program with it, without a word. Its parent goes
			 * on as after an exec; it waits, never answering, until it
			 * is killed. A tab's process ends: Firefox shows the tab as
			 * crashed and goes on. */
			for (i = 0; argv && argv[i] && i < 255; i++)
				if (!strcmp(argv[i], "-sandboxingKind"))
					break;
			if (argv && argv[i] && i < 255) {
				host_log("gx: [%d] waits, never started, until it is killed\n", proc->pid);
				lock();
				__atomic_store_n(&proc->exec_done, 1, __ATOMIC_SEQ_CST);
				for (int j = 0; j < GX_MAX_THREADS; j++)
					if (thread_used[j] && threads[j].cond && threads[j].proc &&
					    threads[j].proc->pid == proc->ppid)
						host_cond_signal(threads[j].cond);
				self->clear_tid = NULL;
				if (!self->cond)
					self->cond = host_cond_new();
				while (!__atomic_load_n(&proc->killed, __ATOMIC_SEQ_CST))
					host_cond_wait(self->cond, big_lock, 500000000LL);
				unlock();
				do_exit_thread(self, 128 + 9);
				return 0;
			}
			return -GX_ENOMEM;
		}
		if (room >= 0)
			host_log("gx: [%d] %ld MB left for code\n", proc->pid, room >> 20);
		host_system_resource_log("a process starts");
		/* A page's process (Firefox's last word: tab): the place of its
		 * JIT's code kept now, before others' libraries take it. */
		{
			int i = 0;

			while (argv && argv[i] && i < 255)
				i++;
			if (room >= 0 && i > 1 && !strcmp(argv[i - 1], "tab"))
				gmem_hold_jit();
		}
	}
	strcpy(exe, path);
	if (!exec_lock)
		exec_lock = host_lock_new();
	host_lock_acquire(exec_lock);
	/* Out of the parent's memory, which goes back to what it was. */
	for (; argv && argv[argc] && argc < 255; argc++)
		args[argc] = strdup(argv[argc]);
	args[argc] = NULL;
	/* Which of Firefox's utility processes this is. */
	for (int i = 0; i + 1 < argc; i++)
		if (!strcmp(args[i], "-sandboxingKind"))
			host_log("gx: [%d] a utility process of kind %s\n", proc->pid, args[i + 1]);
	/* GX_PARENT_ONLY=NAME,NAME...: variables for the first program alone,
	 * not for those it starts (Firefox's JIT_OPTION_disableJitBackend:
	 * without a JIT, the browser's own process ran an extension's start
	 * that died with one; its pages' processes keep theirs). */
	{
		const char *only = getenv("GX_PARENT_ONLY");

		for (int i = 0; envp && envp[i] && envc < 255; i++) {
			const char *eq = strchr(envp[i], '=');
			size_t len = eq ? (size_t)(eq - envp[i]) : strlen(envp[i]);
			int drop = 0;

			for (const char *o = only; o && *o && !drop;) {
				const char *end = strchr(o, ',');
				size_t olen = end ? (size_t)(end - o) : strlen(o);

				drop = olen == len && !strncmp(o, envp[i], len);
				o = end ? end + 1 : NULL;
			}
			if (!drop)
				envs[envc++] = strdup(envp[i]);
		}
	}
	envs[envc] = NULL;
	/* Files marked close-on-exec go. */
	for (int i = 0; i < 1024; i++) {
		long flags = lkl_sys_fcntl(i, 1 /* F_GETFD */, 0);

		if (flags >= 0 && (flags & 1 /* FD_CLOEXEC */))
			lkl_sys_close(i);
	}
	PTRACE("execve: %d runs %s", proc->pid, exe);
	/* The parent goes on: nothing of its stack is ours any more. */
	lock();
	__atomic_store_n(&proc->exec_done, 1, __ATOMIC_SEQ_CST);
	for (int i = 0; i < GX_MAX_THREADS; i++)
		if (thread_used[i] && threads[i].cond && threads[i].proc && threads[i].proc->pid == proc->ppid)
			host_cond_signal(threads[i].cond);
	unlock();
	self->clear_tid = NULL;
	{
		char **a = malloc((argc + 1) * sizeof(char *)), **e = malloc((envc + 1) * sizeof(char *));

		memcpy(a, args, (argc + 1) * sizeof(char *));
		memcpy(e, envs, (envc + 1) * sizeof(char *));
		host_lock_release(exec_lock);
		gx_exec_in(proc, self, exe, argc, a, e);
	}
	host_log("gx: process %d could not start %s\n", proc->pid, exe);
	proc_end(proc, 127 << 8);
	do_exit_thread(self, 127);
	return 0;
}

/* wait4 and waitid on the processes gx made; the kernel has none. */
static long do_wait(struct gx_thread *self, int pid, int options, int *wstatus, void *siginfo)
{
	for (;;) {
		struct gx_proc *found = NULL;
		int any = 0;

		lock();
		for (int i = 1; i < GX_MAX_PROCS; i++) {
			struct gx_proc *p = &gx_procs[i];

			if (!p->used || p->ppid != self->proc->pid || (pid > 0 && p->pid != pid))
				continue;
			any = 1;
			if (p->dead && !found)
				found = p;
		}
		if (found) {
			int got = found->pid, status = found->status;

			if (!(options & 0x01000000 /* WNOWAIT */))
				found->used = 0;
			unlock();
			PTRACE("wait: %d sees %d end (%#x)", self->proc->pid, got, status);
			if (wstatus)
				*wstatus = status;
			if (siginfo) {
				int *si = siginfo;

				memset(si, 0, 128);
				si[0] = 17;                                  /* SIGCHLD */
				si[2] = (status & 0x7f) ? 2 : 1;             /* CLD_KILLED, CLD_EXITED */
				si[4] = got;                                 /* si_pid */
				si[6] = (status & 0x7f) ? status & 0x7f : (status >> 8) & 0xff;
			}
			return siginfo ? 0 : got;
		}
		unlock();
		if (!any)
			return -10;   /* ECHILD */
		if (options & 1)  /* WNOHANG */
			return 0;
		if (self->proc->killed && self->proc != &gx_procs[0])
			return -4;   /* EINTR: its own process has ended */
		{
			struct lkl_timespec ts = { 0, 20000000 };

			lkl_sys_nanosleep((void *)&ts, NULL);
		}
	}
}

/* A signal for a process (kill) or a thread (tkill, tgkill): 0 asks whether it
 * is there; any other ends a process of gx's other than the first, which ends
 * all of gx as before. */
static long do_kill(struct gx_thread *self, long nr, int pid, int tid, int sig)
{
	struct gx_proc *proc = NULL;

	if (nr == 130) {   /* tkill(tid, sig) */
		for (int i = 0; i < GX_MAX_THREADS && !proc; i++)
			if (thread_used[i] && threads[i].tid == tid)
				proc = threads[i].proc;
		if (!proc && gx_main_thread && gx_main_thread->tid == tid)
			proc = &gx_procs[0];
	} else {
		proc = pid > 0 ? proc_of(pid) : self->proc;
	}
	if (!proc || proc->dead)
		return -3;   /* ESRCH */
	if (!sig)
		return 0;
	if (proc == &gx_procs[0]) {
		host_log("gx: the guest raised signal %d\n", sig);
		host_exit(128 + sig);
	}
	host_log("gx: signal %d for process %d\n", sig, proc->pid);
	proc_end(proc, sig & 0x7f);
	if (proc == self->proc)
		do_exit_thread(self, 128 + sig);
	return 0;
}

/*
 * A fault in the code of a process other than the first (a CHECK that failed,
 * which is a brk; a bad access): that process ends, as with the signal Linux
 * would send, and not all of them with it, which a renderer or a utility
 * process that stopped had done. From the exception entry, on the faulting
 * thread: its context (x0-x8, lr, sp, pc, as the kernel resumes it) goes to
 * gx_guest_fault_stub (tramp.S) on its own stack, which asks for kill(0, sig)
 * as the guest would. Returns 0 for a thread that is not such a one.
 */
void gx_guest_fault_stub(void);

int gx_guest_fault(uint64_t *context, unsigned kind)
{
	uint64_t me = host_thread_self();
	struct gx_thread *t = NULL;
	int sig = kind == 0x3c ? 5 /* SIGTRAP */ : kind == 0x20 || kind == 0x24 ? 11 /* SIGSEGV */ : 4 /* SIGILL */;
	uint64_t sp = context[10];

	for (int i = 0; i < GX_MAX_THREADS && !t; i++)
		if (thread_used[i] && threads[i].host_id == me)
			t = &threads[i];
	if (!t || !t->proc || t->proc == &gx_procs[0] || t->proc->dead || sp < 4096)
		return 0;
	host_log("gx: process %d, thread %d (%s): exception %#x at %#lx: it ends (signal %d)\n", t->proc->pid,
		 t->tid, t->name, kind, (unsigned long)context[11], sig);
	context[0] = (uint64_t)sig;
	context[10] = (sp - 1024) & ~15UL;   /* below what the code had there */
	context[11] = (uint64_t)gx_guest_fault_stub;
	return 1;
}

/* ---------- everything else ---------- */

static long translate_open_flags(long af)
{
	long lf = af & 03;

	if (af & 0100) lf |= 0100;        /* O_CREAT */
	if (af & 0200) lf |= 0200;        /* O_EXCL */
	if (af & 0400) lf |= 0400;        /* O_NOCTTY */
	if (af & 01000) lf |= 01000;      /* O_TRUNC */
	if (af & 02000) lf |= 02000;      /* O_APPEND */
	if (af & 04000) lf |= 04000;      /* O_NONBLOCK */
	if (af & 040000) lf |= 0200000;   /* O_DIRECTORY */
	if (af & 0100000) lf |= 0400000;  /* O_NOFOLLOW */
	if (af & 0200000) lf |= 040000;   /* O_DIRECT */
	if (af & 0400000) lf |= 0100000;  /* O_LARGEFILE */
	if (af & 02000000) lf |= 02000000; /* O_CLOEXEC */
	if (af & 010000000) lf |= 010000000; /* O_PATH */
	return lf;
}

struct gx_iovec { void *base; uint64_t len; };

/* Descriptors 1 and 2 are the console (they are /tmp/.stdio in the kernel,
 * a stand-in) unless a process made them something else: a child whose
 * output its parent reads through a pipe. */
static int is_console(int fd, struct gx_thread *self)
{
	static struct lkl_stat stdio;
	static int known;
	struct lkl_stat st;

	if (!self->proc || self->proc == &gx_procs[0])
		return 1;
	if (!known) {
		int sfd = lkl_sys_open("/tmp/.stdio", LKL_O_RDONLY, 0);

		known = sfd >= 0 && !lkl_sys_fstat(sfd, &stdio) ? 1 : -1;
		if (sfd >= 0)
			lkl_sys_close(sfd);
	}
	return known > 0 && !lkl_sys_fstat(fd, &st) && st.st_ino == stdio.st_ino && st.st_dev == stdio.st_dev;
}

static void hostcall_missing(void)
{
	host_log("gx: the guest called a host function that the host does not have\n");
	host_exit(127);
}

/* The guest's thread with that id; 0 is the caller. */
static struct gx_thread *thread_of(struct gx_thread *self, int tid)
{
	if (!tid || tid == self->tid)
		return self;
	for (int i = 0; i < GX_MAX_THREADS; i++)
		if (gx_tp_tab[i].guest_tp != ~0UL && gx_tp_tab[i].thread &&
		    gx_tp_tab[i].thread->tid == tid)
			return gx_tp_tab[i].thread;
	return NULL;
}

/* What a thread is asked to run at: a real-time policy (SCHED_FIFO 1,
 * SCHED_RR 2) or a nice value. */
static long set_thread_priority(struct gx_thread *self, int tid, int policy, int rt, int nice)
{
	struct gx_thread *t = thread_of(self, tid);
	static int said;

	int level = policy == 1 || policy == 2 ? 2 : nice < 0 ? 1 : 0;

	if (!t)
		return -3;   /* ESRCH */
	/* Except the renderer's main thread, which runs the pages' scripts: a
	 * browser in one process asks for it what it asks for display threads,
	 * and above the time-sliced priority it held a core for as long as a
	 * page's script ran, the video's threads waiting behind it. */
	if (!strncmp(t->name, "Chrome_InProcRe", 15))
		level = 0;
	if (level && said < 40 && __atomic_fetch_add(&said, 1, __ATOMIC_SEQ_CST) < 40)
		host_log("gx: thread %d (%s) asks for policy %d, priority %d, nice %d\n",
			 t->tid, t->name, policy, rt, nice);
	t->prio_level = level;   /* again when it starts on another host thread */
	if (gx_no_priorities)
		return 0;
	/* The caller's own handle when it is the caller: another thread's is
	 * only known once it has started. */
	if (t == self)
		host_thread_priority(host_thread_self(), level);
	else if (t->host_id)
		host_thread_priority(t->host_id, level);
	return 0;
}

int gx_no_priorities;

struct maps_file {
	int fd;
	long at;
};

static void maps_line(void *arg, const char *text, int len)
{
	struct maps_file *mf = arg;

	if (focus_left > 0 && (strstr(text, "widevine") || strstr(text, "[stack]") || mf->at == 0))
		host_log("maps: %.*s", len, text);
	if (lkl_sys_pwrite64(mf->fd, text, len, mf->at) == len)
		mf->at += len;
}

/* mprotect, apart (calls, ns): to read and execute, to read and write, to
 * other; and of the first, patch_traps()'s part; pages in all. */
static uint64_t mp_calls[3], mp_ns[3], mp_trap_ns, mp_pages[3];

static long dispatch(struct gx_frame *f, struct gx_thread *self)
{
	long nr = f->x[8];
	long params[6] = { f->x[0], f->x[1], f->x[2], f->x[3], f->x[4], f->x[5] };
	int fd = (int)f->x[0];
	char path_buf[256];   /* a path rewritten for the kernel (openat) */

	/* What this thread's last library left to read, before anything else
	 * than laying out its memory (gmem.c, pending). */
	if (gmem_pending && nr != 222 && nr != 226 && nr != 215)
		gmem_pending_flush(self);

	/* The kernel has no MMU to stop it at memory the guest cannot use, and
	 * programs do probe memory with these (Chromium reads into a page it
	 * made read-only). */
	switch (nr) {
	case 63: case 67: case 207:        /* read, pread64, recvfrom */
		if (!gmem_accessible(f->x[1], f->x[2], 1))
			return -GX_EFAULT;
		break;
	case 64: case 68: case 206:        /* write, pwrite64, sendto */
		if (!gmem_accessible(f->x[1], f->x[2], 0))
			return -GX_EFAULT;
		break;
	case 261:                          /* prlimit64: the old limit */
		if (f->x[3] && !gmem_accessible(f->x[3], 16, 1))
			return -GX_EFAULT;
		break;
	case 113: {                        /* clock_gettime */
		long ret;

		if (!gmem_accessible(f->x[1], 16, 1))
			return -GX_EFAULT;
		ret = fast_clock_gettime(f->x[0], (struct lkl_timespec *)f->x[1]);
		if (ret <= 0)
			return ret;
		break;
	}
	case 169: {                        /* gettimeofday: CLOCK_REALTIME, in microseconds */
		struct lkl_timespec ts;

		if (f->x[1]) {
			/* The kernel's time zone, which nothing here ever sets: UTC. */
			if (!gmem_accessible(f->x[1], 8, 1))
				return -GX_EFAULT;
			((int32_t *)f->x[1])[0] = 0;
			((int32_t *)f->x[1])[1] = 0;
		}
		if (f->x[0]) {
			if (!gmem_accessible(f->x[0], 16, 1))
				return -GX_EFAULT;
			if (fast_clock_gettime(0, &ts))
				break;
			((int64_t *)f->x[0])[0] = ts.tv_sec;
			((int64_t *)f->x[0])[1] = ts.tv_nsec / 1000;
		}
		return 0;
	}
	case 114: case 170:                /* clock_settime, settimeofday: the constants are no more */
		memset(clock_known, 0, sizeof(clock_known));
		break;
	}

	switch (nr) {
	case 222: {
		long ret;
		static int said;

		/* No empty reservation of more than 33 GB (anonymous, no access,
		 * not at a place of the caller's): V8 asks for its sandbox in
		 * halving sizes from 1.4 TB down to what it gets, and got 68 GB,
		 * two of the places of 32 GB at a multiple of 32 GB that the
		 * processes of a browser each want one or two of (PartitionAlloc's
		 * pools, Oilpan's cage): a fourth process found none and stopped.
		 * It does with 20 GB (all of the guest's memory is 1.9 GB).
		 * PartitionAlloc's pools, 32 GB, are the largest that must be had.
		 * (It goes below 20 GB itself when there is no such place left.) */
		if (f->x[1] > (33UL << 30) && (int)f->x[4] == -1 && !(f->x[2] & 7) && !(f->x[3] & 0x10))
			ret = -GX_ENOMEM;
		else {
			/* ld.so's, for a library, or the program's own: whom the
			 * call returns to (gmem.c, find_free_anonymous()). */
			const struct gx_proc *pr = self->proc ? self->proc : &gx_procs[0];

			if (pr->loader_hi)
				gmem_from_loader(f->x30 >= pr->loader_lo && f->x30 < pr->loader_hi);
			/* A JIT's place for code (SpiderMonkey's 2 GB, no access, no
			 * reserve): an island for its traps in front (patch_traps()). */
			if (((f->x[1] >= (1UL << 30) && f->x[1] <= (4UL << 30)) || f->x[1] == ((uint64_t)GX_FF_JIT_MB << 20)) &&
			    (int)f->x[4] == -1 && !(f->x[2] & 7) &&
			    !(f->x[3] & 0x10) && (f->x[3] & 0x4000) && !getenv("GX_NO_TRAP_ISLAND")) {
				gmem_for_jit(1);
				ret = gmem_mmap_by(f->x[0], f->x[1] + ISLAND_SIZE, (int)f->x[2], (int)f->x[3], -1, 0, self);
				gmem_for_jit(0);
				if (ret >= 0 || ret <= -4096) {
					island_add(pr->pid, (uint64_t)ret, (uint64_t)ret + ISLAND_SIZE,
						   (uint64_t)ret + ISLAND_SIZE + f->x[1]);
					ret += ISLAND_SIZE;
				}
			} else
				ret = gmem_mmap_by(f->x[0], f->x[1], (int)f->x[2], (int)f->x[3], (int)f->x[4], f->x[5], self);
			gmem_from_loader(-1);
		}

		{
			static int big;

			if (((ret < 0 && ret > -4096 && f->x[1] >= (1UL << 30)) ||
			     (f->x[1] >= (32UL << 20) && (f->x[2] & 3))) && big < 60 && ++big)
				host_log("gx: [%d %s] mmap of %lu MB (protection %d, flags %#x): %s, called from %#lx\n",
					 self->proc ? self->proc->pid : 0, self->name,
					 (unsigned long)(f->x[1] >> 20), (int)f->x[2], (int)f->x[3],
					 ret < 0 && ret > -4096 ? "refused" : "made", (unsigned long)f->x30);
		}
		/* A program that is refused memory seldom says so before it
		 * stops: the first few refusals are worth a line. (Not those of
		 * hundreds of gigabytes of addresses: a browser tries sizes.) */
		if (ret < 0 && ret > -4096 && ret != -19 && f->x[1] < (1UL << 30) && said < 12 && ++said)
			host_log("gx: mmap of %lu KB (protection %d, flags %#x, file %d) refused: %ld\n",
				 (unsigned long)(f->x[1] >> 10), (int)f->x[2], (int)f->x[3], (int)f->x[4], ret);
		/* And the places of 16 or 32 GB a process of a browser must have
		 * and is refused (PartitionAlloc's pools, Oilpan's cage): it stops
		 * then, "Out of memory". */
		if (ret < 0 && ret > -4096 && (f->x[1] == (16UL << 30) || f->x[1] == (32UL << 30))) {
			host_log("gx: [%d] refused %lu MB of addresses\n", self->proc ? self->proc->pid : 0,
				 (unsigned long)(f->x[1] >> 20));
#ifdef __SWITCH2__
			/* It stops there, by a brk ("Out of memory"), and on the
			 * Switch 2 a fault ends all of gx, the browser with it (a
			 * new tab's renderer did). A process other than the first
			 * ends here instead, as killed: the browser shows the tab
			 * as crashed and goes on. Not Firefox's: its 16 GB are
			 * a sandbox's (RLBox, wasm2c) for a library, and one for
			 * a sound (ogg) refused is that sound not heard, the
			 * page going on; a library that must have its sandbox
			 * stops by a fault, and that ends its process alone
			 * (gx_guest_fault()). A game in a page (Subway Surfers)
			 * decoding its sounds at once asked for an eighth
			 * where a Switch 1 game lends 63 GB, and its tab ended. */
			if (self->proc && self->proc != &gx_procs[0] && !gmem_firefox)
				return do_kill(self, 129, 0, 0, 9);
#endif
		}
		/* Which code asks for 8 GB or more of addresses: games lend
		 * processes with 127 GB of them (Switch 2 games) or 63 GB
		 * (Switch 1 games), where a tab's 16 GB were refused. */
		{
			static int huge;

			if (f->x[1] >= (8UL << 30) && huge < 40 && ++huge)
				host_log("gx: [%d %s] %lu GB of addresses (protection %d): %s, called from %#lx\n",
					 self->proc ? self->proc->pid : 0, self->name,
					 (unsigned long)(f->x[1] >> 30), (int)f->x[2],
					 ret < 0 && ret > -4096 ? "refused" : "made", (unsigned long)f->x30);
		}
		/* Who holds the places: each reservation of gigabytes. */
		if (gmem_keep_big_places && (ret >= 0 || ret <= -4096) && f->x[1] >= (1UL << 30) &&
		    (int)f->x[4] == -1) {
			static int big_said;

			if (big_said++ < 120)
				host_log("gx: [%d] %lu MB of addresses at %#lx\n", self->proc ? self->proc->pid : 0,
					 (unsigned long)(f->x[1] >> 20), (unsigned long)ret);
			if (self->proc && self->proc != &gx_procs[0] && f->x[1] <= (2UL << 30) &&
			    !focus_pid) {
				focus_pid = self->proc->pid;
				focus_left = 300;
			}
		}
		return ret;
	}
	case 215:
		if ((gmem_keep_big_places && f->x[1] >= (1UL << 30)) || f->x[1] >= (4UL << 30)) {
			static int unmap_said;

			if (unmap_said++ < 120)
				host_log("gx: [%d] %lu MB of addresses let go at %#lx\n",
					 self->proc ? self->proc->pid : 0, (unsigned long)(f->x[1] >> 20),
					 (unsigned long)f->x[0]);
		}
		return gmem_munmap(f->x[0], f->x[1]);
	case 283: {                        /* membarrier(cmd, flags, cpu_id) */
		/* Answered here, not by the kernel, whose processors are not
		 * the console's: see host_sync_cores(). */
		long cmd = (long)f->x[0];
		static int said;

		if (said++ < 40)
			host_log("gx: [%d %d %s] membarrier(%ld)\n", self->proc ? self->proc->pid : 0, self->tid,
				 self->name, cmd);
		if (cmd == 0)   /* QUERY: what is offered */
			return 1 | 2 | 4 | 8 | 16 | 32 | 64;
		if (cmd == 4 || cmd == 16 || cmd == 64 || cmd == 128 || cmd == 256)
			return 0;   /* the REGISTER_ ones */
		if (cmd == 1 || cmd == 2 || cmd == 8 || cmd == 32 || cmd == 512) {
			host_sync_cores();
			return 0;
		}
		return -GX_EINVAL;
	}
	case 226:
		/* GX_LOG_FLIPS: who makes code of what (a trial). */
		if ((f->x[2] & 4) && self->proc) {
			static int log_flips = -1;

			if (log_flips < 0)
				log_flips = getenv("GX_LOG_FLIPS") != NULL;
			if (log_flips)
				host_log("gx: [%d %s] mprotect %#lx+%#lx prot %d\n", self->proc->pid, self->name,
					 (unsigned long)f->x[0], (unsigned long)f->x[1], (int)f->x[2]);
		}
		{
			uint64_t t0 = host_now_ns();

			if (f->x[2] & 4)
				patch_traps(self, f->x[0], f->x[1]);
			__atomic_add_fetch(&mp_trap_ns, host_now_ns() - t0, __ATOMIC_RELAXED);
		}
		{
			/* Refused, and the large ones (a module of WebAssembly, its
			 * memory): what a page's "out of memory" was about. */
			uint64_t mp_t0 = host_now_ns();
			long ret = gmem_mprotect(f->x[0], f->x[1], (int)f->x[2]);
			int mp_k = (f->x[2] & 7) == 5 ? 0 : (f->x[2] & 7) == 3 ? 1 : 2;

			__atomic_add_fetch(&mp_calls[mp_k], 1, __ATOMIC_RELAXED);
			__atomic_add_fetch(&mp_ns[mp_k], host_now_ns() - mp_t0, __ATOMIC_RELAXED);
			__atomic_add_fetch(&mp_pages[mp_k], (f->x[1] + 4095) >> 12, __ATOMIC_RELAXED);
			static int said, large;

			if ((ret < 0 && said < 40 && ++said) ||
			    (ret >= 0 && f->x[1] >= (32UL << 20) && large < 60 && ++large))
				host_log("gx: [%d %s] mprotect of %lu KB (protection %d) %s: %ld\n",
					 self->proc ? self->proc->pid : 0, self->name,
					 (unsigned long)(f->x[1] >> 10), (int)f->x[2],
					 ret < 0 ? "refused" : "made", ret);
			return ret;
		}
	case 214:                          /* brk: the first process's alone */
		return self->proc && self->proc != &gx_procs[0] ? 0 : gmem_brk(f->x[0]);
	case 216: {                        /* mremap: glibc falls back to malloc+copy */
		static int said;

		if (f->x[2] >= (16UL << 20) && said < 40 && ++said)
			host_log("gx: [%d %s] mremap of %lu KB to %lu KB refused\n",
				 self->proc ? self->proc->pid : 0, self->name,
				 (unsigned long)(f->x[1] >> 10), (unsigned long)(f->x[2] >> 10));
		return -GX_ENOMEM;
	}
	case 233: return gmem_madvise(f->x[0], f->x[1], (int)f->x[2]);
	case 232: {                        /* mincore */
		/* The kernel has none without an MMU, and Chromium's memory
		 * reports said so a hundred times a minute: all of it is there. */
		uint64_t pages = (f->x[1] + GX_PAGE - 1) / GX_PAGE;

		if (!f->x[2] || gmem_page_state(f->x[2]) < 0)
			return -GX_EFAULT;
		memset((void *)f->x[2], 1, pages);
		return 0;
	}

	case GX_SYS_HOST_SYMBOL: {
		void *fn = host_symbol((const char *)f->x[0]);

		if (!fn && gx_trace)
			host_log("gx: no host function %s\n", (const char *)f->x[0]);
		return (long)fn;
	}
	case GX_SYS_HOSTCALL:
		return f->x[0] ? (long)hostcall_missing : (long)gx_hostcall;

	case 220: return do_clone(f, self);
	case 435: return -GX_ENOSYS;       /* clone3: glibc falls back to clone */
	case GX_SYS_VFORK: return do_vfork(f, self, 0);
	case 221: return do_execve(f, self);
	case 260:                          /* wait4(pid, status, options, rusage) */
		if (f->x[3])
			memset((void *)f->x[3], 0, 144);
		return do_wait(self, (int)f->x[0], (int)f->x[2], (int *)f->x[1], NULL);
	case 95:                           /* waitid(idtype, id, info, options) */
		return do_wait(self, f->x[0] == 1 /* P_PID */ ? (int)f->x[1] : -1, (int)f->x[3], NULL,
			       f->x[2] ? (void *)f->x[2] : (void *)-1);
	case 98:  return do_futex(f, self);
	case 93:  do_exit_thread(self, (int)f->x[0]); return 0;
	case 94:
		if (self->proc && self->proc != &gx_procs[0]) {
			/* A process of gx's ends, not gx. */
			proc_end(self->proc, ((int)f->x[0] & 0xff) << 8);
			do_exit_thread(self, (int)f->x[0]);
			return 0;
		}
		if (gx_trace) {
			gmem_report();
			gx_report_kernel_memory();
		}
		host_exit((int)f->x[0]);
		return 0;
	case 96:  self->clear_tid = (int *)f->x[0]; return self->tid;
	case 178: return self->tid;        /* gettid */
	case 172: return self->proc ? self->proc->pid : 100;   /* getpid */
	case 173: return self->proc ? self->proc->ppid : 1;    /* getppid */
	case 99:  return 0;                /* set_robust_list */
	case 293: return -GX_ENOSYS;       /* rseq */
	case 124: host_yield(); return 0;  /* sched_yield */
	/* The kernel does not know the guest's threads by the ids they have
	 * here: scheduling is the host's business. */
	case 118: case 122:                /* sched_setparam, _setaffinity */
		return 0;
	case 119:                          /* sched_setscheduler(tid, policy, param) */
		return set_thread_priority(self, (int)f->x[0], (int)f->x[1],
					   f->x[2] ? *(int *)f->x[2] : 0, 0);
	case 140:                          /* setpriority(which, who, nice) */
		if (f->x[0] != 0)          /* PRIO_PROCESS: a thread, here */
			return 0;
		return set_thread_priority(self, (int)f->x[1], 0, 0, (int)f->x[2]);
	case 274:                          /* sched_setattr(tid, attr, flags) */
		/* struct sched_attr: size, policy, flags, nice, priority */
		return set_thread_priority(self, (int)f->x[0], ((int *)f->x[1])[1],
					   ((int *)f->x[1])[5], ((int *)f->x[1])[4]);
	case 120: return 0;                /* sched_getscheduler: SCHED_OTHER */
	case 121:                          /* sched_getparam */
		*(int *)f->x[1] = 0;
		return 0;
	case 123:                          /* sched_getaffinity */
		if (f->x[1] < 8)
			return -GX_EINVAL;
		*(uint64_t *)f->x[2] = cpus >= 64 ? ~0UL : (1UL << cpus) - 1;
		return 8;

	case 134: {                        /* rt_sigaction */
		/* Kept (SIGILL's is used: gx_do_trap()); the old one given back,
		 * which a handler that chains to it wants. */
		struct gx_proc *pr = self->proc ? self->proc : &gx_procs[0];
		int sig = (int)f->x[0];

		if (sig < 1 || sig > 64)
			return -GX_EINVAL;
		if (f->x[2])
			memcpy((void *)f->x[2], pr->sigact[sig], sizeof(pr->sigact[sig]));
		if (f->x[1])
			memcpy(pr->sigact[sig], (const void *)f->x[1], sizeof(pr->sigact[sig]));
		return 0;
	}
	case 139:                          /* rt_sigreturn: from gx_sig_restorer */
		return do_sigreturn(f, self);
	case 135:                          /* rt_sigprocmask */
	case 132:                          /* sigaltstack */
		return 0;
	case 129:                          /* kill(pid, sig) */
		return do_kill(self, nr, (int)f->x[0], 0, (int)f->x[1]);
	case 130:                          /* tkill(tid, sig) */
		return do_kill(self, nr, 0, (int)f->x[0], (int)f->x[1]);
	case 131:                          /* tgkill(tgid, tid, sig) */
		return do_kill(self, nr, (int)f->x[0], (int)f->x[1], (int)f->x[2]);

	case 78:                           /* readlinkat */
		if (!strcmp((const char *)f->x[1], "/proc/self/exe")) {
			const char *exe = self->proc && self->proc->exe[0] ? self->proc->exe : gx_exe_path;
			size_t len = strlen(exe);

			if (len > f->x[3])
				len = f->x[3];
			memcpy((void *)f->x[2], exe, len);
			return len;
		}
		break;
	case 279: {                        /* memfd_create */
		/* The kernel has none without an MMU: an unlinked file of the
		 * memory filesystem is the same thing. */
		static int serial;
		char path[64] = "/dev/shm/gx-memfd-";
		int n = __atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST), at = strlen(path);
		long mfd;

		/* Programs test for memfd with bad flags. The flags are an
		 * unsigned int: what is above in the register is not theirs
		 * (Firefox's had a bit 32 set). */
		if ((uint32_t)f->x[1] & ~0x1fU)
			return -GX_EINVAL;
		for (int digit = 100000000; digit; digit /= 10)
			path[at++] = '0' + n / digit % 10;
		path[at] = 0;
		mfd = lkl_sys_open(path, LKL_O_RDWR | LKL_O_CREAT | LKL_O_EXCL |
				   ((f->x[1] & 1) ? LKL_O_CLOEXEC : 0), 0600);
		if (mfd >= 0)
			lkl_sys_unlink(path);
		return mfd;
	}
	case 46: {                         /* ftruncate */
		/* The memory filesystem of a kernel without an MMU wants one
		 * block of memory for a file that grows from nothing: it
		 * refuses large ones, and fills the others for nothing when
		 * the file is shared memory, which lives in gmem.c. Growing
		 * the file by a write of its last byte does neither. */
		struct lkl_stat st;
		long ret;

		if ((long)f->x[1] > 0 && !lkl_sys_fstat(fd, &st) && !st.st_size &&
		    (st.st_mode & LKL_S_IFMT) == LKL_S_IFREG && gmem_in_memory_fs(fd) &&
		    lkl_sys_pwrite64(fd, "", 1, f->x[1] - 1) == 1)
			return 0;
		ret = lkl_syscall(nr, params);

		if ((ret == -27 /* EFBIG */ || ret == -GX_ENOMEM) && (long)f->x[1] > 0 &&
		    lkl_sys_pwrite64(fd, "", 1, f->x[1] - 1) == 1)
			ret = 0;
		if (ret < 0) {
			static int said;

			if (said < 12 && ++said)
				host_log("gx: a file could not be made %lu KB long: %ld\n",
					 (unsigned long)(f->x[1] >> 10), ret);
		}
		return ret;
	}
	case 25:                           /* fcntl */
		if (f->x[1] == 1033 /* F_ADD_SEALS */ || f->x[1] == 1034 /* F_GET_SEALS */)
			return 0;              /* only memfd has seals */
		break;

	case 278:                          /* getrandom */
		/* From the host: the kernel has no source of entropy of its own
		 * and would make callers wait for some. */
		host_random((void *)f->x[0], f->x[1]);
		return f->x[1];

	case 261:                          /* prlimit64 */
		if (f->x[1] == 3 /* RLIMIT_STACK */ && !f->x[2] && f->x[3]) {
			uint64_t *lim = (uint64_t *)f->x[3];

			/* Also the default size of thread stacks, which have to be
			 * committed in full on a host that cannot do it lazily. */
			lim[0] = 2UL << 20;
			lim[1] = ~0UL;
			return 0;
		}
		break;

	case 64:                           /* write */
		if ((fd == 1 || fd == 2) && is_console(fd, self)) {
			host_console_write(fd, (void *)f->x[1], f->x[2]);
			return f->x[2];
		}
		break;
	case 66:                           /* writev */
		if ((fd == 1 || fd == 2) && is_console(fd, self)) {
			struct gx_iovec *iov = (struct gx_iovec *)f->x[1];
			long total = 0;

			for (int i = 0; i < (int)f->x[2]; i++) {
				host_console_write(fd, iov[i].base, iov[i].len);
				total += iov[i].len;
			}
			return total;
		}
		break;
	case 80:                           /* fstat */
		if (fd >= 0 && fd <= 2) {
			memset((void *)f->x[1], 0, 128);
			*(uint32_t *)(f->x[1] + 16) = 0020000 | 0666; /* a tty */
			return 0;
		}
		break;
	case 79:                           /* newfstatat with AT_EMPTY_PATH */
		if (fd >= 0 && fd <= 2 && (f->x[3] & 0x1000)) {
			memset((void *)f->x[2], 0, 128);
			*(uint32_t *)(f->x[2] + 16) = 0020000 | 0666;
			return 0;
		}
		break;
	case 29:                           /* ioctl */
		if (fd >= 0 && fd <= 2)
			return f->x[1] == 0x5401 /* TCGETS */ ? -GX_ENOTTY : 0;
		break;
	case 57:                           /* close */
		if (fd >= 0 && fd <= 2)
			return 0;
		break;
	case 56: {                         /* openat */
		/* The files of a process other than the first are those of its
		 * thread's task: the kernel's /proc/self is the first's (every
		 * task is a thread of it), /proc/thread-self is the caller's. */
		const char *in = (const char *)f->x[1];

		params[2] = translate_open_flags(params[2]);
		/* The kernel's maps know nothing of gx's memory. What is read
		 * there is where the main thread's stack is (glibc's
		 * pthread_getattr_np, which Firefox asserts on): that line. */
		if (in && (!strcmp(in, "/proc/self/maps") || !strcmp(in, "/proc/thread-self/maps"))) {
			struct gx_stack_slot *ss = &gx_stack_tab[self->proc ? self->proc - gx_procs : 0];
			static int serial;
			char line[128], name[64];
			long mfd;
			int len;

			/* An unlinked file of the memory filesystem (see memfd_create). */
			snprintf(name, sizeof(name), "/dev/shm/gx-maps-%d",
				 __atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST));
			mfd = lkl_sys_open(name, LKL_O_RDWR | LKL_O_CREAT | LKL_O_EXCL | LKL_O_CLOEXEC, 0600);
			if (mfd < 0)
				return mfd;
			lkl_sys_unlink(name);
			/* A media module's process: all of them, as they are (it
			 * reads there where its own code is). */
			if (self->proc && self->proc->maps_noted) {
				struct maps_file mf = { (int)mfd, 0 };

				gmem_maps(self->proc - gx_procs, ss->lo, ss->hi, maps_line, &mf);
				return mfd;
			}
			len = snprintf(line, sizeof(line),
				       "%lx-%lx rw-p 00000000 00:00 0                          [stack]\n",
				       (unsigned long)ss->lo, (unsigned long)ss->hi);
			lkl_sys_pwrite64(mfd, line, len, 0);
			return mfd;
		}
		if (self->proc && self->proc != &gx_procs[0] && in && !strncmp(in, "/proc/self/fd", 13) &&
		    strlen(in) < sizeof(path_buf) - 8) {
			snprintf(path_buf, sizeof(path_buf), "/proc/thread-self%s", in + 10);
			params[1] = (long)path_buf;
		}
		break;
	}
	}
	return lkl_syscall(nr, params);
}

static uint64_t syscall_count;

static uint64_t reported_at;

/* One line per thread that did something since the last report: how much of
 * a processor it used, how many syscalls it made, and where it is now. */
static void report_thread(struct gx_thread *t, uint64_t elapsed)
{
	uint64_t cpu = t->host_id ? host_thread_cpu_ns(t->host_id) : 0;
	uint64_t used = cpu - t->reported_cpu_ns, calls = t->syscalls - t->reported_syscalls;
	long nr = t->nr;

	t->reported_cpu_ns = cpu;
	t->reported_syscalls = t->syscalls;
	if (elapsed && used * 100 / elapsed < 1 && !calls)
		return;
	host_log("  [%d] %-15s %3lu%% of a processor, %6lu syscalls, now in ", t->tid,
		 t->name[0] ? t->name : "-", elapsed ? (unsigned long)(used * 100 / elapsed) : 0,
		 (unsigned long)calls);
	if (nr < 0)
		host_log("its own code\n");
	else
		host_log("syscall %ld(%#lx, %#lx, %#lx)\n", nr, (unsigned long)t->args[0],
			 (unsigned long)t->args[1], (unsigned long)t->args[2]);
}

void gx_report_kernel_memory(void)
{
	static const char *const wanted[] = { "MemTotal", "MemFree", "Cached", "Unevictable", "Slab" };
	char text[2048], line[160] = "gx: kernel memory:";
	long free_kb = 0, cached_kb = 0;
	int fd = lkl_sys_open("/proc/meminfo", LKL_O_RDONLY, 0);
	long n = fd < 0 ? -1 : lkl_sys_read(fd, text, sizeof(text) - 1);

	if (fd >= 0)
		lkl_sys_close(fd);
	if (n <= 0)
		return;
	text[n] = 0;
	for (unsigned i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
		const char *at = text;
		size_t len = strlen(wanted[i]);

		/* The line that starts with the name: "Cached:      1234 kB". */
		while (at && (strncmp(at, wanted[i], len) || at[len] != ':')) {
			at = strchr(at, '\n');
			if (at)
				at++;
		}
		if (at) {
			long kb = 0;

			for (at += len + 1; *at == ' '; at++)
				;
			for (; *at >= '0' && *at <= '9'; at++)
				kb = kb * 10 + *at - '0';
			if (i == 1)
				free_kb = kb;
			else if (i == 2)
				cached_kb = kb;
			if (strlen(line) < sizeof(line) - 40) {
				char *end = line + strlen(line);
				char digits[16];
				int d = 0;

				*end++ = ' ';
				strcpy(end, wanted[i]);
				end += len;
				*end++ = ' ';
				kb >>= 10;
				do
					digits[d++] = '0' + kb % 10;
				while (kb /= 10);
				while (d)
					*end++ = digits[--d];
				strcpy(end, " MB,");
			}
		}
	}
	line[strlen(line) - 1] = '\n';
	host_log("%s", line);
	/* The kernel keeps what it read of files in its memory, all of it it
	 * can: a root image is read once into the guest's own memory and that
	 * copy serves nothing, but it leaves the kernel's memory in crumbs, and
	 * what needs a piece of some size (shared memory, a socket's buffer)
	 * is then refused. It is told to let go when little is left. */
	if (free_kb < (160 << 10) && cached_kb > (128 << 10)) {
		static int said;
		int drop = lkl_sys_open("/proc/sys/vm/drop_caches", LKL_O_WRONLY, 0);

		if (drop >= 0) {
			lkl_sys_write(drop, "1\n", 2);
			lkl_sys_close(drop);
		} else if (!said++) {
			host_log("gx: the kernel cannot be told to drop what it cached (%d)\n", drop);
		}
	}
	/* And how many tasks it has, its own threads and the guest's: each of
	 * its own is a thread of the host, which may have few to give. The
	 * fourth word of /proc/loadavg is "running/all". */
	fd = lkl_sys_open("/proc/loadavg", LKL_O_RDONLY, 0);
	n = fd < 0 ? -1 : lkl_sys_read(fd, text, sizeof(text) - 1);
	if (fd >= 0)
		lkl_sys_close(fd);
	if (n > 0) {
		const char *slash;

		text[n] = 0;
		slash = strchr(text, '/');
		if (slash)
			host_log("gx: kernel tasks: %ld\n", strtol(slash + 1, NULL, 10));
	}
	/* Once: their names. */
	static int named;
	int dir = named++ ? -1 : lkl_sys_open("/proc", LKL_O_RDONLY | LKL_O_DIRECTORY, 0);

	if (dir >= 0) {
		char ents[4096], line[1536] = "";
		long got;

		while ((got = lkl_sys_getdents64(dir, (void *)ents, sizeof(ents))) > 0) {
			for (long at = 0; at < got;) {
				struct lkl_linux_dirent64 *e = (void *)(ents + at);
				char path[64], comm[32];
				int c;

				at += e->d_reclen;
				if (e->d_name[0] < '1' || e->d_name[0] > '9')
					continue;
				snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
				c = lkl_sys_open(path, LKL_O_RDONLY, 0);
				n = c < 0 ? -1 : lkl_sys_read(c, comm, sizeof(comm) - 1);
				if (c >= 0)
					lkl_sys_close(c);
				if (n <= 0)
					continue;
				comm[n - (comm[n - 1] == '\n')] = 0;
				snprintf(line + strlen(line), sizeof(line) - strlen(line), " %s", comm);
			}
		}
		lkl_sys_close(dir);
		host_log("gx: kernel tasks are%s\n", line);
	}
}

/* Whether a thread has been in the same syscall on memory (mmap, munmap,
 * mprotect, madvise) since this was last asked: those do not wait, so it is
 * stuck. For the host, which then says where every thread is. */
int gx_memory_stuck(void)
{
	static uint64_t seen[GX_MAX_THREADS + 1];
	int stuck = 0;

	for (int i = 0; i <= GX_MAX_THREADS; i++) {
		struct gx_thread *t = i < GX_MAX_THREADS ? (thread_used[i] ? &threads[i] : NULL) : gx_main_thread;
		long nr = t ? t->nr : -1;

		if (t && (nr == 222 || nr == 215 || nr == 226 || nr == 233)) {
			if (seen[i] == t->syscalls + 1)
				stuck = 1;
			seen[i] = t->syscalls + 1;
		} else {
			seen[i] = 0;
		}
	}
	return stuck;
}

void gx_report_threads(void)
{
	uint64_t now = host_now_ns(), elapsed = reported_at ? now - reported_at : 0;

	reported_at = now;
	host_log("gx: %lu syscalls so far, %d threads (%d of them hibernating); the busy ones:\n",
		 (unsigned long)__atomic_load_n(&syscall_count, __ATOMIC_RELAXED), live_threads, hibernating);
	if (gx_main_thread)
		report_thread(gx_main_thread, elapsed);
	for (int i = 0; i < GX_MAX_THREADS; i++)
		if (thread_used[i])
			report_thread(&threads[i], elapsed);
	/* When next to nothing happens with several processes there: every
	 * thread, where it is and whether it hibernates (the first times). */
	{
		static uint64_t last_count;
		static int said;
		uint64_t count = __atomic_load_n(&syscall_count, __ATOMIC_RELAXED);

		if ((gx_hibernate && live_threads > 20 && count - last_count < 300 && said < 2 && ++said) ||
		    getenv("GX_WATCH_ALL")) {
			host_log("gx: little is happening; all the threads:\n");
			for (int i = -1; i < GX_MAX_THREADS; i++) {
				struct gx_thread *t = i < 0 ? gx_main_thread : thread_used[i] ? &threads[i] : NULL;

				if (t)
					host_log("  [%d:%d] %-15s %s%ld(%#lx, %#lx, %#lx)\n", t->proc ? t->proc->pid : 0,
						 t->tid, t->name, t->hibernated ? "hibernates in " : "", (long)t->nr,
						 (unsigned long)t->args[0], (unsigned long)t->args[1],
						 (unsigned long)t->args[2]);
			}
			lock();
			for (struct waiter *w = waiters; w; w = w->next)
				host_log("  waits on %p: thread %d%s, until %ld\n", (void *)w->addr,
					 w->owner ? w->owner->tid : 0, w->sleeper ? " (hibernating)" : "",
					 (long)(w->deadline < 0 ? -1 : (w->deadline - (int64_t)host_now_ns()) / 1000000));
			unlock();
		}
		last_count = count;
	}
}

/*
 * How long each kind of syscall takes, for the ones that should not wait: a
 * syscall here goes through the kernel's one processor, and what a browser
 * does between two pictures is mostly made of them. Those that wait for
 * something (futex, poll, epoll, nanosleep, reads of pipes and sockets) are
 * counted but say nothing about cost.
 */
#define SYSCALL_KINDS 300
static uint64_t kind_calls[SYSCALL_KINDS], kind_ns[SYSCALL_KINDS];
/* mmap, apart: of files, and of anonymous memory (calls, ns). */
static uint64_t mmap_file_calls, mmap_file_ns, mmap_anon_calls, mmap_anon_ns;
/* Of files, by size: < 64 KB, < 1 MB, < 8 MB, larger (calls, ns). */
static uint64_t mmap_size_calls[4], mmap_size_ns[4];

void gx_report_syscall_cost(void)
{
	static uint64_t last_calls[SYSCALL_KINDS], last_ns[SYSCALL_KINDS];
	static uint64_t calls[SYSCALL_KINDS], ns[SYSCALL_KINDS];
	char line[400];
	int len;

	for (int k = 0; k < SYSCALL_KINDS; k++) {
		uint64_t c = kind_calls[k], t = kind_ns[k];

		calls[k] = c - last_calls[k];
		ns[k] = t - last_ns[k];
		last_calls[k] = c;
		last_ns[k] = t;
	}
	len = snprintf(line, sizeof(line), "gx: syscall time in 10 s (number: calls, ms):");
	for (int n = 0; n < 8; n++) {
		int best = -1;

		for (int k = 0; k < SYSCALL_KINDS; k++) {
			/* futex, epoll_pwait, ppoll, pselect, nanosleep, clock_nanosleep,
			 * read, recvfrom, recvmsg, sched_yield: they wait. */
			if (k == 98 || k == 22 || k == 73 || k == 72 || k == 101 || k == 115 ||
			    k == 63 || k == 207 || k == 212 || k == 124)
				continue;
			if (ns[k] >= 1000000 && (best < 0 || ns[k] > ns[best]))
				best = k;
		}
		if (best < 0)
			break;
		len += snprintf(line + len, sizeof(line) - len, " %d: %lu, %lu;", best,
				(unsigned long)calls[best], (unsigned long)(ns[best] / 1000000));
		ns[best] = 0;
		if (len >= (int)sizeof(line) - 40)
			break;
	}
	host_log("%s\n", line);
	{
		static uint64_t fc, fn, ac, an;

		host_log("gx: mmap in 10 s: of files %lu calls, %lu ms; anonymous %lu calls, %lu ms\n",
			 (unsigned long)(mmap_file_calls - fc), (unsigned long)((mmap_file_ns - fn) / 1000000),
			 (unsigned long)(mmap_anon_calls - ac), (unsigned long)((mmap_anon_ns - an) / 1000000));
		fc = mmap_file_calls; fn = mmap_file_ns; ac = mmap_anon_calls; an = mmap_anon_ns;
		{
			static uint64_t sc[4], sn[4];

			host_log("gx:   by size: <64K %lu, %lu ms; <1M %lu, %lu ms; <8M %lu, %lu ms; more %lu, %lu ms\n",
				 (unsigned long)(mmap_size_calls[0] - sc[0]), (unsigned long)((mmap_size_ns[0] - sn[0]) / 1000000),
				 (unsigned long)(mmap_size_calls[1] - sc[1]), (unsigned long)((mmap_size_ns[1] - sn[1]) / 1000000),
				 (unsigned long)(mmap_size_calls[2] - sc[2]), (unsigned long)((mmap_size_ns[2] - sn[2]) / 1000000),
				 (unsigned long)(mmap_size_calls[3] - sc[3]), (unsigned long)((mmap_size_ns[3] - sn[3]) / 1000000));
			for (int i = 0; i < 4; i++) {
				sc[i] = mmap_size_calls[i];
				sn[i] = mmap_size_ns[i];
			}
		}
		host_data_commit_report();
		host_jit_report();
		host_hostcall_report();
		{
			static uint64_t c[3], n[3], pg[3], tr;

			host_log("gx: mprotect in 10 s: to rx %lu calls %lu pages %lu ms (traps %lu ms); to rw %lu calls %lu pages %lu ms; other %lu calls %lu ms\n",
				 (unsigned long)(mp_calls[0] - c[0]), (unsigned long)(mp_pages[0] - pg[0]),
				 (unsigned long)((mp_ns[0] - n[0]) / 1000000), (unsigned long)((mp_trap_ns - tr) / 1000000),
				 (unsigned long)(mp_calls[1] - c[1]), (unsigned long)(mp_pages[1] - pg[1]),
				 (unsigned long)((mp_ns[1] - n[1]) / 1000000),
				 (unsigned long)(mp_calls[2] - c[2]), (unsigned long)((mp_ns[2] - n[2]) / 1000000));
			for (int i = 0; i < 3; i++) {
				c[i] = mp_calls[i];
				n[i] = mp_ns[i];
				pg[i] = mp_pages[i];
			}
			tr = mp_trap_ns;
		}
	}
	/* And the most frequent, waiting or not. */
	len = snprintf(line, sizeof(line), "gx: syscalls in 10 s (number: calls):");
	for (int n = 0; n < 12; n++) {
		int best = -1;

		for (int k = 0; k < SYSCALL_KINDS; k++)
			if (calls[k] >= 100 && (best < 0 || calls[k] > calls[best]))
				best = k;
		if (best < 0)
			break;
		len += snprintf(line + len, sizeof(line) - len, " %d: %lu;", best,
				(unsigned long)calls[best]);
		calls[best] = 0;
		if (len >= (int)sizeof(line) - 40)
			break;
	}
	host_log("%s\n", line);
}

/* Set while mappings of code are made anew (host_nx.c, code_pause()): the
 * threads running code are paused then, and one that comes back from a syscall
 * meanwhile waits here rather than run into a page that is away. */
volatile int gx_code_gate;

static long gx_do_syscall_real(struct gx_frame *f)
{
	struct gx_thread *self = (struct gx_thread *)f->ctx;
	long ret;

	if (focus_left > 0 && self->proc && self->proc->pid == focus_pid) {
		focus_left--;
		host_log("[%d] > sys %ld(%#lx, %#lx, %#lx, %#lx) lr %#lx\n", self->tid, (long)f->x[8],
			 (unsigned long)f->x[0], (unsigned long)f->x[1], (unsigned long)f->x[2],
			 (unsigned long)f->x[3], (unsigned long)f->x30);
	}
	if (focus_left > 0 && self->proc && self->proc->pid == focus_pid && f->x[8] == 56 && f->x[1])
		host_log("[%d]   opens %.200s\n", self->tid, (const char *)f->x[1]);
	for (int i = 0; i < 4; i++)
		self->args[i] = f->x[i];
	self->nr = f->x[8];
	self->syscalls++;
	if (!self->host_id)
		self->host_id = host_thread_self();
	/* The first process's files, which no other process's last thread
	 * may close (proc_finish()). */
	if (!first_files && (!self->proc || self->proc == &gx_procs[0]))
		first_files = lkl_task_files();
	if (self->host_id != host_thread_self()) {
		static int said;

		if (said < 20 && ++said)
			host_log("gx: syscall %ld of thread %d (process %d) on another host thread (sp %#lx)\n",
				 (long)f->x[8], self->tid, self->proc ? self->proc->pid : 0, (unsigned long)f->gtp);
	}
	/* A thread of a process that has ended goes too. */
	if (self->proc && self->proc->killed && self->proc != &gx_procs[0])
		do_exit_thread(self, 0);
	if (f->x[8] == 167 && f->x[0] == 15 /* prctl(PR_SET_NAME) */ && f->x[1]) {
		strncpy(self->name, (const char *)f->x[1], sizeof(self->name) - 1);
		self->name[sizeof(self->name) - 1] = 0;
	}
	/* prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, addr, len, name): how a program
	 * names its large reservations (Firefox's sandboxes of libraries). */
	if (f->x[8] == 167 && f->x[0] == 0x53564d41 && f->x[1] == 0 && f->x[3] >= (1UL << 30) && f->x[4]) {
		static int named;

		if (named < 60 && ++named)
			host_log("gx: [%d %s] %lu MB at %#lx named \"%.60s\"\n", self->proc ? self->proc->pid : 0,
				 self->name, (unsigned long)(f->x[3] >> 20), (unsigned long)f->x[2],
				 (const char *)f->x[4]);
	}
	__atomic_add_fetch(&syscall_count, 1, __ATOMIC_RELAXED);
	{
		uint64_t t0 = host_now_ns();
		unsigned nr = (unsigned)f->x[8];

		gmem_owner(self->proc ? (int)(self->proc - gx_procs) : 0);
		{
			/* GX_SERIAL_MM: the calls that lay out memory one at a
			 * time over all threads (a trial). */
			static int serial = -1;
			static struct host_lock *mm_lock;
			long n = f->x[8];
			int mm = serial > 0 && (n == 222 || n == 215 || n == 226 || n == 233 || n == 214);

			if (serial < 0) {
				mm_lock = host_lock_new();
				serial = getenv("GX_SERIAL_MM") && mm_lock;
				mm = serial && (n == 222 || n == 215 || n == 226 || n == 233 || n == 214);
			}
			if (mm)
				host_lock_acquire(mm_lock);
			ret = dispatch(f, self);
			if (mm)
				host_lock_release(mm_lock);
			/* GX_TRACE_MM: the calls that lay out memory, each, with who
			 * and what came of it (a trial: light enough to keep the
			 * timing that a full trace changed). */
			{
				static int trace_mm = -1;

				if (trace_mm < 0)
					trace_mm = getenv("GX_TRACE_MM") != NULL;
				if (trace_mm && (n == 222 || n == 215 || n == 226 || n == 233 || n == 216))
					host_log("mm [%d %d %s] %ld(%#lx, %#lx, %#lx, %#lx) = %#lx\n",
						 self->proc ? self->proc->pid : 0, self->tid, self->name, n,
						 (unsigned long)f->x[0], (unsigned long)f->x[1], (unsigned long)f->x[2],
						 (unsigned long)f->x[3], (unsigned long)ret);
			}
			/* Memory refused: a browser ends itself then, without a
			 * word on the Switch 2 (MOZ_CRASH says nothing in release). */
			if (ret == -GX_ENOMEM && (n == 222 || n == 226 || n == 214)) {
				static int said;

				if (said < 30 && ++said)
					host_log("gx: [%d %s] syscall %ld of %lu KB (prot %d, flags %#lx) refused: no memory\n",
						 self->proc ? self->proc->pid : 0, self->name, n,
						 (unsigned long)(f->x[1] >> 10), (int)f->x[2], (unsigned long)f->x[3]);
			}
		}
		/* Its process ended while it was in there (woken for that, if
		 * it waited: proc_end()): it does not go back to its code,
		 * which is going. */
		if (self->proc && self->proc->killed && self->proc != &gx_procs[0])
			do_exit_thread(self, 0);
		if (nr < SYSCALL_KINDS) {
			uint64_t took = host_now_ns() - t0;

			__atomic_add_fetch(&kind_calls[nr], 1, __ATOMIC_RELAXED);
			__atomic_add_fetch(&kind_ns[nr], took, __ATOMIC_RELAXED);
			if (nr == 222 && (f->x[3] & 0x20)) {
				__atomic_add_fetch(&mmap_anon_calls, 1, __ATOMIC_RELAXED);
				__atomic_add_fetch(&mmap_anon_ns, took, __ATOMIC_RELAXED);
			} else if (nr == 222) {
				int k = f->x[1] < (64UL << 10) ? 0 : f->x[1] < (1UL << 20) ? 1 : f->x[1] < (8UL << 20) ? 2 : 3;

				__atomic_add_fetch(&mmap_file_calls, 1, __ATOMIC_RELAXED);
				__atomic_add_fetch(&mmap_file_ns, took, __ATOMIC_RELAXED);
				__atomic_add_fetch(&mmap_size_calls[k], 1, __ATOMIC_RELAXED);
				__atomic_add_fetch(&mmap_size_ns[k], took, __ATOMIC_RELAXED);
			}
		}
	}
	self->nr = -1;
	__sync_synchronize();
	while (__atomic_load_n(&gx_code_gate, __ATOMIC_SEQ_CST))
		host_yield();

	if (focus_left > 0 && self->proc && self->proc->pid == focus_pid)
		host_log("[%d]   = %#lx\n", self->tid, (unsigned long)ret);
	if (gx_trace) {
		if (f->x[8] == 56 || f->x[8] == 48 || f->x[8] == 78)
			host_log("[%d] sys %ld(%ld, \"%s\", %#lx) = %ld\n", self->tid,
				 (long)f->x[8], (long)f->x[0], (char *)f->x[1],
				 (unsigned long)f->x[2], ret);
		else
			host_log("[%d] sys %ld(%#lx, %#lx, %#lx, %#lx, %#lx, %#lx) = %#lx\n",
				 self->tid, (long)f->x[8], (unsigned long)f->x[0],
				 (unsigned long)f->x[1], (unsigned long)f->x[2],
				 (unsigned long)f->x[3], (unsigned long)f->x[4],
				 (unsigned long)f->x[5], (unsigned long)ret);
	}
	return ret;
}

/* Every entry from the trampoline: a syscall, or a trap's slot (gx_do_trap()). */
long gx_do_syscall(struct gx_frame *f)
{
	if (f->exit & TRAP_TAG)
		return gx_do_trap(f);
	return gx_do_syscall_real(f);
}

/* Whether addr is in the place a JIT reserved for its code, or in the island
 * in front of it: a chunk of slots refused left a WebAssembly trap unpatched
 * (Bitwarden's), and the trap ended the whole browser. */
int gx_in_jit_area(uint64_t addr)
{
	for (int i = 0; i < MAX_ISLANDS; i++)
		if (islands[i].base && addr >= islands[i].base && addr < islands[i].hi)
			return 1;
	return 0;
}
