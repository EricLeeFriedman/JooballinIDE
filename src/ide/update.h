// update.h - the IDE updates itself from its GitHub releases, signs in to
// GitHub for that, and installs itself for the user.
//
// Every push to main makes a GitHub release tagged v<N> (N is the CI run
// number, also stamped into the exe) holding JooballinIDE.exe and
// latest.txt, a few "key value" lines:
//
//     version 123
//     commit 0123456789abcdef0123456789abcdef01234567
//     size 4567890
//     sha256 <64 hex digits>
//
// The repository is private, so every request carries a GitHub token. A
// check asks the API for the latest release (with the ETag of the last
// answer: "304 Not Modified" costs nothing against the rate limit), and when
// its version is newer than the running build's, downloads latest.txt, then
// the exe next to the running one as JooballinIDE.exe.new. The size and the
// SHA-256 must match latest.txt before anything moves; a bad download is
// deleted and tried again at the next check. Then the running exe is renamed
// to JooballinIDE.exe.old (Windows lets a running exe be renamed, not
// overwritten) and the new one takes its name. The IDE says an update is
// ready; it restarts on the new build only when the user asks.
//
// The first launch of a new build records a trial; once it has drawn its
// first frame it says so (UPDATE_OP_STARTED) and .old is deleted. A launch
// that finds the trial of its own version still recorded (the build crashed
// before its first frame) puts .old back, marks the version bad (it is
// never downloaded again) and starts the previous build (update_launch).
// Local builds (version 0) never download, install or roll back.
//
// Network access runs curl (curl.exe ships with Windows 10 1803 and later):
// a child process keeps the HTTP and TLS stacks' heap use out of the IDE.
// curl reads its whole configuration from standard input (curl -K -), so a
// token is never on a command line other processes can read, and it never
// touches the disk unencrypted. Tokens go to api.github.com and github.com
// only; redirects (asset downloads go to a signed URL on another host) are
// followed without the Authorization header, as curl does unless told
// otherwise (it never is).
//
// Signing in: a pasted fine-grained personal access token (Contents: Read on
// the repository), or GitHub's device flow when the build has a GitHub App
// client ID: the user enters a code shown by the IDE at
// github.com/login/device and the worker polls until it is approved, denied
// or expired. App tokens that expire are refreshed with their refresh token
// on a 401; when that fails the user is asked to sign in again. The token is
// kept encrypted for the Windows user (DPAPI) by a helper process (the IDE's
// own exe in a helper mode), so DPAPI's heap use stays out of this process
// too. A damaged or unreadable token file means signed out.
//
// Installing: a released build running from anywhere other than the install
// folder (%LOCALAPPDATA%\Programs\JooballinIDE) offers to copy itself there;
// the helper adds the Start menu shortcut. Per user: no administrator rights.
//
// Everything waits on the network, on processes or on the disk, so an
// UpdateWorker thread does it all, checks on its own schedule (on launch,
// then hourly or every minute, as chosen), and keeps the newest report for
// the UI, which only posts ops and takes the report.
//
// All parsers take untrusted text and are bounds checked: garbage means
// "no answer", never a read outside the text. Everything here is platform
// independent and tested anywhere.
#pragma once

#include "base/platform.h"
#include "base/sha256.h"

#define UPDATE_PATH_CAPACITY 4096
#define UPDATE_TOKEN_CAPACITY 256          // a GitHub token (ghp_, github_pat_, ghu_, ghr_ ...)
#define UPDATE_LOGIN_CAPACITY 64           // a GitHub login (at most 39 characters)
#define UPDATE_ETAG_CAPACITY 128
#define UPDATE_USER_CODE_CAPACITY 32       // the device flow's code ("ABCD-1234")
#define UPDATE_DEVICE_CODE_CAPACITY 128
#define UPDATE_COMMIT_CAPACITY 72
#define UPDATE_MESSAGE_CAPACITY 512
#define UPDATE_NAME_CAPACITY 256           // "owner/name", a client ID
#define UPDATE_RESPONSE_CAPACITY KB(256)   // the largest API answer kept
#define UPDATE_CONFIG_CAPACITY KB(8)       // curl's configuration
#define UPDATE_FILE_BUFFER KB(64)          // hashing and copying
#define UPDATE_MAX_EXE_SIZE MB(256)
#define UPDATE_SCRATCH_SIZE KB(256)        // the worker's paths
#define UPDATE_JSON_MAX_DEPTH 32

// ---------------------------------------------------------------------------
// latest.txt.

struct UpdateManifest {
    u32  version;
    u64  size;
    u8   sha256[SHA256_DIGEST_SIZE];
    char commit[UPDATE_COMMIT_CAPACITY];   // "" when not given
    u32  commit_len;
};

