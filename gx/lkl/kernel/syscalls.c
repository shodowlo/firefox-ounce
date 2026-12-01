/*
 * LKL's arch/lkl/kernel/syscalls.c, with what gx's processes need (search for
 * "gx:"); gx/lkl/patch-kernel.sh puts it in place.
 */
#include <linux/stat.h>
#include <linux/irq.h>
#include <linux/sched.h>
#include <linux/interrupt.h>
#include <linux/jhash.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/net.h>
#include <linux/task_work.h>
#include <linux/syscalls.h>
#include <linux/kthread.h>
#include <linux/platform_device.h>
#include <linux/fdtable.h>
#include <linux/sched/task.h>
#include <linux/sched/signal.h>
#include <asm/host_ops.h>
#include <asm/syscalls.h>
#include <asm/syscalls_32.h>
#include <asm/cpu.h>
#include <asm/sched.h>

static asmlinkage long sys_virtio_mmio_device_add(long base, long size,
						  unsigned int irq);

static asmlinkage long sys_new_thread_group_leader(void);

typedef long (*syscall_handler_t)(long arg1, ...);

#undef __SYSCALL
#define __SYSCALL(nr, sym)[nr] = sym,

void *syscall_table[__NR_syscalls] = {
	[0 ... __NR_syscalls - 1] =  sys_ni_syscall,
#include <asm/unistd.h>

#if __BITS_PER_LONG == 32
#include <asm/unistd_32.h>
#endif
};

static long run_syscall(long no, long *params)
{
	long ret;
	syscall_handler_t handler = (syscall_handler_t)syscall_table[no];

	if (no < 0 || no >= __NR_syscalls)
		return -ENOSYS;

	ret = handler(params[0], params[1], params[2], params[3], params[4],
		      params[5]);

	task_work_run();

	return ret;
}


#define CLONE_FLAGS (CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_THREAD |	\
		     CLONE_SIGHAND | SIGCHLD)

static int host_task_id;
static struct task_struct *host0;

static int new_host_task(struct task_struct **task, int new_tg_leader)
{
	pid_t pid;
	unsigned long flags = CLONE_FLAGS;

	switch_to_host_task(host0);

	if (new_tg_leader)
		flags &= ~CLONE_THREAD;

	pid = kernel_thread(host_task_stub, NULL, NULL, flags);
	if (pid < 0)
		return pid;

	rcu_read_lock();
	*task = find_task_by_pid_ns(pid, &init_pid_ns);
	rcu_read_unlock();

	host_task_id++;

	snprintf((*task)->comm, sizeof((*task)->comm), "host%d", host_task_id);

	return 0;
}
static void exit_task(void)
{
	do_exit(0);
}

/* gx: the task del_host_task() ends: until it is dead, __switch_to()
 * (threads.c, patch-kernel.sh) does not jump back here when it sleeps in
 * do_exit(); its host thread waits for it as for any other. Jumping back
 * then, the host thread went, and the task, woken, had the kernel's
 * processor and nothing to run it: everything waited for good. */
struct task_struct *lkl_gx_exiting;

static void del_host_task(void *arg)
{
	struct task_struct *task = (struct task_struct *)arg;
	struct thread_info *ti = task_thread_info(task);

	if (lkl_cpu_get() < 0)
		return;

	switch_to_host_task(task);
	lkl_gx_exiting = task;
	host_task_id--;
	set_ti_thread_flag(ti, TIF_SCHED_JB);
	lkl_ops->jmp_buf_set(&ti->sched_jb, exit_task);
	/* Dead: its task_struct may be another's from now on, which is not to
	 * be taken for this one. */
	lkl_gx_exiting = NULL;
}

/*
 * gx: tasks end one at a time. Several threads of a process that ended went
 * at once (a data decoder's), each ending its task (the key's destructor),
 * and the kernel's processor was left to a host thread that was no more:
 * everything waited for the kernel for good.
 */
static struct lkl_mutex *gx_del_lock;

static void gx_del_host_task(void *arg)
{
	if (gx_del_lock)
		lkl_ops->mutex_lock(gx_del_lock);
	del_host_task(arg);
	if (gx_del_lock)
		lkl_ops->mutex_unlock(gx_del_lock);
}

static struct lkl_tls_key *task_key;

/*
 * gx: processes of the host's own (gx/gsys.c), each with its files. A host
 * thread's task is made at its first syscall, a thread of host0 sharing
 * host0's files; a thread of another process says first whose files it has
 * (lkl_inherit_files()), and its task gets those instead. A process's first
 * thread then unshares them (unshare(CLONE_FILES)), a copy of its parent's,
 * and keeps them for the threads to come (lkl_host_task(): the files, held,
 * not the task, which goes with its host thread while the process goes on).
 */
static struct lkl_tls_key *files_key;

