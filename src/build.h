#pragma once

#include "solution.h"

struct BuildTarget {
    u32 project;
    String configuration;
    String platform;
    b32 runnable; // metadata candidate; Run verifies evaluated MSBuild properties
};

struct BuildTargets {
    BuildTarget* targets;
    u32 count;
    b32 truncated;
};

// Called on the loader, after project metadata is merged. Strings borrow the
// solution model lifetime; storage is bounded and reclaimed with that model.
b32 build_targets_collect(const Solution* sol, Arena* model, BuildTargets* out, u32 capacity);

// Reject shell metacharacters rather than trying to escape multiple cmd/MSBuild
// parsing layers. Used for paths and property values before any command is sent.
b32 build_command_value_safe(String value);

struct BuildExecutor;
// Startup only: reserves fixed storage and creates the shell, pipes, job, event
// and worker. Runtime submit/poll never create processes, threads or buffers.
BuildExecutor* build_executor_init(Arena* permanent);
void build_executor_shutdown(BuildExecutor* executor);
// Copies a bounded command snapshot; retains no pointers into the solution.
// Returns false for an unsafe/oversized command, unavailable tools or busy worker.
b32 build_executor_submit(BuildExecutor* executor, const Solution* sol, const BuildTarget* target, b32 run);
// Nonblocking, bounded UTF-8 log snapshot. Returns true only for a new snapshot.
// busy/success are always set when the snapshot lock can be obtained.
b32 build_executor_poll(BuildExecutor* executor, char* out, u32 capacity, b32* busy, b32* success);
