/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "internal.h"

#ifdef MD_PARALLEL
#include <pthread.h>
#ifdef MD_PARALLEL_ATOMIC
#include <stdatomic.h>
#endif
#include <fenv.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#define MD_PARALLEL_AUTO_MIN_CHANNELS 32u
#define MD_PARALLEL_AUTO_MEDIUM_CHANNELS 64u
#define MD_PARALLEL_AUTO_LARGE_CHANNELS 128u
#define MD_PARALLEL_AUTO_MEDIUM_THREADS 4u
#define MD_PARALLEL_AUTO_LARGE_THREADS 8u
#define MD_PARALLEL_JOB_CHUNK 4u
#define MD_PARALLEL_LARGE_JOB_CHUNK 8u

struct md_worker {
	pthread_t thread;
	pthread_cond_t wake;
	struct md_parallel *pool;
	uint64_t generation;
};

struct md_parallel {
	struct morsedec_decoder *decoder;
	struct md_worker *workers;
	pthread_mutex_t mutex;
	pthread_cond_t done;
	fenv_t environment;
	size_t conditions, started, active, count;
#ifdef MD_PARALLEL_ATOMIC
	atomic_size_t next;
#else
	size_t next;
#endif
	uint64_t generation;
	int stop, mutex_ready, done_ready;
};

static size_t cpu_count(void)
{
#ifdef _WIN32
	SYSTEM_INFO info;
	GetSystemInfo(&info);
	return info.dwNumberOfProcessors ? info.dwNumberOfProcessors : 1;
#elif defined(_SC_NPROCESSORS_ONLN)
	long count = sysconf(_SC_NPROCESSORS_ONLN);
	return count > 0 ? (size_t)count : 1;
#else
	return 1;
#endif
}

static void run_jobs(struct md_parallel *p)
{
	size_t chunk = p->count >= 2 * MD_PARALLEL_AUTO_LARGE_CHANNELS
			   ? MD_PARALLEL_LARGE_JOB_CHUNK
			   : MD_PARALLEL_JOB_CHUNK;
	for (;;) {
		size_t first;
#ifdef MD_PARALLEL_ATOMIC
		/* The dispatch mutex publishes the jobs. Each participant
		 * claims a short contiguous range with one atomic operation. */
		first = atomic_fetch_add_explicit(&p->next, chunk,
						  memory_order_relaxed);
#else
		pthread_mutex_lock(&p->mutex);
		first = p->next;
		p->next += chunk;
		pthread_mutex_unlock(&p->mutex);
#endif
		if (first >= p->count)
			return;
		size_t end = first + chunk;
		if (end > p->count)
			end = p->count;
		for (size_t index = first; index < end; index++)
			md_channel_replay(p->decoder, p->decoder->jobs[index]);
	}
}

static void *worker(void *argument)
{
	struct md_worker *w = argument;
	struct md_parallel *p = w->pool;
	uint64_t generation = 0;

	pthread_mutex_lock(&p->mutex);
	for (;;) {
		while (!p->stop && generation == w->generation)
			pthread_cond_wait(&w->wake, &p->mutex);
		if (p->stop)
			break;
		generation = w->generation;
		pthread_mutex_unlock(&p->mutex);
		fesetenv(&p->environment);
		run_jobs(p);
		pthread_mutex_lock(&p->mutex);
		if (!--p->active)
			pthread_cond_signal(&p->done);
	}
	pthread_mutex_unlock(&p->mutex);
	return NULL;
}

void md_parallel_delete(struct morsedec_decoder *d)
{
	struct md_parallel *p = d->parallel;

	if (!p)
		return;
	if (p->mutex_ready) {
		pthread_mutex_lock(&p->mutex);
		p->stop = 1;
		for (size_t i = 0; i < p->started; i++)
			pthread_cond_signal(&p->workers[i].wake);
		pthread_mutex_unlock(&p->mutex);
	}
	for (size_t i = 0; i < p->started; i++)
		pthread_join(p->workers[i].thread, NULL);
	for (size_t i = 0; i < p->conditions; i++)
		pthread_cond_destroy(&p->workers[i].wake);
	if (p->done_ready)
		pthread_cond_destroy(&p->done);
	if (p->mutex_ready)
		pthread_mutex_destroy(&p->mutex);
	free(p->workers);
	free(p);
	d->parallel = NULL;
	d->thread_count = 1;
}

