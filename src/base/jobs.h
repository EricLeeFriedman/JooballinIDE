// jobs.h - a fixed pool of worker threads fed by two lock-protected rings.
//
// The pool is created once at start-up; its queues live in the permanent
// arena, so submitting work never allocates. Every participating thread has a
// worker index: pool threads are 1..N and the (single) thread that submits
// and waits is 0. Jobs receive the index of the worker running them so they
// can use per-worker memory without thread local storage.
//
// Two priorities exist. FINE jobs are small (one directory listing) and are
// what a waiting thread helps with; COARSE jobs are big units (one project).
// Idle workers always prefer fine jobs, which keeps the wait of a coarse job
// on its own fine jobs short. When the pool was never started, or a queue is
// full, jobs simply run inline on the submitting thread.
#pragma once

#include "base/arena.h"

#define JOBS_MAX_WORKERS 64

typedef void (*JobFn)(void* data, u32 worker);

enum JobPriority {
    JOB_FINE = 0,
    JOB_COARSE,
    JOB_PRIORITY_COUNT,
};

// Number of jobs submitted against the counter that have not finished yet.
struct JobCounter {
    volatile u32 pending;
};

struct JobWorkerStats {
    u64 busy_ticks;
    u32 jobs[JOB_PRIORITY_COUNT];
    u32 inline_jobs;   // jobs run inline because a queue was full
};

// Starts `thread_count` pool threads (0 = run everything inline). Returns the
// number of threads actually started.
u32  jobs_init(Arena* permanent, u32 thread_count);
void jobs_shutdown(void);
// Total participants including worker 0 (always >= 1).
u32  jobs_worker_count(void);

void jobs_submit(JobPriority priority, JobFn fn, void* data, JobCounter* counter, u32 worker);
// Runs queued jobs while waiting for `counter` to reach zero. A job waiting on
// its own sub-jobs must pass fine_only = 1 so it never starts another coarse
// job underneath itself.
void jobs_wait(JobCounter* counter, u32 worker, b32 fine_only);

// Per-worker statistics, reset with jobs_reset_stats (not thread safe: call
// only while no jobs are running).
void            jobs_reset_stats(void);
JobWorkerStats* jobs_stats(u32 worker);
