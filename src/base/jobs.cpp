// jobs.cpp - worker pool implementation.
#include "base/jobs.h"
#include "base/platform.h"

#define JOB_QUEUE_CAPACITY (1u << 16)

struct Job {
    JobFn       fn;
    void*       data;
    JobCounter* counter;
};

// Each queue sits on its own cache lines so that the two locks and counts do
// not false-share.
struct JobQueue {
    volatile u32 lock;
    volatile u32 count;
    u32          head;
    u32          tail;
    Job*         jobs;
    u8           pad[64 - 4 * sizeof(u32) - sizeof(Job*)];
};

struct JobWorkerSlot {
    JobWorkerStats stats;
    u8             pad[64 - sizeof(JobWorkerStats) % 64];
};

struct JobWorkerThread {
    PlatformThread thread;
    u32            index;
};

struct JobSystem {
    JobQueue          queues[JOB_PRIORITY_COUNT];
    PlatformSemaphore wake;
    volatile u32      sleeping;
    volatile u32      quit;
    volatile u32      running;
    u32               thread_count;
    JobWorkerThread*  threads;
    JobWorkerSlot     workers[JOBS_MAX_WORKERS];
};

static JobSystem* g_jobs;

static void queue_lock(JobQueue* queue) {
    while (atomic_cas_u32(&queue->lock, 0, 1) != 0) {
        while (atomic_load_u32(&queue->lock)) cpu_relax();
    }
}

static void queue_unlock(JobQueue* queue) {
    atomic_store_u32(&queue->lock, 0);
}

static b32 queue_push(JobQueue* queue, Job job) {
    queue_lock(queue);
    b32 ok = queue->count < JOB_QUEUE_CAPACITY;
    if (ok) {
        queue->jobs[queue->tail] = job;
        queue->tail = (queue->tail + 1) & (JOB_QUEUE_CAPACITY - 1);
        atomic_add_u32(&queue->count, 1);
    }
    queue_unlock(queue);
    return ok;
}

static b32 queue_pop(JobQueue* queue, Job* out) {
    if (!atomic_load_u32(&queue->count)) return 0;
    queue_lock(queue);
    b32 ok = queue->count != 0;
    if (ok) {
        *out = queue->jobs[queue->head];
        queue->head = (queue->head + 1) & (JOB_QUEUE_CAPACITY - 1);
        atomic_add_u32(&queue->count, (u32)-1);
    }
    queue_unlock(queue);
    return ok;
}

static void job_run(Job job, u32 worker, JobPriority priority) {
    u64 start = platform_ticks();
    job.fn(job.data, worker);
    if (g_jobs) {
        JobWorkerStats* stats = &g_jobs->workers[worker].stats;
        stats->busy_ticks += platform_ticks() - start;
        stats->jobs[priority] += 1;
    }
    if (job.counter) atomic_add_u32(&job.counter->pending, (u32)-1);
}

static b32 jobs_try_run(u32 worker, b32 fine_only) {
    Job job;
    if (queue_pop(&g_jobs->queues[JOB_FINE], &job)) {
        job_run(job, worker, JOB_FINE);
        return 1;
    }
    if (!fine_only && queue_pop(&g_jobs->queues[JOB_COARSE], &job)) {
        job_run(job, worker, JOB_COARSE);
        return 1;
    }
    return 0;
}

static b32 jobs_any_queued(void) {
    return atomic_load_u32(&g_jobs->queues[JOB_FINE].count) || atomic_load_u32(&g_jobs->queues[JOB_COARSE].count);
}

static void jobs_worker_main(void* data) {
    JobWorkerThread* self = (JobWorkerThread*)data;
    atomic_add_u32(&g_jobs->running, 1);
    while (!atomic_load_u32(&g_jobs->quit)) {
        if (jobs_try_run(self->index, 0)) continue;
        // Spin briefly before sleeping: fine jobs arrive in quick bursts.
        b32 found = 0;
        for (u32 spin = 0; spin < 256 && !found; ++spin) {
            cpu_relax();
            found = jobs_any_queued();
        }
        if (found) continue;
        atomic_add_u32(&g_jobs->sleeping, 1);
        if (jobs_any_queued() || atomic_load_u32(&g_jobs->quit)) {
            // Withdraw from sleeping unless a submitter already woke us, in
            // which case the semaphore holds a token for us to consume.
            u32 s = atomic_load_u32(&g_jobs->sleeping);
            b32 withdrawn = 0;
            while (s > 0) {
                u32 seen = atomic_cas_u32(&g_jobs->sleeping, s, s - 1);
                if (seen == s) { withdrawn = 1; break; }
                s = seen;
            }
            if (withdrawn) continue;
        }
        platform_semaphore_wait(&g_jobs->wake);
    }
}