// Reads latest.txt. Returns 0 unless the version (above 0), the size (above
// 0, at most UPDATE_MAX_EXE_SIZE) and the hash (64 hex digits) are all there.
// Unknown keys are ignored.
b32 update_parse_manifest(String text, UpdateManifest* out);

// ---------------------------------------------------------------------------
// JSON: just enough for GitHub's answers. update_json_walk calls `fn` for
// every scalar value and every object's start and end:
//   depth   1 for the root object's members, one more for each level
//   parent  the key of the object holding the member ("" at the root); an
//           array's elements take the array's key as their key
//   kind    UpdateJsonKind
//   value   a string's raw text between the quotes (escapes kept), a number
//           or literal's text, "" for objects
// Returns 0 for malformed JSON or nesting deeper than UPDATE_JSON_MAX_DEPTH
// (what was visited before stays visited).

enum UpdateJsonKind {
    UPDATE_JSON_STRING = 1,
    UPDATE_JSON_NUMBER,
    UPDATE_JSON_LITERAL,        // true, false, null
    UPDATE_JSON_OBJECT_BEGIN,
    UPDATE_JSON_OBJECT_END,
};

typedef void (*UpdateJsonFn)(void* user, u32 depth, String parent, String key, u32 kind, String value);
b32 update_json_walk(String json, UpdateJsonFn fn, void* user);

// The root object's member `key` as a string without escapes (a value with
// escapes, or longer than capacity - 1, is refused). Terminated.
b32 update_json_string(String json, String key, char* out, u32 capacity, u32* length);
// The root object's member `key` as a non-negative integer.
b32 update_json_number(String json, String key, u64* out);

// The latest release: its version (tag "v<N>") and the assets the updater
// needs, by their GitHub asset IDs.
struct UpdateRelease {
    u32 version;
    u64 exe_asset;           // 0 when missing
    u64 exe_size;
    u64 manifest_asset;      // latest.txt; 0 when missing
};
b32 update_parse_release(String json, String exe_name, UpdateRelease* out);

// ---------------------------------------------------------------------------
// HTTP, as curl prints it with `include`: one or more header blocks (a
// proxy's CONNECT answer, redirects), then the body.

struct UpdateHttp {
    u32    status;           // of the last header block
    String etag;             // the last block's ETag ("" when none)
    String body;
};
b32 update_parse_http(String text, UpdateHttp* out);

// ---------------------------------------------------------------------------
// curl's configuration.

struct UpdateRequest {
    String url;              // https only
    String token;            // "" for none (sent as Authorization: Bearer)
    String accept;           // the Accept header, "" for curl's
    String etag;             // If-None-Match, "" for none
    String form;             // POST body (application/x-www-form-urlencoded), "" for GET
    String json;             // POST body (application/json, sent as it is), "" for none; not with `form`
    String output;           // a file the body goes to (then only the status code is printed), "" for stdout
    b32    follow;           // follow redirects (https only, credentials dropped)
    b32    github_api;       // the GitHub API's Accept and version headers
    u64    max_size;         // the largest body accepted, 0 for no limit
    u32    max_seconds;      // the whole transfer's limit
};
// Writes the configuration curl reads with -K -: every value quoted, every
// value checked (no line breaks or control characters, so nothing can add a
// header or an option). Returns 0 when something is not acceptable or it
// does not fit.
b32 update_curl_config(const UpdateRequest* r, char* out, u32 capacity, u32* length);

// Checks for values that end up in requests and files.
b32 update_token_usable(String token);           // [A-Za-z0-9_], 1..255
b32 update_repository_usable(String repository); // owner/name
b32 update_client_id_usable(String id);          // [A-Za-z0-9._-]
b32 update_login_usable(String login);           // GitHub's rules: [A-Za-z0-9-], 1..39

// ---------------------------------------------------------------------------
// The token file's text (encrypted by the helper): "key value" lines.

struct UpdateToken {
    char token[UPDATE_TOKEN_CAPACITY];
    u32  token_len;
    char refresh[UPDATE_TOKEN_CAPACITY];    // a GitHub App's refresh token, "" for none
    u32  refresh_len;
    char login[UPDATE_LOGIN_CAPACITY];      // who signed in ("" until known)
    u32  login_len;
};
// Returns 0 (and leaves *out empty) without a usable token.
b32 update_token_parse(String text, UpdateToken* out);
u32 update_token_format(const UpdateToken* t, char* out, u32 capacity);

// ---------------------------------------------------------------------------
// The updater's own file (update.txt in the data folder): settings and the
// state that crosses launches.

