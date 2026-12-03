/*
 * tramp.S - guest syscall trampoline.
 *
 * Every `svc #0` of the guest is replaced by a branch to a veneer that pushes
 * x16/x17 and jumps here with x16 = the veneer's exit half. We save the whole
 * guest state in a gx_frame on the guest stack, switch to the host thread
 * pointer and stack of this guest thread, and call gx_do_syscall(frame).
 *
 * The frame is complete (x0-x30, flags, FP state, q0-q31, TPIDR_EL0), so a
 * copy of it is enough to start a thread: see gx_enter_frame.
 */
#define FRAME 800
#define MAX_THREADS 256
#define MAX_PROCS 16

	.text
	.global gx_svc_trampoline
	.type gx_svc_trampoline, %function
	.balign 4
gx_svc_trampoline:
#if defined(__SWITCH__) || defined(__SWITCH2__)
	/* clock_gettime() on a clock gsys.c knows (real, monotonic, coarse,
	 * boot: the counter plus an offset, fast_clock_gettime()), answered
	 * here without a frame, as Linux's vDSO answers without the kernel.
	 * YouTube scrolling asked it 35000 times a second, some 3 us each
	 * through gx_do_syscall (the frame, the thread looked for in 256): a
	 * tenth of a processor. Not counted in the syscall reports. x17 is free
	 * (the veneer pushed it); the flags are kept in it. */
	mrs	x17, nzcv
	cmp	x8, #113
	b.ne	9f
	cmp	x0, #7
	b.hi	9f
	cmp	x0, #2			/* the process's and the thread's time: C */
	b.eq	9f
	cmp	x0, #3
	b.eq	9f
	cbz	x1, 9f
	sub	sp, sp, #32
	stp	x9, x10, [sp]
	stp	x11, x12, [sp, #16]
	adrp	x9, gx_clock_known
	add	x9, x9, :lo12:gx_clock_known
	add	x9, x9, x0, lsl #2
	ldar	w10, [x9]
	cbz	w10, 8f
	adrp	x9, gx_clock_offset
	add	x9, x9, :lo12:gx_clock_offset
	ldr	x10, [x9, x0, lsl #3]
	mrs	x11, cntpct_el0		/* host_now_ns(): armTicksToNs(), libnx's or libounce's */
#ifdef __SWITCH2__
	lsl	x11, x11, #5		/* 31.25 MHz: 32 ns a tick */
#else
	mov	x12, #625
	mul	x11, x11, x12
	mov	x12, #12
	udiv	x11, x11, x12
#endif
	add	x11, x11, x10
	movz	x12, #0xca00
	movk	x12, #0x3b9a, lsl #16	/* 1000000000 */
	udiv	x10, x11, x12
	msub	x9, x10, x12, x11
	stp	x10, x9, [x1]		/* tv_sec, tv_nsec */
	ldp	x11, x12, [sp, #16]
	ldp	x9, x10, [sp]
	add	sp, sp, #32
	mov	x0, #0
	msr	nzcv, x17
	br	x16
8:	ldp	x11, x12, [sp, #16]
	ldp	x9, x10, [sp]
	add	sp, sp, #32
9:	msr	nzcv, x17
#endif
	sub	sp, sp, #FRAME
	stp	x0, x1,   [sp, #0]
	stp	x2, x3,   [sp, #16]
	stp	x4, x5,   [sp, #32]
	stp	x6, x7,   [sp, #48]
	stp	x8, x9,   [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x18, x30, [sp, #128]
	mrs	x9, tpidr_el0
	stp	x16, x9,  [sp, #144]
	mrs	x10, nzcv
	mrs	x11, fpcr
	stp	x10, x11, [sp, #160]
	mrs	x10, fpsr
	stp	x10, x19, [sp, #176]
	stp	x20, x21, [sp, #192]
	stp	q0, q1,   [sp, #224]
	stp	q2, q3,   [sp, #256]
	stp	q4, q5,   [sp, #288]
	stp	q6, q7,   [sp, #320]
	stp	q8, q9,   [sp, #352]
	stp	q10, q11, [sp, #384]
	stp	q12, q13, [sp, #416]
	stp	q14, q15, [sp, #448]
	stp	q16, q17, [sp, #480]
	stp	q18, q19, [sp, #512]
	stp	q20, q21, [sp, #544]
	stp	q22, q23, [sp, #576]
	stp	q24, q25, [sp, #608]
	stp	q26, q27, [sp, #640]
	stp	q28, q29, [sp, #672]
	stp	q30, q31, [sp, #704]
	add	x10, sp, #736		/* past the reach of stp from sp */
	stp	x22, x23, [x10, #0]
	stp	x24, x25, [x10, #16]
	stp	x26, x27, [x10, #32]
	stp	x28, x29, [x10, #48]
	mov	x19, sp

	/* Which guest thread is this? Its TPIDR_EL0 (x9) says; one that is not
	 * in the table is the main thread of a process, which sets it itself:
	 * the one whose stack this is (gx_stack_tab), else the first one. */
	adrp	x10, gx_tp_tab
	add	x10, x10, :lo12:gx_tp_tab
	mov	x11, #MAX_THREADS
1:	ldp	x12, x13, [x10], #16
	cmp	x12, x9
	b.eq	2f
	subs	x11, x11, #1
	b.ne	1b
	adrp	x10, gx_stack_tab
	add	x10, x10, :lo12:gx_stack_tab
	mov	x11, #MAX_PROCS
3:	ldp	x12, x14, [x10], #24	/* lo, hi */
	ldur	x13, [x10, #-8]		/* thread */
	cmp	x19, x12
	b.lo	4f
	cmp	x19, x14
	b.hs	4f
	cbnz	x13, 2f
4:	subs	x11, x11, #1
	b.ne	3b
	adrp	x13, gx_main_thread
	ldr	x13, [x13, :lo12:gx_main_thread]
2:	str	x13, [x19, #216]
	ldp	x10, x11, [x13]		/* host_tp, host_sp */
	msr	tpidr_el0, x10
	mov	sp, x11
	mov	x0, x19
	bl	gx_do_syscall
	str	x0, [x19, #208]

gx_resume_frame:			/* x19 = frame */
	mov	sp, x19
	ldp	q0, q1,   [sp, #224]
	ldp	q2, q3,   [sp, #256]
	ldp	q4, q5,   [sp, #288]
	ldp	q6, q7,   [sp, #320]
	ldp	q8, q9,   [sp, #352]
	ldp	q10, q11, [sp, #384]
	ldp	q12, q13, [sp, #416]
	ldp	q14, q15, [sp, #448]
	ldp	q16, q17, [sp, #480]
	ldp	q18, q19, [sp, #512]
	ldp	q20, q21, [sp, #544]
	ldp	q22, q23, [sp, #576]
	ldp	q24, q25, [sp, #608]
	ldp	q26, q27, [sp, #640]
	ldp	q28, q29, [sp, #672]
	ldp	q30, q31, [sp, #704]
	add	x9, sp, #736
	ldp	x22, x23, [x9, #0]
	ldp	x24, x25, [x9, #16]
	ldp	x26, x27, [x9, #32]
	ldp	x28, x29, [x9, #48]
	ldp	x16, x9,  [sp, #144]
	msr	tpidr_el0, x9
	ldp	x9, x10,  [sp, #160]
	msr	nzcv, x9
	msr	fpcr, x10
	ldp	x9, x19,  [sp, #176]
	msr	fpsr, x9
	ldp	x20, x21, [sp, #192]
	ldp	x18, x30, [sp, #128]
	ldp	x14, x15, [sp, #112]
	ldp	x12, x13, [sp, #96]
	ldp	x10, x11, [sp, #80]
	ldp	x8, x9,   [sp, #64]
	ldp	x6, x7,   [sp, #48]
	ldp	x4, x5,   [sp, #32]
	ldp	x2, x3,   [sp, #16]
	ldr	x1,       [sp, #8]
	ldr	x0,       [sp, #208]
	add	sp, sp, #FRAME
	br	x16
	.size gx_svc_trampoline, .-gx_svc_trampoline

/*
 * void gx_enter_frame(struct gx_frame *frame, struct gx_thread *self)
 * Leaves the host for the guest state in frame. The host stack and thread
 * pointer of the caller become the ones this guest thread's syscalls run on.
 */
	.global gx_enter_frame
	.type gx_enter_frame, %function
	.balign 4
gx_enter_frame:
	mrs	x9, tpidr_el0
	mov	x10, sp
	stp	x9, x10, [x1]
	mov	x19, x0
	b	gx_resume_frame
	.size gx_enter_frame, .-gx_enter_frame

/*
 * gx_hostcall: calls the host function in x16 for the guest, with the guest's
 * arguments. A guest library reaches the host this way (see guest/hostlib.c):
 * guest and host follow the same calling convention, so all there is to do is
 * to run the function on the host thread pointer and stack of this thread.
 * x0-x8 and v0-v7 pass through, and so do eight words of stack arguments.
 *
 * The host function must not call back into the guest: a syscall made from
 * there would start from the same host stack pointer.
 */
	.global gx_hostcall
	.type gx_hostcall, %function
	.balign 4
gx_hostcall:
	mrs	x9, tpidr_el0
	adrp	x10, gx_tp_tab
	add	x10, x10, :lo12:gx_tp_tab
	mov	x11, #MAX_THREADS
1:	ldp	x12, x13, [x10], #16
	cmp	x12, x9
	b.eq	2f
	subs	x11, x11, #1
	b.ne	1b
	/* As in gx_svc_trampoline: a main thread, by its stack. */
	mov	x15, sp
	adrp	x10, gx_stack_tab
	add	x10, x10, :lo12:gx_stack_tab
	mov	x11, #MAX_PROCS
3:	ldp	x12, x14, [x10], #24
	ldur	x13, [x10, #-8]
	cmp	x15, x12
	b.lo	4f
	cmp	x15, x14
	b.hs	4f
	cbnz	x13, 2f
4:	subs	x11, x11, #1
	b.ne	3b
	adrp	x13, gx_main_thread
	ldr	x13, [x13, :lo12:gx_main_thread]
2:	mov	x14, #1
	str	x14, [x13, #16]	/* pinned: it keeps its host thread (gx.h) */
	ldp	x10, x11, [x13]		/* host_tp, host_sp */
	mov	x12, sp
	sub	x11, x11, #96
	ldp	x14, x15, [x12, #0]
	stp	x14, x15, [x11, #0]
	ldp	x14, x15, [x12, #16]
	stp	x14, x15, [x11, #16]
	ldp	x14, x15, [x12, #32]
	stp	x14, x15, [x11, #32]
	ldp	x14, x15, [x12, #48]
	stp	x14, x15, [x11, #48]
	stp	x12, x9, [x11, #64]	/* guest sp, guest TPIDR_EL0 */
	str	x30, [x11, #80]
	mov	sp, x11
	msr	tpidr_el0, x10
	/* While gx_hostcall_tracing is set, each call is named in the log
	 * first (gx_hostcall_trace in host_nx.c): on a host where a fault ends
	 * the process without a word (the Switch 2), the last line tells what
	 * it was in. The arguments are kept around it. */
	adrp	x12, gx_hostcall_tracing
	ldr	w12, [x12, :lo12:gx_hostcall_tracing]
	cbz	w12, 3f
	sub	sp, sp, #208
	stp	x0, x1, [sp, #0]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x16, [sp, #64]
	stp	q0, q1, [sp, #80]
	stp	q2, q3, [sp, #112]
	stp	q4, q5, [sp, #144]
	stp	q6, q7, [sp, #176]
	mov	x0, x16
	mov	x1, x9
	/* 2: counted instead (gx_hostcall_count, GX_HOSTCALL_COUNT). */
	cmp	w12, #2
	b.eq	5f
	bl	gx_hostcall_trace
	b	6f
5:	bl	gx_hostcall_count
6:
	ldp	x0, x1, [sp, #0]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x16, [sp, #64]
	ldp	q0, q1, [sp, #80]
	ldp	q2, q3, [sp, #112]
	ldp	q4, q5, [sp, #144]
	ldp	q6, q7, [sp, #176]
	add	sp, sp, #208
3:	blr	x16
	ldp	x12, x9, [sp, #64]
	ldr	x30, [sp, #80]
	msr	tpidr_el0, x9
	mov	sp, x12
	ret
	.size gx_hostcall, .-gx_hostcall

	.section .note.GNU-stack,"",%progbits

/*
 * A signal handler entered and left (gsys.c, gx_do_trap() and rt_sigreturn):
 * gx_sig_enter with x0-x2 the handler's arguments, x3 its stack, x4 where it
 * returns (gx_sig_restorer), x5 the handler. gx_sig_restorer asks for
 * rt_sigreturn as a veneer would (x16/x17 pushed: the frame is where the
 * kernel's would be). gx_sigreturn_stub takes pc and sp from the top of the
 * stack, which x16 and x17 then hold (the code a wasm trap resumes in has
 * nothing there: they are the assembler's scratch registers).
 */
	.text
	.global gx_sig_enter
	.type gx_sig_enter, %function
	.balign 4
gx_sig_enter:
	mov	sp, x3
	mov	x30, x4
	br	x5
	.size gx_sig_enter, .-gx_sig_enter

	.global gx_sig_restorer
	.type gx_sig_restorer, %function
	.balign 4
gx_sig_restorer:
	sub	sp, sp, #16
	mov	x8, #139		/* rt_sigreturn */
	adr	x16, 1f
	b	gx_svc_trampoline
1:	brk	#0x47
	.size gx_sig_restorer, .-gx_sig_restorer

	.global gx_sigreturn_stub
	.type gx_sigreturn_stub, %function
	.balign 4
gx_sigreturn_stub:
	ldp	x16, x17, [sp]
	mov	sp, x17
	br	x16
	.size gx_sigreturn_stub, .-gx_sigreturn_stub

/*
 * Where a thread of a process other than the first goes after a fault in its
 * code (gsys.c, gx_guest_fault()): on its stack, with its thread pointer, as
 * if it called kill(0, x0) itself; and exit() should that return.
 */
	.text
	.global gx_guest_fault_stub
	.type gx_guest_fault_stub, %function
	.balign 4
gx_guest_fault_stub:
	mov	x1, x0
	mov	x0, #0
	mov	x8, #129		/* kill */
	adr	x16, 1f
	b	gx_svc_trampoline
1:	mov	x0, #134
	mov	x8, #93			/* exit */
	adr	x16, 1b
	b	gx_svc_trampoline
	.size gx_guest_fault_stub, .-gx_guest_fault_stub
