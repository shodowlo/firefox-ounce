/*
 * hib - threads that wait long in a futex, with and without a time limit:
 * under GX_HIBERNATE they give their host thread back and start again on
 * another (gsys.c). Their registers, thread-local storage and stack must be
 * what they were, and the wait's result too.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define THREADS 6

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t other_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t never = PTHREAD_COND_INITIALIZER;
static int go, failures;
static __thread long tls_value;

static void *waits(void *arg)
{
	long id = (long)arg, local = id * 1000 + 7;
	double d = id + 0.5;

	tls_value = id + 100;
	pthread_mutex_lock(&lock);
	while (!go)
		pthread_cond_wait(&cond, &lock);
	pthread_mutex_unlock(&lock);
	if (local != id * 1000 + 7 || tls_value != id + 100 || d != id + 0.5) {
		printf("FAIL: thread %ld lost its state\n", id);
		failures++;
	}
	return (void *)(id + 1);
}

/* Nothing signals this one: it ends at its limit, six seconds on. */
static void *times_out(void *arg)
{
	struct timespec until;
	int r;

	(void)arg;
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_sec += 6;
	pthread_mutex_lock(&other_lock);
	r = pthread_cond_timedwait(&never, &other_lock, &until);
	pthread_mutex_unlock(&other_lock);
	return (void *)(long)r;
}

int main(void)
{
	pthread_t t[THREADS], late;
	struct timespec t0, t1;
	void *ret;
	long took;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	pthread_create(&late, NULL, times_out, NULL);
	for (long i = 0; i < THREADS; i++)
		pthread_create(&t[i], NULL, waits, (void *)i);
	sleep(4);   /* long enough for them to hibernate */
	pthread_mutex_lock(&lock);
	go = 1;
	pthread_cond_broadcast(&cond);
	pthread_mutex_unlock(&lock);
	for (long i = 0; i < THREADS; i++) {
		pthread_join(t[i], &ret);
		if ((long)ret != i + 1) {
			printf("FAIL: thread %ld returned %ld\n", i, (long)ret);
			failures++;
		}
	}
	pthread_join(late, &ret);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	took = t1.tv_sec - t0.tv_sec;
	if ((long)ret != ETIMEDOUT || took < 5 || took > 9) {
		printf("FAIL: the timed wait returned %ld after %ld s\n", (long)ret, took);
		failures++;
	}
	printf(failures ? "FAIL\n" : "PASS\n");
	return failures;
}