enum UpdateFrequency {
    UPDATE_FREQUENCY_MANUAL = 0,   // only Help > Check for Updates
    UPDATE_FREQUENCY_LAUNCH,       // on launch
    UPDATE_FREQUENCY_HOURLY,       // on launch, then every hour (the default)
    UPDATE_FREQUENCY_MINUTE,       // on launch, then every minute
    UPDATE_FREQUENCY_COUNT,
};

struct UpdateSettings {
    u32 frequency;           // UpdateFrequency
    u32 trial;               // the build on trial (launched, not yet started), 0 for none
    u32 bad;                 // a build that did not start: never downloaded again
    b32 install_declined;    // "Don't ask again" to installing
};
void update_settings_default(UpdateSettings* out);
// Unknown keys and bad values are ignored (the defaults stay).
void update_settings_parse(String text, UpdateSettings* out);
u32  update_settings_format(const UpdateSettings* s, char* out, u32 capacity);
// The interval between automatic checks in milliseconds, 0 for none.
u32  update_frequency_interval_ms(u32 frequency);
// Whether frequency checks on launch.
b32  update_frequency_on_launch(u32 frequency);

// What a launch does about a previous update (see update_launch).
enum UpdateLaunch {
    UPDATE_LAUNCH_NONE = 0,
    UPDATE_LAUNCH_TRIAL,         // a new build's first launch: the trial is recorded
    UPDATE_LAUNCH_ROLL_BACK,     // the build did not start last time: put the previous one back
};
// The decision alone: `old_exists` says <exe>.old is there.
u32 update_launch_action(u32 version, const UpdateSettings* s, b32 old_exists);

// The updater's files.
String update_settings_path(Arena* arena, String data_dir);
String update_token_path(Arena* arena, String data_dir);
// <exe> + suffix (".new", ".old", ".bad").
String update_sibling_path(Arena* arena, String exe, const char* suffix);

// Called first thing at launch by a released build (version > 0): records
// the trial of a new build, or rolls back to the previous build when this
// one's trial is still recorded. After UPDATE_LAUNCH_ROLL_BACK the previous
// build is at `exe` again: the caller starts it and exits. `scratch` holds
// paths and files while it works.
u32 update_launch(Arena* scratch, String exe, String data_dir, u32 version);

// Reads and writes update.txt (written whole through a temporary file).
b32 update_settings_load(Arena* scratch, String data_dir, UpdateSettings* out);
b32 update_settings_save(Arena* scratch, String data_dir, const UpdateSettings* s);

// SHA-256 and size of a file, in pieces through `buffer`.
b32 update_hash_file(Arena* scratch, String path, u8* buffer, u32 buffer_size, u8 digest[SHA256_DIGEST_SIZE],
                     u64* size);

// ---------------------------------------------------------------------------
// The worker.

enum UpdateStatus {
    UPDATE_STATUS_STARTING = 0,  // the settings and the token are being read
    UPDATE_STATUS_SIGNED_OUT,    // no usable token: "Sign in to get updates"
    UPDATE_STATUS_SIGNING_IN,    // the device flow waits for the code to be entered
    UPDATE_STATUS_IDLE,          // up to date (or not checked yet)
    UPDATE_STATUS_CHECKING,
    UPDATE_STATUS_DOWNLOADING,
    UPDATE_STATUS_READY,         // a newer build is in place: restart to apply
    UPDATE_STATUS_INSTALLING,
    UPDATE_STATUS_FAILED,        // the last check or op failed (the message says why)
};

enum UpdateOp {
    UPDATE_OP_CHECK = 0,         // check now (Help > Check for Updates)
    UPDATE_OP_SET_TOKEN,         // sign in with the token posted with it
    UPDATE_OP_DEVICE_START,      // sign in with the device flow
    UPDATE_OP_DEVICE_CANCEL,
    UPDATE_OP_SIGN_OUT,          // forget the token (deletes its file)
    UPDATE_OP_STARTED,           // this build drew its first frame
    UPDATE_OP_FREQUENCY,         // the frequency posted with it
    UPDATE_OP_INSTALL,           // copy the exe to the install folder, add the shortcut
    UPDATE_OP_DECLINE_INSTALL,   // never offer installing again
    UPDATE_OP_RESTART,           // start the new (or installed) build with the argument posted with it
    UPDATE_OP_OPEN_PAGE,         // open github.com/login/device in the browser
    UPDATE_OP_COUNT,
};

struct UpdateConfig {
    u32    version;              // the running build's, 0 for a local build
    String repository;           // "owner/name"
    String client_id;            // a GitHub App's, "" for no device flow
    String curl;                 // command line prefix that runs curl
    String helper;               // command line prefix of the token and shortcut helper
    String browser;              // command line prefix that opens a URL ("" for none)
    String exe;                  // the running exe
    String exe_name;             // the release's asset ("JooballinIDE.exe")
    String data_dir;             // update.txt and the token file
    String install_dir;          // where installing copies the exe ("" for no installing)
    String shortcut;             // the Start menu shortcut installing adds
    String api;                  // "https://api.github.com" (tests point it elsewhere)
    String web;                  // "https://github.com"
};

