// git_publish.h - Create Git Repository: puts the open solution on GitHub.
//
// Like Visual Studio's Git > Create Git Repository, for the folder holding
// the solution:
//   1. Without a repository there, `git init` makes one (on a branch named
//      "main", as Visual Studio does).
//   2. While the branch has no commit yet, Visual Studio's .gitignore
//      (GitHub's VisualStudio.gitignore, plus this IDE's .jooballin cache) and a .gitattributes that
//      normalizes line endings are written next to it, unless the files are
//      there already, and every file is committed ("Add project files.").
//   3. GitHub makes the repository (POST /user/repos, as the signed in
//      account), with the name (the solution's by default), the description
//      and public or private as chosen.
//   4. It becomes the "origin" remote and the branch is pushed to it, with
//      its upstream set.
// A repository that has commits already gets steps 3 and 4: what is
// committed is pushed (Git Changes commits the rest). One that has an
// "origin" remote is refused: Push publishes to it.
//
// Signing in is Git's: `git credential fill` asks Git Credential Manager (the
// GitHub sign-in the Git menu shows) for github.com's token, which goes to
// curl on its standard input (curl -K -), never on a command line, and is
// wiped once the request is made. The API is reached with curl.exe, as the
// updater reaches it, so the HTTP and TLS stacks stay out of the IDE's
// process.
//
// The Git worker (git.h) runs it as GIT_OP_PUBLISH. This file has the parts
// that need no process: the request's text, the checks, the templates and
// the parsers of what Git and GitHub answer. Every parser takes untrusted
// text and is bounds checked. Platform independent and tested anywhere.
#pragma once

#include "base/arena.h"

#define GIT_PUBLISH_NAME_CAPACITY 128          // GitHub allows 100 characters
#define GIT_PUBLISH_DESCRIPTION_CAPACITY 352   // GitHub allows 350
#define GIT_PUBLISH_ACCOUNT_CAPACITY 64        // a GitHub login (39 characters at most)
#define GIT_PUBLISH_TOKEN_CAPACITY 256
#define GIT_PUBLISH_COMMIT_MESSAGE "Add project files."
#define GIT_PUBLISH_BRANCH "main"

struct GitPublish {
    b32  is_private;
    char account[GIT_PUBLISH_ACCOUNT_CAPACITY];          // the GitHub account, "" for Git Credential Manager's choice
    u32  account_len;
    char name[GIT_PUBLISH_NAME_CAPACITY];
    u32  name_len;
    char description[GIT_PUBLISH_DESCRIPTION_CAPACITY];  // may be empty
    u32  description_len;
};

// The request as the Git worker's argument: "private" or "public", the
// account, the name and the description, a line each. Returns its length
// (written to `out`, terminated); 0 when a field is not usable
// (git_publish_fields_check) or it does not fit.
u32  git_publish_format(const GitPublish* p, char* out, u32 capacity);
// Reads git_publish_format's text. Returns 0 (and leaves *out empty) when it
// is not one, or a field is not usable.
b32  git_publish_parse(String arg, GitPublish* out);

// Why the fields cannot make a repository, as a sentence for the user; null
// when they can. Names follow GitHub's rules: 1 to 100 letters, digits, '-',
// '_' and '.', and not "." or "..". The description is one line.
const char* git_publish_fields_check(String account, String name, String description);
// The repository name for a solution's name, as GitHub would make it: each
// run of characters GitHub does not allow becomes '-' ("My Game" is
// "My-Game"). Writes it to `out` (terminated) and returns its length; 0 when
// nothing usable is left.
u32  git_publish_default_name(String solution_name, char* out, u32 capacity);

// What step 2 writes when the files are missing.
String git_publish_gitignore(void);
String git_publish_gitattributes(void);

// What `git credential fill` reads: github.com over https, and the account
// when there is one. Returns its length; 0 when it does not fit or the
// account is not a GitHub login.
u32  git_publish_credential_input(String account, char* out, u32 capacity);
// The token in `git credential fill` output (its "password=" line), written
// to `out` (terminated). Returns its length; 0 when there is none, or it
// has characters a token cannot have.
u32  git_publish_credential_token(String output, char* out, u32 capacity);

// POST /user/repos' body: {"name":...,"description":...,"private":...}.
// Returns its length; 0 when it does not fit.
u32  git_publish_json(const GitPublish* p, char* out, u32 capacity);

// What GitHub answered. 201 is made: `url` gets the repository's clone URL
// (https://github.com/... only, so a damaged answer cannot point Git
// anywhere else) and `web` its page. Anything else: `message` says why, in
// GitHub's words when it gave some ("name already exists on this
// account"). `arena` holds decoded strings while it works (restored).
// Returns 1 when the repository was made.
b32  git_publish_response(Arena* arena, u32 status, String body, char* url, u32 url_capacity, char* web,
                          u32 web_capacity, char* message, u32 message_capacity);
