// git.h - the Git repository that holds the open solution, and GitHub sign-in.
//
// Like Visual Studio, the IDE notices when the solution is inside a Git
// repository (its folder or any folder above it has a .git directory, or a
// .git file naming one, as linked worktrees and submodules have) and shows
// the current branch. Everything shown is read straight from the repository's
// files, so it needs no Git installed and costs a few small reads: HEAD,
// the loose refs under refs/heads and refs/remotes, packed-refs (streamed,
// so a repository with many tags reads in constant memory) and config (the
// branch's upstream and the remotes).
//
// What changes the repository runs Git itself (`git`, on PATH, or the
// command in JOOBALLIN_GIT), with Visual Studio's Git menu's meanings:
// Fetch fetches every remote, Pull pulls the current branch's upstream,
// Push pushes it (a branch without an upstream is published to the push
// remote, "origin" when there is one), Sync pulls and then pushes, and
// choosing a branch switches to it (a remote branch makes a local branch
// that tracks it, or switches to the local branch of that name). Git runs
// without a terminal: a merge never opens an editor, and credentials come
// from Git's credential helper. Signing in to GitHub is Git Credential
// Manager's (`git credential-manager github login`, which comes with Git
// for Windows); the accounts it lists are the ones shown as signed in, and
// pushing and pulling use them.
//
// Starting a process is OS heap use the IDE keeps to what the user asks
// for: the automatic refreshes (a solution loads, the IDE becomes the active
// application) read files only. Git runs for the commands the user chooses,
// git status (how many commits to push and pull) after them and on Refresh,
// and Git Credential Manager once at start-up (who is signed in) and after
// signing in or out.
//
// Running Git waits on another process and on the network, so a GitWorker
// thread does it and the UI thread only posts: a newer post replaces a
// request that has not started (an automatic refresh never replaces a
// command the user chose). A command that runs can be cancelled. The worker
// reads the repository again after every command and keeps a copy of the
// newest state the UI takes when `notify` (called on the worker's thread)
// has run. Git's output goes to a fixed buffer the UI drains; output that
// does not fit is counted, not kept.
//
// Compare with Remote: the worker runs `git diff` between the working tree
// and the branch's remote branch (its upstream, else the branch of the same
// name on the push remote, as last fetched) into a fixed buffer, and splits
// it into files: path, status and the lines added and removed. The UI takes
// the list, and one file's text at a time. A diff larger than the buffer
// keeps the files that fit and says so; a file cut short is marked.
//
// Clone Repository: the worker runs `git clone` of a URL (a GitHub
// repository's address, or "owner/name" for one on github.com) into a
// folder the user names, which Git makes (with the folders above it) unless
// it is there and empty. Like every command it runs without a terminal and
// can be cancelled; a cancelled clone can leave part of the repository in
// the folder. Git's progress lines (the ones it rewrites in place) are not
// sent to the Output panel: the newest one is kept for the status bar.
//
// The worker also reads files for the UI (the open documents, again, after
// a command changed the working tree), so the UI never touches the disk.
//
// Everything is platform independent: the parsers and the command lines are
// tested anywhere.
#pragma once

#include "base/platform.h"

#define GIT_PATH_CAPACITY 4096
#define GIT_NAME_CAPACITY 256          // a branch, remote or account name
#define GIT_OID_CAPACITY 72            // a SHA-1 or SHA-256 object name in hex, terminated
#define GIT_MAX_BRANCHES 1024
#define GIT_NAMES_CAPACITY KB(64)      // the branch names, packed
#define GIT_MAX_REFS 8192              // refs read before branches are chosen
#define GIT_MAX_ACCOUNTS 8
#define GIT_MESSAGE_CAPACITY 1024
#define GIT_URL_CAPACITY 1024          // a repository's URL (and every op's argument)
#define GIT_PROGRESS_CAPACITY 128      // Git's newest progress line (Clone)
#define GIT_OUTPUT_CAPACITY KB(64)     // output waiting for the UI
#define GIT_MAX_ARGUMENTS 12
#define GIT_DIFF_CAPACITY MB(4)        // the text of a Compare with Remote diff
#define GIT_DIFF_MAX_FILES 4096
#define GIT_DIFF_PATHS_CAPACITY KB(256)
#define GIT_COMMAND_CAPACITY (2 * GIT_PATH_CAPACITY + GIT_URL_CAPACITY + 256)   // git, a URL and a folder
#define GIT_ARENA_SIZE MB(2)           // the worker's: refs (about 1.5 MB at GIT_MAX_REFS), then a file read for the UI
#define GIT_READ_MAX_BYTES MB(1)       // the largest file read for the UI
#define GIT_SCRATCH_SIZE KB(256)       // the worker's paths and directory listings (64 KB each on Windows)