// What the UI shows. Taken whole.
struct UpdateReport {
    u32  status;                 // UpdateStatus
    b32  signed_in;
    char login[UPDATE_LOGIN_CAPACITY];       // who ("" while unknown)
    u32  latest;                 // the newest released version seen (0: none yet)
    u32  ready;                  // the version put in place (status READY)
    char user_code[UPDATE_USER_CODE_CAPACITY];   // to enter at github.com/login/device ("" when none)
    char message[UPDATE_MESSAGE_CAPACITY];   // how the last op or check went
    u32  frequency;
    b32  device_flow;            // signing in with the browser is possible
    b32  installed;              // runs from the install folder
    b32  offer_install;          // a released build outside it that was not declined
    b32  install_done;           // installing finished: restart runs the installed copy
    b32  restarted;              // the restart's process started: exit now
    u32  op_count;               // ops finished so far (tests wait on it)
};

struct UpdateWorker {
    PlatformThread    thread;
    PlatformSemaphore wake;
    volatile u32      quit;
    volatile u32      lock;
    void            (*notify)(void* user);
    void*             user;

    // Under `lock`: what the UI posted (a bit per UpdateOp) and their arguments.
    u32   pending;
    char  post_token[UPDATE_TOKEN_CAPACITY];
    u32   post_token_len;
    u32   post_frequency;
    char  post_restart[UPDATE_PATH_CAPACITY];
    u32   post_restart_len;
    // Under `lock`: the report the UI takes.
    UpdateReport shared;
    u32   version;               // changes with every new report

    // The thread's.
    UpdateReport report;
    UpdateSettings settings;
    UpdateToken token;
    char  repository[UPDATE_NAME_CAPACITY];
    char  client_id[UPDATE_NAME_CAPACITY];
    char  curl[UPDATE_PATH_CAPACITY];
    char  helper[UPDATE_PATH_CAPACITY];
    char  browser[UPDATE_PATH_CAPACITY];
    char  exe[UPDATE_PATH_CAPACITY];
    char  exe_name[UPDATE_NAME_CAPACITY];
    char  data_dir[UPDATE_PATH_CAPACITY];
    char  install_dir[UPDATE_PATH_CAPACITY];
    char  shortcut[UPDATE_PATH_CAPACITY];
    char  api[UPDATE_NAME_CAPACITY];
    char  web[UPDATE_NAME_CAPACITY];
    u32   build;                 // the running build's version
    char  etag[UPDATE_ETAG_CAPACITY];   // of the last 200 answer about the latest release
    u32   etag_len;
    UpdateRelease release;       // that answer
    char  device_code[UPDATE_DEVICE_CODE_CAPACITY];
    u32   device_code_len;
    u32   device_interval_ms;
    u64   device_next;           // ticks: the next poll
    u64   device_deadline;       // ticks: the code expires
    u64   next_check;            // ticks: the next automatic check, 0 for none
    b32   loaded;
    char  restart_target[UPDATE_PATH_CAPACITY];   // what RESTART starts ("" for exe)
    char* response;              // UPDATE_RESPONSE_CAPACITY
    u32   response_len;
    b32   response_cut;          // the answer did not fit
    u8*   file_buffer;           // UPDATE_FILE_BUFFER
    char  config[UPDATE_CONFIG_CAPACITY];
    char  line[2 * UPDATE_PATH_CAPACITY + 64];
    volatile u32 process_live;
    PlatformProcess process;
    u8    scratch_block[UPDATE_SCRATCH_SIZE];
    Arena scratch;
    b32   started;
};

// The memory update_worker_init carves from its arena.
u64  update_worker_memory_required(void);
// Copies `config`, carves its buffers and starts the thread (at start-up),
// which reads the settings and the token, then checks when the frequency
// says so. `notify` (may be null) runs on the worker's thread whenever the
// report changes.
b32  update_worker_init(UpdateWorker* w, Arena* arena, const UpdateConfig* config, void (*notify)(void* user),
                        void* user);
void update_worker_shutdown(UpdateWorker* w);
// Posts an op. `arg` is the token (SET_TOKEN), the frequency as a digit
// (FREQUENCY) or the command line argument (RESTART); ignored otherwise.
// Ops of different kinds never replace each other; the same op posted twice
// runs once with the newer argument. Returns 0 when it cannot be posted.
b32  update_worker_post(UpdateWorker* w, u32 op, String arg);
// Copies the newest report when it changed since `*version` (updated).
b32  update_worker_take(UpdateWorker* w, u32* version, UpdateReport* out);
