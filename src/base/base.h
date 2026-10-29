// base.h - fundamental types, macros and the String slice type.
//
// JooballinIDE is written in a C style: plain structs, free functions, no
// classes, no templates, no exceptions, no RTTI and no STL. A few convenient
// C++ features (operator overloads, inline functions, bool) are used.
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef int8_t   s8;
typedef int16_t  s16;
typedef int32_t  s32;
typedef int64_t  s64;
typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef s32      b32;
typedef float    f32;
typedef double   f64;

#define KB(x) ((u64)(x) << 10)
#define MB(x) ((u64)(x) << 20)
#define GB(x) ((u64)(x) << 30)

#define ARRAY_COUNT(a) ((u32)(sizeof(a) / sizeof((a)[0])))
#define INVALID_INDEX 0xFFFFFFFFu

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

#if defined(_MSC_VER)
#define DEBUG_BREAK() __debugbreak()
#else
#define DEBUG_BREAK() __builtin_trap()
#endif

#if !defined(NDEBUG)
#define ASSERT(x) do { if (!(x)) { DEBUG_BREAK(); } } while (0)
#else
#define ASSERT(x) ((void)0)
#endif

// Sequentially consistent atomics on naturally aligned integers. They return
// the value *before* the operation.
#if defined(_MSC_VER)
#include <intrin.h>
inline u32 atomic_add_u32(volatile u32* p, u32 v) { return (u32)_InterlockedExchangeAdd((volatile long*)p, (long)v); }
inline u64 atomic_add_u64(volatile u64* p, u64 v) { return (u64)_InterlockedExchangeAdd64((volatile long long*)p, (long long)v); }
inline u32 atomic_cas_u32(volatile u32* p, u32 expected, u32 desired) {
    return (u32)_InterlockedCompareExchange((volatile long*)p, (long)desired, (long)expected);
}
inline u64 atomic_cas_u64(volatile u64* p, u64 expected, u64 desired) {
    return (u64)_InterlockedCompareExchange64((volatile long long*)p, (long long)desired, (long long)expected);
}
inline u32 atomic_load_u32(volatile u32* p) { return (u32)_InterlockedOr((volatile long*)p, 0); }
inline u64 atomic_load_u64(volatile u64* p) { return (u64)_InterlockedOr64((volatile long long*)p, 0); }
inline void atomic_store_u32(volatile u32* p, u32 v) { _InterlockedExchange((volatile long*)p, (long)v); }
inline void atomic_store_u64(volatile u64* p, u64 v) { _InterlockedExchange64((volatile long long*)p, (long long)v); }
inline void cpu_relax(void) { _mm_pause(); }
#else
inline u32 atomic_add_u32(volatile u32* p, u32 v) { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }
inline u64 atomic_add_u64(volatile u64* p, u64 v) { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }
inline u32 atomic_cas_u32(volatile u32* p, u32 expected, u32 desired) {
    __atomic_compare_exchange_n(p, &expected, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
inline u64 atomic_cas_u64(volatile u64* p, u64 expected, u64 desired) {
    __atomic_compare_exchange_n(p, &expected, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
inline u32 atomic_load_u32(volatile u32* p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
inline u64 atomic_load_u64(volatile u64* p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
inline void atomic_store_u32(volatile u32* p, u32 v) { __atomic_store_n(p, v, __ATOMIC_SEQ_CST); }
inline void atomic_store_u64(volatile u64* p, u64 v) { __atomic_store_n(p, v, __ATOMIC_SEQ_CST); }
#if defined(__x86_64__) || defined(__i386__)
inline void cpu_relax(void) { __builtin_ia32_pause(); }
#else
inline void cpu_relax(void) {}
#endif
#endif

// A non-owning, non-null-terminated UTF-8 byte slice. Most strings in the
// program point directly into file buffers held in an arena (zero copy).
struct String {
    const char* data;
    u32 len;
};

// constexpr, so tables of STR() literals are built at compile time (no
// start-up initializers; MSVC's Release optimizer has been seen to put such
// a table in read-only memory and still emit a store into it).
inline constexpr String str_make(const char* data, u32 len) {
    String s = { data, len };
    return s;
}

inline String str_cstr(const char* cstr) {
    return str_make(cstr, cstr ? (u32)strlen(cstr) : 0);
}

#define STR(literal) str_make((literal), (u32)(sizeof(literal) - 1))

inline bool operator==(String a, String b) {
    return a.len == b.len && (a.len == 0 || memcmp(a.data, b.data, a.len) == 0);
}

inline bool operator!=(String a, String b) {
    return !(a == b);
}

inline char char_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

inline b32 char_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

inline b32 char_is_sep(char c) {
    return c == '/' || c == '\\';
}

b32    str_eq_nocase(String a, String b);
s32    str_cmp_nocase(String a, String b);
b32    str_starts_with(String s, String prefix);
b32    str_starts_with_nocase(String s, String prefix);
b32    str_ends_with_nocase(String s, String suffix);
String str_trim(String s);
String str_skip(String s, u32 count);
String str_prefix(String s, u32 count);
// Returns INVALID_INDEX when not found.
u32    str_find_char(String s, char c, u32 start);
u32    str_find_last_char(String s, char c);
u32    str_find(String s, String needle, u32 start);
b32    str_contains_char(String s, char c);
// Splits off the next piece before `sep`. Returns false when `s` is exhausted.
b32    str_next_token(String* s, char sep, String* out_token);
// Case-insensitive hash; '\\' and '/' hash identically.
u64    str_hash_nocase(String s);

// Path helpers operating on String slices (accept both '/' and '\\').
String path_file_name(String path);       // "a\\b\\c.txt" -> "c.txt"
String path_directory(String path);       // "a\\b\\c.txt" -> "a\\b"
String path_extension(String path);       // "c.txt" -> ".txt", "" if none
String path_stem(String path);            // "a\\b\\c.txt" -> "c"
b32    path_is_absolute(String path);
