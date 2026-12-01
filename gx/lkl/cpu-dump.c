
/*
 * gx: who has the kernel's processor, and which tasks could run, said when
 * everything waits for it (host_nx.c, report_stuck()). Appended to
 * arch/lkl/kernel/cpu.c by gx/lkl/patch-kernel.sh; reads without the lock, as
 * whoever holds it is what is looked for.
 */
#include <linux/sched/signal.h>

void lkl_gx_dump(void)
{
	struct task_struct *p, *t;

	lkl_printf("gx: kernel: processor owned by %p, %u times, %u waiting, irqs pending %d; current %s (%d), state %#x, thread %p, flags %#lx\n",
		   (void *)cpu.owner, cpu.count, cpu.sleepers, cpu.irqs_pending, current->comm, current->pid,
		   READ_ONCE(current->__state), (void *)task_thread_info(current)->tid,
		   task_thread_info(current)->flags);
	for_each_process_thread(p, t) {
		if (READ_ONCE(t->__state) == TASK_RUNNING || t->on_rq)
			lkl_printf("gx: kernel:   could run: %s (%d), state %#x, on the queue %d, thread %p, flags %#lx\n",
				   t->comm, t->pid, READ_ONCE(t->__state), t->on_rq,
				   (void *)task_thread_info(t)->tid, task_thread_info(t)->flags);
	}
}
