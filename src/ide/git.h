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
// Git Changes (Visual Studio's window of that name): the worker lists what
// differs from HEAD, staged or not, with `git status` and the text of each
// file's change with `git diff HEAD` (an untracked file's text is read and
// shown as all added, without running Git). Like Compare with Remote it is
// a file list and one file's text at a time, in a buffer of its own. The
// user stages and unstages files (one, or all), undoes a file's changes (a
// tracked file goes back to HEAD, staged and in the working tree; an
// untracked one is deleted), and commits what is staged, or every change
// when nothing is. Each of those lists the changes again when it is done.
// While the window is open the UI also lists them again when it saves a
// document or becomes the active application (seeing the changes is what
// the user asked for by opening it); that never replaces a command waiting
// to run. Paths go to Git as literal paths, after "--", so a file's name is
// never taken for an option or a pattern.
//
// Create Git Repository (git_publish.h): the worker makes a repository for
// the solution's folder when there is none, commits it with Visual Studio's
// .gitignore, has GitHub make the repository (through curl, with Git
// Credential Manager's sign-in) and pushes to it.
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
#define GIT_URL_CAPACITY 1024          // a repository's URL
#define GIT_ARG_CAPACITY (2 * GIT_PATH_CAPACITY + 16)   // an op's argument: a URL, a commit message or a file's paths
#define GIT_PROGRESS_CAPACITY 128      // Git's newest progress line (Clone)
#define GIT_OUTPUT_CAPACITY KB(64)     // output waiting for the UI
#define GIT_MAX_ARGUMENTS 12
#define GIT_DIFF_CAPACITY MB(4)        // the text of a Compare with Remote diff
#define GIT_DIFF_MAX_FILES 4096
#define GIT_DIFF_PATHS_CAPACITY KB(256)
#define GIT_COMMAND_CAPACITY (GIT_PATH_CAPACITY + 2 * GIT_ARG_CAPACITY + 512)   // git and its arguments, quoted
#define GIT_STATUS_CAPACITY KB(512)    // Git Changes' git status output
#define GIT_UNTRACKED_MAX_BYTES KB(256)   // an untracked file larger than this shows no text
#define GIT_COMMIT_MESSAGE_CAPACITY 1024
#define GIT_ARENA_SIZE MB(2)           // the worker's: refs (about 1.5 MB at GIT_MAX_REFS), then a file read for the UI
#define GIT_READ_MAX_BYTES MB(1)       // the largest file read for the UI
#define GIT_SCRATCH_SIZE KB(256)       // the worker's paths and directory listings (64 KB each on Windows)
// What git_worker_init carves from its arena (git_worker_memory_required).
#define GIT_WORKER_MEMORY (GIT_ARENA_SIZE + GIT_READ_MAX_BYTES + 2 * GIT_DIFF_CAPACITY + GIT_STATUS_CAPACITY + 5 * 64)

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
    // Git Changes. Stage, Unstage and Undo take git_change_arg's argument
    // (Stage and Unstage: empty for every file); the commits a message.
    GIT_OP_CHANGES,      // list the changes (git status, git diff HEAD)
    GIT_OP_STAGE,
    GIT_OP_UNSTAGE,
    GIT_OP_UNDO,         // undo a file's changes: back to HEAD, or deleted when untracked
    GIT_OP_COMMIT,       // commit what is staged
    GIT_OP_COMMIT_ALL,   // stage every change, then commit
    GIT_OP_PUBLISH,      // Create Git Repository: the argument is git_publish_format's text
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
//   Changes:  --no-optional-locks -c core.quotepath=false status
//             --porcelain=v1 -z --untracked-files=all, then (with a commit)
//             -c core.quotepath=false -c core.safecrlf=false diff --no-color
//             --no-ext-diff --no-textconv -M HEAD --
//   Stage:    --literal-pathspecs add --all -- <paths> (no paths: every file)
//   Unstage:  --literal-pathspecs reset -q -- <paths> (no paths: every file)
//   Undo:     --literal-pathspecs restore --source=HEAD --staged --worktree --
//             <tracked paths>, then --literal-pathspecs clean -f -q --
//             <untracked paths>
//   Commit:   commit -m <message>; Commit All: add --all first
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
    GIT_DIFF_DELETED = 1 << 1,   // only on the remote branch (or in HEAD)
    GIT_DIFF_RENAMED = 1 << 2,
    GIT_DIFF_BINARY = 1 << 3,    // Git shows no lines
    GIT_DIFF_CUT = 1 << 4,       // the buffer ended inside this file
    // Git Changes only.
    GIT_DIFF_UNTRACKED = 1 << 5, // not known to Git yet
    GIT_DIFF_STAGED = 1 << 6,    // the index differs from HEAD
    GIT_DIFF_UNSTAGED = 1 << 7,  // the working tree differs from the index (or the file is untracked)
    GIT_DIFF_CONFLICT = 1 << 8,  // unmerged
};

// The files of a diff. Paths are packed in `paths`; each file's text is a
// range of the diff text the list was made from (empty for a Git Changes
// file the diff does not show).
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
    u16  flags[GIT_DIFF_MAX_FILES];     // GitDiffFlags
    u32  orig_start[GIT_DIFF_MAX_FILES]; // Git Changes: a rename's old path, into paths
    u16  orig_len[GIT_DIFF_MAX_FILES];   // (0 otherwise)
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