void *lkl_host_task(void)
{
	struct task_struct *task = lkl_ops->tls_get ? lkl_ops->tls_get(task_key) : NULL;
	struct files_struct *files = task ? task->files : NULL;

	if (files)
		atomic_inc(&files->count);
	return files;
}

void lkl_inherit_files(void *files)
{
	if (files_key)
		lkl_ops->tls_set(files_key, files);
}

/*
 * gx: a task without its host thread, and back on another. A guest thread
 * that waits long gives its host thread back (gsys.c, hibernate()) and keeps
 * its task for the one it goes on with: a task is whatever host thread makes
 * a syscall with it (switch_to_host_task()). lkl_task_drop() ends a task that
 * no thread will take again.
 */
void *lkl_task_detach(void)
{
	struct task_struct *task = lkl_ops->tls_get ? lkl_ops->tls_get(task_key) : NULL;

	if (task)
		lkl_ops->tls_set(task_key, NULL);
	return task;
}

void lkl_task_attach(void *task)
{
	lkl_ops->tls_set(task_key, task);
}

void lkl_task_drop(void *task)
{
	if (task)
		del_host_task(task);
}

/* gx: the files of the calling host thread's task (NULL before its first
 * syscall), to tell whose they are. */
void *lkl_task_files(void)
{
	struct task_struct *task = lkl_ops->tls_get ? lkl_ops->tls_get(task_key) : NULL;

	return task ? READ_ONCE(task->files) : NULL;
}

/*
 * gx: every thread of the kernel is one of the host, which may have few to
 * give (Horizon: 96 for everything, and several browser processes want most
 * of them). Asked before the kernel starts: no rescuer threads for the work
 * queues that have one (kernel/workqueue.c, init_rescuer()), six threads that
 * wait for the host to refuse a new worker.
 */
int lkl_gx_lean;

void lkl_lean_threads(void)
{
	lkl_gx_lean = 1;
}

static void take_files(struct task_struct *task)
{
	struct files_struct *from = files_key ? lkl_ops->tls_get(files_key) : NULL, *old;

	if (!from)
		return;
	lkl_ops->tls_set(files_key, NULL);
	atomic_inc(&from->count);
	task_lock(task);
	old = task->files;
	task->files = from;
	task_unlock(task);
	if (old)
		put_files_struct(old);
}

/*
 * gx: a process of gx's has ended and threads of it are still in syscalls
 * that wait (a poll, a read): they are told to stop waiting, as a signal
 * would, and their syscalls return (-EINTR, or -ERESTARTSYS as nothing here
 * restarts them); gx ends them then. Nothing clears this: every wait of
 * theirs ends at once from now on. Not a syscall of Linux: lkl_syscall()
 * with this number, and the files of the process.
 */
#define LKL_GX_INTERRUPT 0x47580010

static long interrupt_files(struct files_struct *files)
{
	struct task_struct *p, *t;
	long n = 0;

	rcu_read_lock();
	for_each_process_thread(p, t) {
		if (t != current && t->files == files) {
			set_notify_signal(t);
			n++;
		}
	}
	rcu_read_unlock();
	return n;
}

/*
 * gx: the files of gx's own, which are the first process's (host0's): gmem.c
 * keeps a file of shared memory open for as long as it has a copy of it, and
 * uses it from whichever process's thread unmaps it last, while the guest's
 * descriptors are in its process's files. LKL_GX_TO_FIRST gives the file
 * of descriptor params[0] of the caller a descriptor in host0's files;
 * LKL_GX_IN_FIRST makes syscall params[0], with the six arguments at
 * params[1], on host0's files. (Closed from another process's thread, the
 * number was that process's: it closed the browser's epoll, its Wayland
 * connection, its main loop's pipe.)
 */
#define LKL_GX_TO_FIRST 0x47580011
#define LKL_GX_IN_FIRST 0x47580012

static struct files_struct *gx_files_swap(struct files_struct *to)
{
	struct files_struct *was;

	task_lock(current);
	was = current->files;
	current->files = to;
	task_unlock(current);
	return was;
}

static long gx_to_first(long fd)
{
	struct file *f = fget_raw(fd);
	struct files_struct *was;
	long nfd;

	if (!f)
		return -EBADF;
	was = gx_files_swap(host0->files);
	nfd = get_unused_fd_flags(O_CLOEXEC);
	if (nfd >= 0)
		fd_install(nfd, f);
	else
		fput(f);
	gx_files_swap(was);
	return nfd;
}

static long gx_in_first(long no, long *args)
{
	struct files_struct *was = gx_files_swap(host0->files);
	long ret = run_syscall(no, args);

	gx_files_swap(was);
	return ret;
}