// ---------------------------------------------------------------------------
// The repository and its state.

struct GitRepository {
    char work_tree[GIT_PATH_CAPACITY];   // the folder holding .git
    u32  work_tree_len;
    char git_dir[GIT_PATH_CAPACITY];     // .git, or the folder a .git file names (HEAD lives here)
    u32  git_dir_len;
    char common_dir[GIT_PATH_CAPACITY];  // refs, packed-refs and config: git_dir, or its commondir (linked worktrees)
    u32  common_dir_len;
};

enum GitBranchFlags {
    GIT_BRANCH_REMOTE = 1 << 0,          // refs/remotes/<remote>/<name>, named "<remote>/<name>"
    GIT_BRANCH_CURRENT = 1 << 1,         // the branch HEAD is on
};

struct GitState {
    b32  found;                          // the folder is in a repository
    GitRepository repo;
    char head[GIT_NAME_CAPACITY];        // the current branch, or the commit's first 7 digits when detached
    u32  head_len;
    b32  detached;
    char head_commit[GIT_OID_CAPACITY];  // the commit HEAD names ("" on a branch with no commit yet)
    u32  head_commit_len;
    char upstream_commit[GIT_OID_CAPACITY];   // the commit the upstream's remote branch names, as last fetched
    u32  upstream_commit_len;
    char upstream_remote[GIT_NAME_CAPACITY];   // branch.<head>.remote ("" without an upstream)
    u32  upstream_remote_len;
    char upstream_branch[GIT_NAME_CAPACITY];   // branch.<head>.merge without refs/heads/
    u32  upstream_branch_len;
    char push_remote[GIT_NAME_CAPACITY];       // where a branch without an upstream is published
    u32  push_remote_len;                      // ("origin" when it exists, else the first remote; "" without remotes)
    char remote_url[GIT_PATH_CAPACITY];        // the url of the upstream's remote, else of push_remote
    u32  remote_url_len;
    b32  github;                         // that url is on github.com
    // Branches: local ones first, then remote ones, each in name order.
    u32  branch_count;
    u32  branch_start[GIT_MAX_BRANCHES]; // into names
    u16  branch_len[GIT_MAX_BRANCHES];
    u8   branch_flags[GIT_MAX_BRANCHES]; // GitBranchFlags
    char names[GIT_NAMES_CAPACITY];
    u32  names_used;
    u32  dropped;                        // branches (or refs) that did not fit
    // From `git status` (status_known is 0 when Git did not run). Kept by
    // refreshes that run no Git while HEAD and the upstream stay where they
    // were.
    b32  status_known;
    u32  ahead;                          // commits to push
    u32  behind;                         // commits to pull
    u32  changes;                        // changed tracked files
};

inline String git_branch_name(const GitState* s, u32 i) {
    return i < s->branch_count ? str_make(s->names + s->branch_start[i], s->branch_len[i]) : str_make("", 0);
}

// Looks for the repository holding the folder `start` (absolute): `start`
// and each folder above it, the nearest first. `scratch` holds paths and the
// .git file while it looks. Returns 0 when there is none.
b32  git_find_repository(Arena* scratch, String start, GitRepository* out);

// Reads HEAD, the branches, packed-refs and config of `repo` into *out
// (which keeps `repo`; the git status fields are left unknown). `arena`
// holds the refs while they are sorted (and packed-refs' read buffer) and
// `scratch` paths and directory listings; both are restored. Returns 0 when HEAD cannot be read (no
// repository there any more). Damaged files give missing branches, never
// a failure to read the others.
b32  git_read_state(Arena* arena, Arena* scratch, const GitRepository* repo, GitState* out);

// The parsers git_read_state uses, for tests. Each takes a whole file.
// HEAD: "ref: refs/heads/main" or a commit.
void git_parse_head(String text, GitState* out);
// config: branch.<head>.remote/merge, the remotes and their urls.
void git_parse_config(String text, GitState* out);
// Whether `url` names a repository on github.com (https, ssh or scp-like).
b32  git_url_is_github(String url);

// Reads `git status --porcelain=v2 --branch` output, line by line: the
// "# branch.ab +A -B" header gives ahead/behind; every other line is a
// changed file.
void git_status_begin(GitState* out);
void git_status_line(String line, GitState* out);

