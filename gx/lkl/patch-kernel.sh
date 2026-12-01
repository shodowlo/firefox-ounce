#!/bin/bash
# What gx changes in LKL's own sources: files of gx/lkl/kernel replace LKL's
# arch/lkl/kernel ones, and the functions they add are exported from lkl.o.
# Sourced by build-nx.sh and build-lkl.sh with LINUX set to the kernel tree;
# sets KERNEL_CHANGED=1 when something had to change (the kernel is then to be
# built again).
#
#   syscalls.c  processes of gx's own (gsys.c): a task's files are those of
#               the process its host thread belongs to; lkl_lean_threads()
#   workqueue.c (kernel/) no rescuer threads after lkl_lean_threads()
KERNEL_CHANGED=0
for f in "$SRC"/lkl/kernel/*.c; do
	dest="$LINUX/arch/lkl/kernel/$(basename "$f")"
	if ! cmp -s "$f" "$dest"; then
		cp "$f" "$dest"
		KERNEL_CHANGED=1
	fi
done
if ! grep -q "^LKL_ENTRY_POINTS += lkl_host_task" "$LINUX/arch/lkl/Makefile"; then
	echo "LKL_ENTRY_POINTS += lkl_host_task lkl_inherit_files" >>"$LINUX/arch/lkl/Makefile"
	KERNEL_CHANGED=1
fi
if ! grep -q "lkl_lean_threads" "$LINUX/arch/lkl/Makefile"; then
	echo "LKL_ENTRY_POINTS += lkl_lean_threads" >>"$LINUX/arch/lkl/Makefile"
	KERNEL_CHANGED=1
fi
if ! grep -q "lkl_task_detach" "$LINUX/arch/lkl/Makefile"; then
	echo "LKL_ENTRY_POINTS += lkl_task_detach lkl_task_attach lkl_task_drop" >>"$LINUX/arch/lkl/Makefile"
	KERNEL_CHANGED=1
fi
if ! grep -q "lkl_task_files" "$LINUX/arch/lkl/Makefile"; then
	echo "LKL_ENTRY_POINTS += lkl_task_files" >>"$LINUX/arch/lkl/Makefile"
	KERNEL_CHANGED=1
fi
if ! grep -q "lkl_gx_lean" "$LINUX/kernel/workqueue.c"; then
	perl -0pi -e 's{(static int init_rescuer\(struct workqueue_struct \*wq\)\n\{.*?lockdep_assert_held\(&wq_pool_mutex\);\n)}{$1\t{\n\t\textern int lkl_gx_lean;   /* gx: arch/lkl/kernel/syscalls.c */\n\n\t\tif (lkl_gx_lean)\n\t\t\treturn 0;\n\t}\n}s' "$LINUX/kernel/workqueue.c"
	grep -q "lkl_gx_lean" "$LINUX/kernel/workqueue.c" || { echo "kernel/workqueue.c: init_rescuer() not found"; exit 1; }
	KERNEL_CHANGED=1
fi
if ! grep -q "lkl_gx_dump" "$LINUX/arch/lkl/kernel/cpu.c"; then
	cat "$SRC/lkl/cpu-dump.c" >>"$LINUX/arch/lkl/kernel/cpu.c"
	echo "LKL_ENTRY_POINTS += lkl_gx_dump" >>"$LINUX/arch/lkl/Makefile"
	KERNEL_CHANGED=1
fi
#   threads.c   a task that del_host_task() ends and that sleeps in do_exit()
#               is waited for, not jumped out of (syscalls.c, lkl_gx_exiting)
if ! grep -q "lkl_gx_exiting" "$LINUX/arch/lkl/kernel/threads.c"; then
	perl -0pi -e 's{(\tlkl_cpu_change_owner\(_next->tid\);\n)}{$1\n\t{\n\t\textern struct task_struct *lkl_gx_exiting;   /* gx: syscalls.c, del_host_task() */\n\n\t\tif (prev == lkl_gx_exiting && READ_ONCE(prev->__state) != TASK_DEAD)\n\t\t\tclear_bit(TIF_SCHED_JB, &_prev_flags);\n\t}\n}' "$LINUX/arch/lkl/kernel/threads.c"
	grep -q "lkl_gx_exiting" "$LINUX/arch/lkl/kernel/threads.c" || { echo "threads.c: __switch_to() not found"; exit 1; }
	KERNEL_CHANGED=1
fi
# (and only while it exits: another task may have its task_struct later)
if ! grep -q "lkl_gx_exiting && (prev->flags & PF_EXITING)" "$LINUX/arch/lkl/kernel/threads.c"; then
	perl -pi -e 's{prev == lkl_gx_exiting && READ_ONCE}{prev == lkl_gx_exiting && (prev->flags & PF_EXITING) && READ_ONCE}' \
		"$LINUX/arch/lkl/kernel/threads.c"
	KERNEL_CHANGED=1
fi