long lkl_syscall(long no, long *params)
{
	struct task_struct *task = host0;
	long ret;

	ret = lkl_cpu_get();
	if (ret < 0)
		return ret;

	if (lkl_ops->tls_get) {
		task = lkl_ops->tls_get(task_key);
		if (!task) {
			ret = new_host_task(&task, no == __NR_new_thread_group_leader);
			if (ret)
				goto out;
			take_files(task);
			lkl_ops->tls_set(task_key, task);
		}
	}

	switch_to_host_task(task);
	if (no == LKL_GX_INTERRUPT)
		ret = interrupt_files((struct files_struct *)params[0]);
	else if (no == LKL_GX_TO_FIRST)
		ret = gx_to_first(params[0]);
	else if (no == LKL_GX_IN_FIRST)
		ret = gx_in_first(params[0], (long *)params[1]);
	else
		ret = run_syscall(no, params);

	if (no == __NR_reboot) {
		thread_sched_jb();
		return ret;
	}

out:
	lkl_cpu_put();

	return ret;
}

static struct task_struct *idle_host_task;

/* called from idle, don't failed, don't block */
void wakeup_idle_host_task(void)
{
	if (!need_resched() && idle_host_task)
		wake_up_process(idle_host_task);
}

static int idle_host_task_loop(void *unused)
{
	struct thread_info *ti = task_thread_info(current);

	snprintf(current->comm, sizeof(current->comm), "idle_host_task");
	set_thread_flag(TIF_HOST_THREAD);
	idle_host_task = current;

	for (;;) {
		lkl_cpu_put();
		lkl_ops->sem_down(ti->sched_sem);
		if (idle_host_task == NULL) {
			lkl_ops->thread_exit();
			return 0;
		}
		schedule_tail(ti->prev_sched);
	}
}

int syscalls_init(void)
{
	snprintf(current->comm, sizeof(current->comm), "host0");
	set_thread_flag(TIF_HOST_THREAD);
	host0 = current;

	// Reap zombie host tasks spawned as new thread group leaders via
	// new_thread_group_leader syscall (otherwise the dead task resources
	// such as `struct task_struct` won't be reclaimed by kernel).
	// TODO: currently LKL doesn't support thread signal handling in
	// user-space, thus, it's safe to ignore this signal here. However,
	// if user-space signal handling is implemented in future we might want
	// to remove the line of code below to let user-space handle SIGCHLD.
	kernel_sigaction(SIGCHLD, SIG_IGN);

	if (lkl_ops->tls_alloc) {
		gx_del_lock = lkl_ops->mutex_alloc ? lkl_ops->mutex_alloc(0) : NULL;
		task_key = lkl_ops->tls_alloc(gx_del_host_task);
		if (!task_key)
			return -1;
		files_key = lkl_ops->tls_alloc(NULL);   /* gx: lkl_inherit_files() */
	}

	if (kernel_thread(idle_host_task_loop, NULL, NULL, CLONE_FLAGS) < 0) {
		if (lkl_ops->tls_free)
			lkl_ops->tls_free(task_key);
		return -1;
	}

	return 0;
}

void syscalls_cleanup(void)
{
	if (idle_host_task) {
		struct thread_info *ti = task_thread_info(idle_host_task);

		idle_host_task = NULL;
		lkl_ops->sem_up(ti->sched_sem);
		lkl_ops->thread_join(ti->tid);
	}

	if (lkl_ops->tls_free)
		lkl_ops->tls_free(task_key);
}

SYSCALL_DEFINE3(virtio_mmio_device_add, long, base, long, size, unsigned int,
		irq)
{
	struct platform_device *pdev;
	int ret;

	struct resource res[] = {
		[0] = {
		       .start = base,
		       .end = base + size - 1,
		       .flags = IORESOURCE_MEM,
		       },
		[1] = {
		       .start = irq,
		       .end = irq,
		       .flags = IORESOURCE_IRQ,
		       },
	};

	pdev = platform_device_alloc("virtio-mmio", PLATFORM_DEVID_AUTO);
	if (!pdev) {
		dev_err(&pdev->dev, "%s: Unable to device alloc for virtio-mmio\n", __func__);
		return -ENOMEM;
	}

	ret = platform_device_add_resources(pdev, res, ARRAY_SIZE(res));
	if (ret) {
		dev_err(&pdev->dev, "%s: Unable to add resources for %s%d\n", __func__, pdev->name, pdev->id);
		goto exit_device_put;
	}

	ret = platform_device_add(pdev);
	if (ret < 0) {
		dev_err(&pdev->dev, "%s: Unable to add %s%d\n", __func__, pdev->name, pdev->id);
		goto exit_release_pdev;
	}

	return pdev->id;

exit_release_pdev:
	platform_device_del(pdev);
exit_device_put:
	platform_device_put(pdev);

	return ret;
}


SYSCALL_DEFINE0(new_thread_group_leader)
{
	// No-op here -- actual handling is done in lkl_syscall routine.
	if (current->tgid == current->pid)
		return 0;
	else
		return -1;
}