// Reads `git credential-manager github list` output (one account per line):
// lines that are not a GitHub user name are skipped. Returns the count.
u32  git_parse_accounts(String output, char (*accounts)[GIT_NAME_CAPACITY], u32 capacity);

// Whether `name` can be passed to Git as a branch (git check-ref-format's
// rules, so a damaged or hostile ref cannot become an option or a path).
b32  git_branch_name_usable(String name);
// The branch named `name` (as listed), or INVALID_INDEX.
u32  git_find_branch(const GitState* s, String name);

// ---------------------------------------------------------------------------
// Commands.

enum GitOp {
    GIT_OP_NONE = 0,
    GIT_OP_REFRESH,      // read the repository's files again (runs no Git)
    GIT_OP_STATUS,       // the same, and git status (commits to push and pull)
    GIT_OP_FETCH,
    GIT_OP_PULL,
    GIT_OP_PUSH,
    GIT_OP_SYNC,         // pull, then push
    GIT_OP_SWITCH,       // the branch named by the argument
    GIT_OP_SIGN_IN,      // GitHub, through Git Credential Manager
    GIT_OP_SIGN_OUT,     // the account named by the argument
    GIT_OP_DIFF,         // Compare with Remote: the working tree against the remote branch
    GIT_OP_CLONE,        // the repository at the argument (a URL) into the target folder (git_worker_post_clone)
    GIT_OP_COUNT,
};

// The verb shown while an op runs ("Syncing"), or "".
const char* git_op_progress(u32 op);

// Why `op` cannot run on the repository in `s` with the argument `arg`, as
// a sentence for the user; null when it can.
const char* git_op_check(u32 op, const GitState* s, String arg);

// The arguments (after the git command) of step `step` of `op`, as slices
// of static text, `arg` and `s`. Returns their count; 0 when the op has no
// such step (or cannot run).
//   Fetch:    fetch --all --prune
//   Pull:     pull --no-edit
//   Push:     push, or push --set-upstream <push remote> <branch>
//   Sync:     pull --no-edit (with an upstream), then the push
//   Switch:   switch <branch>, or for "<remote>/<name>": switch <name> when a
//             local branch has that name, else switch --track <remote>/<name>
//   Sign in:  credential-manager github login
//   Sign out: credential-manager github logout <account>
//   Diff:     -c core.quotepath=false -c core.safecrlf=false diff
//             --no-color --no-ext-diff --no-textconv -M <remote branch> --
//   Clone:    none here (it needs its folder): git_clone_arguments
u32  git_op_arguments(u32 op, u32 step, const GitState* s, String arg, String* args, u32 capacity);

// ---------------------------------------------------------------------------
// Clone Repository.

// The URL Git is given for what the user typed (trimmed): an https, http,
// ssh, git or file URL, or an scp-like "user@host:path", as it is;
// "github.com/owner/name..." with https:// in front; "owner/name" as
// https://github.com/owner/name. Writes it, terminated, to `out` and returns
// its length; 0 when the text is none of those (or has spaces or control
// characters, starts with '-' so it could be taken for an option, or does
// not fit `capacity`).
u32  git_clone_url(String text, char* out, u32 capacity);
// The folder a clone of `url` goes into by default, like Git's own: the
// last part of its path without ".git" ("https://github.com/o/Game.git" is
// "Game"). Empty when that is not a usable folder name.
String git_clone_folder_name(String url);
// Why `url` (as typed) cannot be cloned into `target`, as a sentence for
// the user; null when it can. `target` must be an absolute path.
const char* git_clone_check(String url, String target);
// The arguments (after the git command) that clone `url` (a git_clone_url
// result) into `target`, as slices of static text and the two:
//   clone --progress --recurse-submodules -- <url> <target>
// Returns their count; 0 when git_clone_check refuses them.
u32  git_clone_arguments(String url, String target, String* args, u32 capacity);

// The git status command a refresh runs (no optional locks, so it never
// competes with the user's own Git for the index lock).
u32  git_status_arguments(String* args, u32 capacity);
// The command that lists the signed in GitHub accounts.
u32  git_accounts_arguments(String* args, u32 capacity);

// ---------------------------------------------------------------------------
// Compare with Remote.

enum GitDiffFlags {
    GIT_DIFF_ADDED = 1 << 0,     // a new file (only in the working tree)
    GIT_DIFF_DELETED = 1 << 1,   // only on the remote branch
    GIT_DIFF_RENAMED = 1 << 2,
    GIT_DIFF_BINARY = 1 << 3,    // Git shows no lines
    GIT_DIFF_CUT = 1 << 4,       // the buffer ended inside this file
};