static void jobs_wake_one(void) {
    u32 s = atomic_load_u32(&g_jobs->sleeping);
    while (s > 0) {
        u32 seen = atomic_cas_u32(&g_jobs->sleeping, s, s - 1);
        if (seen == s) {
            platform_semaphore_signal(&g_jobs->wake, 1);
            return;
        }
        s = seen;
    }
}

u32 jobs_init(Arena* permanent, u32 thread_count) {
    if (g_jobs) return g_jobs->thread_count;
    if (thread_count > JOBS_MAX_WORKERS - 1) thread_count = JOBS_MAX_WORKERS - 1;
    JobSystem* jobs = ARENA_PUSH_STRUCT(permanent, JobSystem);
    if (!jobs) return 0;
    for (u32 q = 0; q < JOB_PRIORITY_COUNT; ++q) {
        jobs->queues[q].jobs = ARENA_PUSH_ARRAY_NOZERO(permanent, Job, JOB_QUEUE_CAPACITY);
        if (!jobs->queues[q].jobs) return 0;
    }
    jobs->threads = ARENA_PUSH_ARRAY(permanent, JobWorkerThread, thread_count ? thread_count : 1);
    if (!jobs->threads) return 0;
    if (thread_count && !platform_semaphore_init(&jobs->wake)) thread_count = 0;
    g_jobs = jobs;
    u32 started = 0;
    for (u32 i = 0; i < thread_count; ++i) {
        jobs->threads[started].index = started + 1;
        if (!platform_thread_start(&jobs->threads[started].thread, jobs_worker_main, &jobs->threads[started])) break;
        ++started;
    }
    jobs->thread_count = started;
    // Wait until every worker runs so per-thread OS and runtime set-up has
    // happened before the first load, rather than being charged to it.
    while (atomic_load_u32(&jobs->running) < started) platform_yield();
    return started;
}

void jobs_shutdown(void) {
    if (!g_jobs) return;
    atomic_store_u32(&g_jobs->quit, 1);
    if (g_jobs->thread_count) platform_semaphore_signal(&g_jobs->wake, g_jobs->thread_count);
    for (u32 i = 0; i < g_jobs->thread_count; ++i) platform_thread_join(&g_jobs->threads[i].thread);
    if (g_jobs->thread_count) platform_semaphore_destroy(&g_jobs->wake);
    g_jobs = 0;
}

u32 jobs_worker_count(void) {
    return g_jobs ? g_jobs->thread_count + 1 : 1;
}

void jobs_submit(JobPriority priority, JobFn fn, void* data, JobCounter* counter, u32 worker) {
    Job job;
    job.fn = fn;
    job.data = data;
    job.counter = counter;
    if (counter) atomic_add_u32(&counter->pending, 1);
    if (g_jobs && g_jobs->thread_count && queue_push(&g_jobs->queues[priority], job)) {
        jobs_wake_one();
        return;
    }
    if (g_jobs) g_jobs->workers[worker].stats.inline_jobs += 1;
    job_run(job, worker, priority);
}

void jobs_wait(JobCounter* counter, u32 worker, b32 fine_only) {
    u32 idle = 0;
    while (atomic_load_u32(&counter->pending)) {
        if (g_jobs && jobs_try_run(worker, fine_only)) {
            idle = 0;
            continue;
        }
        if (++idle < 64) cpu_relax();
        else platform_yield();
    }
}

void jobs_reset_stats(void) {
    if (!g_jobs) return;
    for (u32 i = 0; i < JOBS_MAX_WORKERS; ++i) memset(&g_jobs->workers[i].stats, 0, sizeof(JobWorkerStats));
}

JobWorkerStats* jobs_stats(u32 worker) {
    return g_jobs && worker < JOBS_MAX_WORKERS ? &g_jobs->workers[worker].stats : 0;
}