inline String git_diff_orig_path(const GitDiffList* d, u32 i) {
    return i < d->file_count ? str_make(d->paths + d->orig_start[i], d->orig_len[i]) : str_make("", 0);
}

// Git Changes: makes `out` from `git status --porcelain=v1 -z` output and
// the diff text (git diff HEAD, and the untracked files' diffs after it).
// Each file of the diff gets the status's flags; a file in the status that
// is not in the diff (a branch with no commit yet runs no diff) is listed
// after them with no text. `arena` holds a table while it works (restored).
// Garbage gives fewer files, never a read outside the texts.
void git_changes_make(Arena* arena, String status, b32 status_truncated, String diff, b32 diff_truncated,
                      GitDiffList* out);
// Calls `visit` with each untracked path in `git status --porcelain=v1 -z`
// output, in order.
void git_status_untracked(String status, void (*visit)(void* user, String path), void* user);
// Writes a diff that shows the untracked file `path` as added: its lines
// when `readable` (`text` is its UTF-8 text), else "Binary files ...".
// Returns the bytes written; 0 when it does not fit `capacity`.
u32  git_untracked_diff(String path, String text, b32 readable, char* out, u32 capacity);
// The argument of Stage, Unstage and Undo for file `i` of a Git Changes
// list: its path (and a rename's old path), a line each, after "T "
// (tracked) or "U " (untracked). Writes it to `out` and returns its length;
// 0 when there is no such file or it does not fit.
u32  git_change_arg(const GitDiffList* d, u32 i, char* out, u32 capacity);
// Whether the Git Changes list has a staged file (Commit commits those;
// without one Commit All commits every change).
b32  git_changes_any_staged(const GitDiffList* d);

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
    u32  publishes;          // counts the repositories Create Git Repository made on GitHub
    char published[GIT_URL_CAPACITY];   // the last one's page (https://github.com/owner/name)
};

// The diffs the worker makes, each with its own text.
enum GitDiffSlotKind {
    GIT_DIFF_REMOTE = 0,     // Compare with Remote
    GIT_DIFF_CHANGES,        // Git Changes
    GIT_DIFF_SLOTS,
};

struct GitDiffSlot {
    char*        text;       // GIT_DIFF_CAPACITY
    u32          text_len;
    b32          truncated;
    GitDiffList  list;
    volatile u32 version;
    u32          made;       // diffs made so far (the next version)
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
    char              curl[GIT_PATH_CAPACITY];  // the curl command line prefix (Create Git Repository)
    u32               curl_len;

    // Under `lock`: the newest request.
    u32   request_op;
    char  request_folder[GIT_PATH_CAPACITY];
    u32   request_folder_len;
    char  request_arg[GIT_ARG_CAPACITY];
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
    // Compare with Remote and Git Changes: a slot's text is the worker's
    // while its version is 0 (being made, or none); the UI reads it under
    // `lock` otherwise.
    GitDiffSlot  diffs[GIT_DIFF_SLOTS];
    char* status_text;       // Git Changes' git status output (GIT_STATUS_CAPACITY)
    u32   status_len;
    b32   status_truncated;
    char  secret[2048];      // git credential fill's output (wiped after use)
    u32   secret_len;
    char  config[8192];      // curl's configuration, with the token (wiped after use)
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
    char  arg[GIT_ARG_CAPACITY];
    char  target[GIT_PATH_CAPACITY];
    Arena arena;             // GIT_ARENA_SIZE
    u8    scratch_block[GIT_SCRATCH_SIZE];
    Arena scratch;
    b32   started;
};

// The memory git_worker_init carves from its arena.
u64  git_worker_memory_required(void);
// Carves the worker's memory from `arena` and starts the thread (at
// start-up). `git` is the command that runs Git (empty: "git"), `curl` the
// one that runs curl (empty: "curl"). `notify` may be null.
b32  git_worker_init(GitWorker* w, Arena* arena, String git, String curl, void (*notify)(void* user), void* user);
void git_worker_shutdown(GitWorker* w);
// Posts an op on the repository holding `folder` (the solution's; empty
// for none: the state becomes "no repository"). GIT_OP_REFRESH does not
// replace a waiting op of another kind for the same folder, nor
// GIT_OP_CHANGES one other than a refresh. Returns 0 when it cannot be posted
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
// Copies the newest file list of diff `slot` (GitDiffSlotKind) when it
// changed since `*version` (updated). Returns 1 when it did.
b32  git_worker_take_diff(GitWorker* w, u32 slot, u32* version, GitDiffList* out);
// Calls `take` with the text of file `file` of diff `version` in `slot`
// while the worker cannot change it. Returns 0 when that diff is gone (a
// newer one is being made) or there is no such file.
b32  git_worker_diff_text(GitWorker* w, u32 slot, u32 version, u32 file, void (*take)(void* user, String text),
                          void* user);
// The answer to read request `request`: 1 once it is in, calling `take`
// with the text (*ok 0 when the file could not be read as text) while the
// worker cannot change it.
b32  git_worker_take_read(GitWorker* w, u32 request, void (*take)(void* user, String text, b32 ok), void* user);