// The files of a diff. Paths are packed in `paths`; each file's text is a
// range of the diff text the list was made from.
struct GitDiffList {
    char base[GIT_NAME_CAPACITY];       // the remote branch compared with ("origin/main")
    u32  base_len;
    u32  file_count;
    u32  dropped;                       // files that did not fit the list (or the text)
    b32  truncated;                     // the text did not fit GIT_DIFF_CAPACITY
    u32  total_adds;
    u32  total_dels;
    u32  path_start[GIT_DIFF_MAX_FILES];
    u16  path_len[GIT_DIFF_MAX_FILES];
    u32  text_start[GIT_DIFF_MAX_FILES];
    u32  text_len[GIT_DIFF_MAX_FILES];
    u32  adds[GIT_DIFF_MAX_FILES];
    u32  dels[GIT_DIFF_MAX_FILES];
    u8   flags[GIT_DIFF_MAX_FILES];     // GitDiffFlags
    char paths[GIT_DIFF_PATHS_CAPACITY];
    u32  paths_used;
};

inline String git_diff_path(const GitDiffList* d, u32 i) {
    return i < d->file_count ? str_make(d->paths + d->path_start[i], d->path_len[i]) : str_make("", 0);
}

// Splits `git diff` output into files (keeps `base`). `truncated` says the
// text was cut, so its last file is marked GIT_DIFF_CUT. Garbage gives fewer
// files, never a read outside the text.
void git_diff_parse(String text, b32 truncated, GitDiffList* out);

// The remote branch Compare with Remote uses: the upstream when it was
// fetched, else the current branch's name on the push remote. Returns its
// index in the branches, or INVALID_INDEX.
u32  git_diff_base(const GitState* s);

// ---------------------------------------------------------------------------
// The worker.

enum GitResult {
    GIT_RESULT_NONE = 0,
    GIT_RESULT_OK,
    GIT_RESULT_FAILED,      // Git ran and failed (its output says why)
    GIT_RESULT_REFUSED,     // the op could not run (git_op_check)
    GIT_RESULT_NO_GIT,      // Git could not be started
    GIT_RESULT_CANCELLED,
};

// What the worker reports besides the state.
struct GitReport {
    u32  op;                 // the op that finished last (GIT_OP_NONE before any)
    u32  code;               // its GitResult
    char message[GIT_MESSAGE_CAPACITY];   // a sentence saying how it went
    u32  tree_changes;       // counts the times HEAD moved (a command or another program changed the working tree)
    char accounts[GIT_MAX_ACCOUNTS][GIT_NAME_CAPACITY];   // signed in GitHub accounts
    u32  account_count;
    b32  accounts_known;     // Git Credential Manager answered
    u32  clones;             // counts the clones that succeeded
    char cloned[GIT_PATH_CAPACITY];   // the folder the last of them went into
};

struct GitWorker {
    PlatformThread    thread;
    PlatformSemaphore wake;
    volatile u32      quit;
    volatile u32      lock;
    void            (*notify)(void* user);
    void*             user;
    char              git[GIT_PATH_CAPACITY];   // the git command line prefix
    u32               git_len;

    // Under `lock`: the newest request.
    u32   request_op;
    char  request_folder[GIT_PATH_CAPACITY];
    u32   request_folder_len;
    char  request_arg[GIT_URL_CAPACITY];
    u32   request_arg_len;
    char  request_target[GIT_PATH_CAPACITY];   // Clone's folder
    u32   request_target_len;
    volatile u32 posted;     // the newest request's number (written under `lock`, read without it)
    volatile u32 taken;      // the number of the last request the thread took
    // Under `lock`: the newest file read request and its answer.
    char  read_request[GIT_PATH_CAPACITY];
    u32   read_request_len;
    u32   read_posted;
    u32   read_taken;
    char* read_text;         // GIT_READ_MAX_BYTES
    u32   read_len;
    b32   read_ok;
    u32   read_answered;     // the number of the request read_text answers

    // Under `lock`: what the UI takes.
    GitState  result;        // the newest state
    GitReport report;
    u32   version;           // changes with every new state or report
    char  output[GIT_OUTPUT_CAPACITY];
    u32   output_len;
    u32   output_dropped;    // bytes that did not fit since the UI last took the output
    char  progress[GIT_PROGRESS_CAPACITY];   // Git's newest progress line while Clone runs ("" otherwise)