int md_parallel_init(struct morsedec_decoder *d, size_t threads)
{
	struct md_parallel *p;
	size_t budget = threads ? threads : cpu_count();
	int error = ENOMEM;

	d->parallel_auto = !threads;
	d->thread_count = 1;
	/* Small channel banks lose to worker coordination. Larger configured
	 * banks can amortize more participants once their jobs are active.
	 */
	if (!threads) {
		if (d->config.max_channels < MD_PARALLEL_AUTO_MIN_CHANNELS)
			budget = 1;
		else if (d->config.max_channels <
			     MD_PARALLEL_AUTO_MEDIUM_CHANNELS &&
			 budget > 2)
			budget = 2;
		else if (d->config.max_channels <
			     MD_PARALLEL_AUTO_LARGE_CHANNELS &&
			 budget > MD_PARALLEL_AUTO_MEDIUM_THREADS)
			budget = MD_PARALLEL_AUTO_MEDIUM_THREADS;
		else if (budget > MD_PARALLEL_AUTO_LARGE_THREADS)
			budget = MD_PARALLEL_AUTO_LARGE_THREADS;
	}
	if (budget > d->config.max_channels)
		budget = d->config.max_channels;
	if (budget == 1)
		return MORSEDEC_SUCCESS;
	p = calloc(1, sizeof(*p));
	if (!p)
		goto fail;
	d->parallel = p;
	p->decoder = d;
#ifdef MD_PARALLEL_ATOMIC
	atomic_init(&p->next, 0);
#endif
	p->workers = calloc(budget - 1, sizeof(*p->workers));
	if (!p->workers)
		goto fail;
	error = pthread_mutex_init(&p->mutex, NULL);
	if (error)
		goto fail;
	p->mutex_ready = 1;
	error = pthread_cond_init(&p->done, NULL);
	if (error)
		goto fail;
	p->done_ready = 1;
	for (size_t i = 0; i < budget - 1; i++) {
		p->workers[i].pool = p;
		error = pthread_cond_init(&p->workers[i].wake, NULL);
		if (error)
			goto fail;
		p->conditions++;
	}
	for (size_t i = 0; i < budget - 1; i++) {
		error = pthread_create(&p->workers[i].thread, NULL, worker,
				       &p->workers[i]);
		if (error)
			goto fail;
		p->started++;
	}
	d->thread_count = budget;
	return MORSEDEC_SUCCESS;
fail:
	md_parallel_delete(d);
	return threads ? md_fail(error) : MORSEDEC_SUCCESS;
}

void md_parallel_run(struct morsedec_decoder *d, size_t count)
{
	struct md_parallel *p = d->parallel;
	size_t participants = count < d->thread_count ? count : d->thread_count;

	if (!p ||
	    count < (d->parallel_auto ? MD_PARALLEL_AUTO_MIN_CHANNELS : 2u)) {
		for (size_t i = 0; i < count; i++)
			md_channel_replay(d, d->jobs[i]);
		return;
	}
	if (d->parallel_auto) {
		size_t limit = count >= MD_PARALLEL_AUTO_LARGE_CHANNELS
				   ? MD_PARALLEL_AUTO_LARGE_THREADS
			       : count >= MD_PARALLEL_AUTO_MEDIUM_CHANNELS
				   ? MD_PARALLEL_AUTO_MEDIUM_THREADS
				   : 2;
		if (participants > limit)
			participants = limit;
	}
	pthread_mutex_lock(&p->mutex);
	fegetenv(&p->environment);
#ifdef MD_PARALLEL_ATOMIC
	atomic_store_explicit(&p->next, 0, memory_order_relaxed);
#else
	p->next = 0;
#endif
	p->count = count;
	p->active = participants - 1;
	p->generation++;
	for (size_t i = 0; i < p->active; i++) {
		p->workers[i].generation = p->generation;
		pthread_cond_signal(&p->workers[i].wake);
	}
	pthread_mutex_unlock(&p->mutex);
	run_jobs(p);
	pthread_mutex_lock(&p->mutex);
	/* Include workers that were signaled but have not claimed a job yet. */
	while (p->active)
		pthread_cond_wait(&p->done, &p->mutex);
	pthread_mutex_unlock(&p->mutex);
}
#else
int md_parallel_init(struct morsedec_decoder *d, size_t threads)
{
	d->thread_count = 1;
	return threads > 1 ? md_fail(ENOTSUP) : MORSEDEC_SUCCESS;
}

void md_parallel_delete(struct morsedec_decoder *d)
{
	(void)d;
}

void md_parallel_run(struct morsedec_decoder *d, size_t count)
{
	for (size_t i = 0; i < count; i++)
		md_channel_replay(d, d->jobs[i]);
}
#endif
