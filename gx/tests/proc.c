/*
 * proc - processes of gx's own: fork (the guest's is gx's vfork, guest/video.c;
 * here its syscall, directly), execve, wait, kill, getpid, and a child's files
 * that are its own. Run without arguments; it runs itself with one for the
 * children's part.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define GX_SYS_VFORK 0x47580003

static int failures;

#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL " __VA_ARGS__); printf("\n"); failures++; } } while (0)

static pid_t gx_vfork(void) { return syscall(GX_SYS_VFORK); }

/* Starts /bin/proc <arg...> with its output in a pipe; returns the pid. */
static pid_t start(int *out, char *const argv[])
{
	int p[2];
	pid_t pid;

	if (pipe2(p, O_CLOEXEC))
		return -1;
	pid = gx_vfork();
	if (pid == 0) {
		dup2(p[1], 1);
		execv(argv[0], argv);
		_exit(127);
	}
	close(p[1]);
	*out = p[0];
	return pid;
}

static int read_all(int fd, char *buf, size_t room)
{
	size_t n = 0;
	ssize_t got;

	while (n < room - 1 && (got = read(fd, buf + n, room - 1 - n)) > 0)
		n += got;
	buf[n] = 0;
	close(fd);
	return n;
}

static void *child_thread(void *arg)
{
	char line[64];
	int fd = (int)(long)arg;

	snprintf(line, sizeof(line), "thread %d\n", (int)gettid());
	return write(fd, line, strlen(line)) > 0 ? NULL : (void *)1;
}

/* The children's part. */
static int child(int argc, char **argv)
{
	if (!strcmp(argv[1], "pid")) {
		printf("pid %d ppid %d\n", (int)getpid(), (int)getppid());
		return 0;
	}
	if (!strcmp(argv[1], "fd")) {
		/* The parent's close-on-exec file is not ours, and /proc/self/fd
		 * (which Chromium reads to close what it should not keep) says
		 * what we have. */
		DIR *d = opendir("/proc/self/fd");
		struct dirent *e;
		int listed = 0;

		/* (Not the directory's own, which may well have that number.) */
		while (d && (e = readdir(d)))
			if (atoi(e->d_name) == atoi(argv[2]) && e->d_name[0] != '.' && atoi(e->d_name) != dirfd(d))
				listed = 1;
		if (d)
			closedir(d);
		if (!d || listed)
			printf("/proc/self/fd: %s\n", !d ? strerror(errno) : "lists the parent's file");
		return fcntl(atoi(argv[2]), F_GETFD) < 0 && errno == EBADF && d && !listed ? 0 : 1;
	}
	if (!strcmp(argv[1], "threads")) {
		/* Threads of a child share its files: stdout here is a pipe. */
		pthread_t t[4];
		void *ret;
		int bad = 0;

		for (int i = 0; i < 4; i++)
			pthread_create(&t[i], NULL, child_thread, (void *)1L);
		for (int i = 0; i < 4; i++) {
			pthread_join(t[i], &ret);
			bad |= ret != NULL;
		}
		return bad;
	}
	if (!strcmp(argv[1], "sleep")) {
		sleep(60);
		return 0;
	}
	if (!strcmp(argv[1], "exit"))
		return atoi(argv[2]);
	return 99;
}

int main(int argc, char **argv)
{
	char buf[1024], fdarg[16];
	int out, status, devnull;
	pid_t pid;

	if (argc > 1)
		return child(argc, argv);

	/* execve of another program, its output read through a pipe. */
	pid = start(&out, (char *[]){ "/bin/hello", "x", NULL });
	CHECK(pid > 0, "vfork: %d", (int)pid);
	read_all(out, buf, sizeof(buf));
	CHECK(waitpid(pid, &status, 0) == pid, "waitpid hello");
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "hello status %#x", status);
	CHECK(strstr(buf, "hello from /bin/hello (1 argument)"), "hello said: %s", buf);
	printf("hello: %s", buf);

	/* Its pid and its parent's. */
	pid = start(&out, (char *[]){ "/bin/proc", "pid", NULL });
	read_all(out, buf, sizeof(buf));
	waitpid(pid, &status, 0);
	{
		int cpid = -1, cppid = -1;

		sscanf(buf, "pid %d ppid %d", &cpid, &cppid);
		CHECK(cpid == pid && cppid == getpid(), "child says pid %d ppid %d, we have %d and %d", cpid,
		      cppid, (int)pid, (int)getpid());
	}

	/* Close-on-exec. */
	devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
	snprintf(fdarg, sizeof(fdarg), "%d", devnull);
	pid = start(&out, (char *[]){ "/bin/proc", "fd", fdarg, NULL });
	read_all(out, buf, sizeof(buf));
	waitpid(pid, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "close-on-exec status %#x: %s", status, buf);
	CHECK(fcntl(devnull, F_GETFD) >= 0, "our own file was closed by the child");

	/* The exit status, and a child that ends without execve. */
	pid = start(&out, (char *[]){ "/bin/proc", "exit", "42", NULL });
	read_all(out, buf, sizeof(buf));
	waitpid(pid, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 42, "exit status %#x", status);
	pid = gx_vfork();
	if (pid == 0)
		_exit(7);
	CHECK(waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 7, "_exit before execve: %#x", status);
	pid = start(&out, (char *[]){ "/bin/nothing-here", NULL });
	read_all(out, buf, sizeof(buf));
	waitpid(pid, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 127, "failed execve: %#x", status);

	/* Threads of a child. */
	pid = start(&out, (char *[]){ "/bin/proc", "threads", NULL });
	read_all(out, buf, sizeof(buf));
	waitpid(pid, &status, 0);
	{
		int lines = 0;

		for (char *s = buf; (s = strstr(s, "thread ")); s++)
			lines++;
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0 && lines == 4,
		      "child's threads: status %#x, %d lines: %s", status, lines, buf);
	}

	/* kill, and WNOHANG. */
	pid = start(&out, (char *[]){ "/bin/proc", "sleep", NULL });
	CHECK(waitpid(pid, &status, WNOHANG) == 0, "WNOHANG on a live child");
	CHECK(kill(pid, 0) == 0, "kill 0 on a live child");
	CHECK(kill(pid, SIGKILL) == 0, "kill");
	CHECK(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
	      "killed child status %#x", status);
	close(out);
	CHECK(waitpid(-1, &status, WNOHANG) < 0 && errno == ECHILD, "no child left");

	printf(failures ? "FAIL\n" : "PASS\n");
	return failures != 0;
}