    volatile u32 running_op; // GIT_OP_NONE while idle
    volatile u32 cancelled;  // requests up to this number are cancelled (waiting or running)
    // `process_lock` is held only to publish, kill or close the process, never
    // while it starts, so Cancel on the UI thread never waits for a start.
    volatile u32 process_lock;
    volatile u32 process_live;
    PlatformProcess process;

    // The thread's.
    GitState state;
    u32   request;           // the number of the request that runs
    b32   state_valid;
    b32   accounts_tried;    // the accounts were asked for once
    // Compare with Remote: the text is the worker's while diff_version is 0
    // (being made, or none); the UI reads it under `lock` otherwise.
    char*        diff_text;  // GIT_DIFF_CAPACITY
    u32          diff_text_len;
    b32          diff_truncated;
    GitDiffList  diff;
    volatile u32 diff_version;
    u32          diff_made;  // diffs made so far (the next version)
    char  out_last[512];     // the last line of output that was not empty
    u32   out_last_len;
    u32   capture;           // what the output lines feed (the worker's GitCapture)
    char  accounts[GIT_MAX_ACCOUNTS][GIT_NAME_CAPACITY];   // being read
    u32   account_count;
    char  line[GIT_COMMAND_CAPACITY];
    char  out_line[512];     // the output line being parsed
    u32   out_line_len;
    b32   out_cr;            // the last output byte was a carriage return
    char  folder[GIT_PATH_CAPACITY];
    char  arg[GIT_URL_CAPACITY];
    char  target[GIT_PATH_CAPACITY];
    Arena arena;             // GIT_ARENA_SIZE
    u8    scratch_block[GIT_SCRATCH_SIZE];
    Arena scratch;
    b32   started;
};

// The memory git_worker_init carves from its arena.
u64  git_worker_memory_required(void);
// Carves the worker's memory from `arena` and starts the thread (at
// start-up). `git` is the command that runs Git (empty: "git"). `notify`
// may be null.
b32  git_worker_init(GitWorker* w, Arena* arena, String git, void (*notify)(void* user), void* user);
void git_worker_shutdown(GitWorker* w);
// Posts an op on the repository holding `folder` (the solution's; empty
// for none: the state becomes "no repository"). GIT_OP_REFRESH does not
// replace a waiting op of another kind for the same folder. Returns 0 when it cannot be posted
// (GIT_OP_CLONE goes through git_worker_post_clone).
b32  git_worker_post(GitWorker* w, u32 op, String folder, String arg);
// Posts Clone: `url` (as typed) into `target` (absolute). `folder` is the
// solution's, as for git_worker_post: its repository is read again after.
b32  git_worker_post_clone(GitWorker* w, String folder, String url, String target);
// Copies Git's newest progress line (terminated) while Clone runs; returns
// its length, 0 when there is none.
u32  git_worker_take_progress(GitWorker* w, char* out, u32 capacity);
// Cancels the op that runs (ending its command and the rest of its steps)
// and the one waiting, which then does not run. Never waits for a process
// to start.
void git_worker_cancel(GitWorker* w);
// Whether an op runs or waits. Takes no lock (the UI asks every frame).
b32  git_worker_busy(GitWorker* w);
// Copies the newest state and report when they changed since `*version`
// (which is updated). Returns 1 when they did.
b32  git_worker_take(GitWorker* w, u32* version, GitState* state, GitReport* report);
// Moves the waiting output to `out` (at most `capacity` bytes, the rest
// stays) and says how many bytes were dropped since the last take.
u32  git_worker_take_output(GitWorker* w, char* out, u32 capacity, u32* dropped);
// Reads a file for the UI (a newer request replaces the one waiting).
// Returns the request's number, or 0 when it cannot be posted.
u32  git_worker_post_read(GitWorker* w, String path);
// Compare with Remote: copies the newest diff's file list when it changed
// since `*version` (updated). Returns 1 when it did.
b32  git_worker_take_diff(GitWorker* w, u32* version, GitDiffList* out);
// Calls `take` with the text of file `file` of diff `version` while the
// worker cannot change it. Returns 0 when that diff is gone (a newer one is
// being made) or there is no such file.
b32  git_worker_diff_text(GitWorker* w, u32 version, u32 file, void (*take)(void* user, String text), void* user);
// The answer to read request `request`: 1 once it is in, calling `take`
// with the text (*ok 0 when the file could not be read as text) while the
// worker cannot change it.
b32  git_worker_take_read(GitWorker* w, u32 request, void (*take)(void* user, String text, b32 ok), void* user);
