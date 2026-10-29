// tests.h - what the core test files share: the CHECK macros, fixtures,
// helpers and each file's entry point.
//
// The tests describe what the product must do (open .sln/.slnx files and show
// everything a Solution Explorer would show, using only up-front memory, and
// never crash on bad input), not how the current code happens to work.
//
// The tests of each area live in tests_<area>.cpp, which ends with
// run_<area>_tests(): it runs that file's tests in order. A new test goes in
// its area's file and into that file's run_<area>_tests. tests.cpp holds
// main(), which runs every area, and the helpers declared below, which more
// than one area uses. Helpers only one area uses stay static in its file.
#pragma once

#include <stdio.h>
#include <stdlib.h>
#if defined(_WIN32)
#include <direct.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/utime.h>
#else
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#endif

#include "arena.h"
#include "exclusions.h"
#include "hash.h"
#include "jobs.h"
#include "memory.h"
#include "platform.h"
#include "search.h"
#include "solution.h"
#include "symbols.h"
#include "syntax.h"
#include "text.h"
#include "tree.h"
#include "xml.h"
#include "explorer.h"
#include "workspace.h"
#include "finder.h"
#include "editor.h"
#include "symbol_colors.h"
#include "completion.h"
#include "dock.h"
#include "build.h"
#include "debugger.h"
#include "scaffold.h"
#include "dotnet.h"
#include "draw.h"
#include "reveal.h"
#include "terminal.h"
#include "watch.h"

extern int g_checks;

extern int g_failures;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        ++g_checks;                                                                   \
        if (!(cond)) {                                                                \
            ++g_failures;                                                             \
            printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                             \
    } while (0)

#define CHECK_STR(actual, expected)                                                   \
    do {                                                                              \
        ++g_checks;                                                                   \
        String a_ = (actual);                                                         \
        String e_ = STR(expected);                                                    \
        if (a_ != e_) {                                                               \
            ++g_failures;                                                             \
            printf("%s:%d: CHECK_STR failed: %s == \"%.*s\", expected \"%s\"\n",      \
                   __FILE__, __LINE__, #actual, (int)a_.len, a_.data, expected);      \
        }                                                                             \
    } while (0)

MemoryBudget test_budget(void);

SolutionCapacity test_capacity(void);

String data_path(Arena* arena, const char* rel);

struct Fixture {
    Memory   memory;
    Solution sol;
};

b32 fixture_begin(Fixture* f, SolutionCapacity capacity);

u32 find_project(Solution* sol, const char* name);

b32 test_make_directory(const char* path);

void test_remove_directory(const char* path);

struct SearchFixture {
    char dir[256];
    char cache[300];
    char sln[300];
};

b32 write_test_file(const char* dir, const char* rel, const char* text);

void remove_test_file(const char* dir, const char* rel);

b32 search_fixture_create(SearchFixture* fx);

void search_fixture_destroy(SearchFixture* fx);

SearchConfig test_search_config(void);

struct SearchSession {
    Memory memory;
    Solution sol;
    Tree tree;
    SearchIndex index;
    b32 ok;
};

void search_session_open_with(SearchSession* s, SearchFixture* fx, SearchConfig config);

void search_session_open(SearchSession* s, SearchFixture* fx);

void search_session_close(SearchSession* s);

u8 kind_of(const char* text, const u8* kinds, const char* word);

String first_item(CompletionSession* s);

// The test executable stands in for MSBuild (and for the program it builds),
// so the runner's processes, output and results are tested for real.
extern String g_self;

b32 test_write_file(const char* path, const char* text);

// A file under `root` at `relative` ('/' separated), with its folders.
String test_put_file(Memory* m, String root, const char* relative, const void* data, u32 size);

struct TestTree {
    char names[64][128];
    b32  dirs[64];
    u32  count;
};

// Deletes `dir` and everything in it.
void test_remove_tree(Arena* scratch, String dir);

void tw32(u8* p, u32 v);

// A minimal .NET assembly: one PE32 section with a CLI header and metadata
// whose TypeDef table has a public type in each namespace of `defined` and
// an internal one in "Hidden", and whose ExportedType table forwards a type
// in each namespace of `forwarded`. Returns its size.
u32 test_assembly(u8* out, u32 capacity, const char* const* defined, u32 defined_count,
                         const char* const* forwarded, u32 forwarded_count);

// A class library as a C# compiler writes one (namespace Acme.Widgets, or
// `space`), with `extra` naming one more public class (a rebuilt library):
//   public class Gadget { public static Gadget Default; int secret;
//       public void Spin(); public void Spin(int); public static Gadget Create();
//       public int Size { get; } void Hidden(); public Gadget(); }
//   public class FancyGadget : Gadget { public void Polish(); }
//   public enum Color { Red, Blue }
//   class Internal { }
//   public interface IThing { void Touch(); }
u32 test_library(u8* out, u32 capacity, const char* space, const char* extra);

// Classifies C# `text` and colors it with the assemblies' types, as the
// editor does.
void color_csharp(const DotnetColors* colors, const char* text, u8* kinds);

// Entry points of the tests_<area>.cpp files, in the order main() runs them.
void run_symbols_tests(void);
void run_base_tests(void);
void run_solution_tests(void);
void run_search_tests(void);
void run_workspace_tests(void);
void run_scaffold_tests(void);
void run_dotnet_tests(void);
void run_editor_tests(void);
void run_completion_tests(void);
void run_dock_tests(void);
void run_build_tests(void);
void run_debugger_tests(void);
void run_terminal_tests(void);

// Also defined in tests_solution.cpp.
void test_load_sample_sln(void);
void test_load_sample_slnx(void);
void test_project_item_paths_and_attribute_precedence(void);
void test_large_solution_keeps_all_files_filters_configs_and_implicit_items(void);

// Also defined in tests_base.cpp.
void test_jobs_run_every_job_once(Arena* arena);

// Also defined in tests_build.cpp.
int fake_msbuild(int argc, char** argv);
int fake_nmake(int argc, char** argv);
int fake_program(int argc, char** argv);

// Also defined in tests_debugger.cpp.
int fake_raddbg(int argc, char** argv);
int fake_raddbg_sender(int argc, char** argv);

// Also defined in tests_terminal.cpp.
int fake_shell(void);
