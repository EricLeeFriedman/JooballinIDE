// dotnet.cpp - .NET namespaces, types and members from assembly metadata, and
// the assemblies a solution's C# projects compile against.
#include "code/dotnet.h"
#include "base/hash.h"
#include "base/platform.h"
#include "base/xml.h"
#include "code/search.h"
#include "solution/solution.h"
#include "code/symbols.h"

#include <stdarg.h>
#include <stdio.h>

// ---------------------------------------------------------------------------
// Namespaces.

#define DOTNET_SLOTS (DOTNET_MAX_NAMESPACES * 2)  // a power of two
#define DOTNET_NAME_MAX 512                       // longer names are ignored

static u32 dn_hash(const char* s, u32 len) {
    u32 h = 2166136261u;
    for (u32 i = 0; i < len; ++i) h = (h ^ (u8)s[i]) * 16777619u;
    return h;
}

u64 dotnet_namespaces_memory_required(void) {
    return DOTNET_NAMESPACE_BYTES + (u64)DOTNET_MAX_NAMESPACES * (sizeof(u32) + 2 * sizeof(u16)) +
           (u64)DOTNET_SLOTS * sizeof(u32) + 5 * 64;
}

b32 dotnet_namespaces_init(DotnetNamespaces* ns, Arena* arena) {
    memset(ns, 0, sizeof(*ns));
    ns->chars = (char*)arena_push(arena, DOTNET_NAMESPACE_BYTES, 64);
    ns->start = (u32*)arena_push(arena, (u64)DOTNET_MAX_NAMESPACES * sizeof(u32), 64);
    ns->len = (u16*)arena_push(arena, (u64)DOTNET_MAX_NAMESPACES * sizeof(u16), 64);
    ns->parent_len = (u16*)arena_push(arena, (u64)DOTNET_MAX_NAMESPACES * sizeof(u16), 64);
    ns->slots = (u32*)arena_push_zero(arena, (u64)DOTNET_SLOTS * sizeof(u32), 64);
    ns->slot_mask = DOTNET_SLOTS - 1;
    return ns->chars && ns->start && ns->len && ns->parent_len && ns->slots;
}

void dotnet_namespaces_clear(DotnetNamespaces* ns) {
    if (ns->count) memset(ns->slots, 0, (u64)DOTNET_SLOTS * sizeof(u32));
    ns->count = 0;
    ns->chars_used = 0;
    ns->truncated = 0;
}

// The slot that holds `name`, or the free slot where it goes.
static u32 dn_slot(const DotnetNamespaces* ns, const char* name, u32 len) {
    u32 at = dn_hash(name, len) & ns->slot_mask;
    for (;;) {
        u32 v = ns->slots[at];
        if (!v) return at;
        u32 i = v - 1;
        if (ns->len[i] == len && memcmp(ns->chars + ns->start[i], name, len) == 0) return at;
        at = (at + 1) & ns->slot_mask;
    }
}

b32 dotnet_namespaces_has(const DotnetNamespaces* ns, String name) {
    return dotnet_namespaces_find(ns, name) != INVALID_INDEX;
}

u32 dotnet_namespaces_find(const DotnetNamespaces* ns, String name) {
    if (!ns->slots || !name.len || name.len > DOTNET_NAME_MAX) return INVALID_INDEX;
    u32 v = ns->slots[dn_slot(ns, name.data, name.len)];
    return v ? v - 1 : INVALID_INDEX;
}

static b32 dn_add_one(DotnetNamespaces* ns, String name, u32 parent_len) {
    u32 slot = dn_slot(ns, name.data, name.len);
    if (ns->slots[slot]) return 1;
    // The table stays at most half full, so probing always ends.
    if (ns->count >= DOTNET_MAX_NAMESPACES || name.len > DOTNET_NAMESPACE_BYTES - ns->chars_used) {
        ns->truncated = 1;
        return 0;
    }
    u32 i = ns->count++;
    memcpy(ns->chars + ns->chars_used, name.data, name.len);
    ns->start[i] = ns->chars_used;
    ns->len[i] = (u16)name.len;
    ns->parent_len[i] = (u16)parent_len;
    ns->chars_used += name.len;
    ns->slots[slot] = i + 1;
    return 1;
}

static b32 dn_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || (u8)c >= 0x80;
}

b32 dotnet_namespaces_add(DotnetNamespaces* ns, String name) {
    if (!name.len || name.len > DOTNET_NAME_MAX) return 1;
    // Dotted identifiers only: "System.IO", not "<Module>" or "A..B".
    for (u32 i = 0; i < name.len; ++i) {
        char c = name.data[i];
        if (c == '.') {
            if (i == 0 || i + 1 == name.len || name.data[i - 1] == '.') return 1;
        } else if (!dn_ident_char(c)) {
            return 1;
        }
    }
    if (name.data[0] >= '0' && name.data[0] <= '9') return 1;
    // Parents first: "System", then "System.Collections", ...
    u32 parent = 0;
    for (u32 i = 0; i <= name.len; ++i) {
        if (i < name.len && name.data[i] != '.') continue;
        if (!dn_add_one(ns, str_prefix(name, i), parent)) return 0;
        parent = i;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Types and members.

#define DOTNET_NAME_SLOTS (DOTNET_MAX_NAMES * 2)   // powers of two
#define DOTNET_TYPE_SLOTS (DOTNET_MAX_TYPES * 2)
#define DOTNET_REF_SLOTS (DOTNET_MAX_REFS * 2)

u64 dotnet_types_memory_required(void) {
    return DOTNET_NAME_BYTES + (u64)DOTNET_MAX_NAMES * (2 * sizeof(u32) + sizeof(u8)) +
           (u64)DOTNET_NAME_SLOTS * sizeof(u32) +
           (u64)DOTNET_MAX_TYPES * (6 * sizeof(u32) + 2 * sizeof(u16) + sizeof(u8)) +
           (u64)DOTNET_TYPE_SLOTS * sizeof(u32) + (u64)DOTNET_MAX_MEMBERS * (3 * sizeof(u32) + 2 * sizeof(u8)) +
           (u64)DOTNET_MAX_REFS * (4 * sizeof(u32) + sizeof(u8)) + (u64)DOTNET_REF_SLOTS * sizeof(u32) + 26 * 64;
}

b32 dotnet_types_init(DotnetTypes* t, Arena* arena) {
    memset(t, 0, sizeof(*t));
    t->chars = (char*)arena_push(arena, DOTNET_NAME_BYTES, 64);
    t->name_start = (u32*)arena_push(arena, (u64)DOTNET_MAX_NAMES * sizeof(u32), 64);
    t->name_len = (u8*)arena_push(arena, (u64)DOTNET_MAX_NAMES * sizeof(u8), 64);
    t->name_mask = (u32*)arena_push(arena, (u64)DOTNET_MAX_NAMES * sizeof(u32), 64);
    t->name_slots = (u32*)arena_push_zero(arena, (u64)DOTNET_NAME_SLOTS * sizeof(u32), 64);
    t->type_name = (u32*)arena_push(arena, (u64)DOTNET_MAX_TYPES * sizeof(u32), 64);
    t->type_namespace = (u16*)arena_push(arena, (u64)DOTNET_MAX_TYPES * sizeof(u16), 64);
    t->type_kind = (u8*)arena_push(arena, (u64)DOTNET_MAX_TYPES * sizeof(u8), 64);
    t->type_base_name = (u32*)arena_push(arena, (u64)DOTNET_MAX_TYPES * sizeof(u32), 64);
    t->type_base_namespace = (u32*)arena_push(arena, (u64)DOTNET_MAX_TYPES * sizeof(u32), 64);
    t->type_first = (u32*)arena_push(arena, (u64)DOTNET_MAX_TYPES * sizeof(u32), 64);
    t->type_member_count = (u32*)arena_push(arena, (u64)DOTNET_MAX_TYPES * sizeof(u32), 64);
    t->type_assembly = (u16*)arena_push(arena, (u64)DOTNET_MAX_TYPES * sizeof(u16), 64);
    t->type_row = (u32*)arena_push(arena, (u64)DOTNET_MAX_TYPES * sizeof(u32), 64);
    t->type_slots = (u32*)arena_push_zero(arena, (u64)DOTNET_TYPE_SLOTS * sizeof(u32), 64);
    t->member_name = (u32*)arena_push(arena, (u64)DOTNET_MAX_MEMBERS * sizeof(u32), 64);
    t->member_kind = (u8*)arena_push(arena, (u64)DOTNET_MAX_MEMBERS * sizeof(u8), 64);
    t->member_flags = (u8*)arena_push(arena, (u64)DOTNET_MAX_MEMBERS * sizeof(u8), 64);
    t->member_type = (u32*)arena_push(arena, (u64)DOTNET_MAX_MEMBERS * sizeof(u32), 64);
    t->member_out = (u32*)arena_push(arena, (u64)DOTNET_MAX_MEMBERS * sizeof(u32), 64);
    t->ref_kind = (u8*)arena_push(arena, (u64)DOTNET_MAX_REFS * sizeof(u8), 64);
    t->ref_name = (u32*)arena_push(arena, (u64)DOTNET_MAX_REFS * sizeof(u32), 64);
    t->ref_namespace = (u32*)arena_push(arena, (u64)DOTNET_MAX_REFS * sizeof(u32), 64);
    t->ref_arg = (u32*)arena_push(arena, (u64)DOTNET_MAX_REFS * sizeof(u32), 64);
    t->ref_next = (u32*)arena_push(arena, (u64)DOTNET_MAX_REFS * sizeof(u32), 64);
    t->ref_slots = (u32*)arena_push_zero(arena, (u64)DOTNET_REF_SLOTS * sizeof(u32), 64);
    t->ref_capacity = DOTNET_MAX_REFS;
    return t->chars && t->name_start && t->name_len && t->name_mask && t->name_slots && t->type_name &&
           t->type_namespace && t->type_kind && t->type_base_name && t->type_base_namespace && t->type_first &&
           t->type_member_count && t->type_assembly && t->type_row && t->type_slots && t->member_name &&
           t->member_kind && t->member_flags && t->member_type && t->member_out && t->ref_kind && t->ref_name &&
           t->ref_namespace && t->ref_arg && t->ref_next && t->ref_slots;
}

void dotnet_types_clear(DotnetTypes* t) {
    if (!t->chars) return;
    if (t->name_count) memset(t->name_slots, 0, (u64)DOTNET_NAME_SLOTS * sizeof(u32));
    if (t->type_count) memset(t->type_slots, 0, (u64)DOTNET_TYPE_SLOTS * sizeof(u32));
    if (t->ref_count) memset(t->ref_slots, 0, (u64)DOTNET_REF_SLOTS * sizeof(u32));
    t->ref_count = 0;
    t->name_count = 0;
    t->chars_used = 0;
    t->type_count = 0;
    t->member_count = 0;
    t->truncated = 0;
}

// The name's index, added when new; INVALID_INDEX when it does not fit.
static u32 dn_name(DotnetTypes* t, String name) {
    if (!name.len || name.len > 255) return INVALID_INDEX;
    u32 at = dn_hash(name.data, name.len) & (DOTNET_NAME_SLOTS - 1);
    for (;;) {
        u32 v = t->name_slots[at];
        if (!v) break;
        u32 i = v - 1;
        if (t->name_len[i] == name.len && memcmp(t->chars + t->name_start[i], name.data, name.len) == 0) return i;
        at = (at + 1) & (DOTNET_NAME_SLOTS - 1);
    }
    if (t->name_count >= DOTNET_MAX_NAMES || name.len > DOTNET_NAME_BYTES - t->chars_used) {
        t->truncated = 1;
        return INVALID_INDEX;
    }
    u32 i = t->name_count++;
    memcpy(t->chars + t->chars_used, name.data, name.len);
    t->name_start[i] = t->chars_used;
    t->name_len[i] = (u8)name.len;
    t->name_mask[i] = search_char_mask(name.data, name.len);
    t->chars_used += name.len;
    t->name_slots[at] = i + 1;
    return i;
}

static u32 dn_type_hash(u32 ns, String name) {
    return (dn_hash(name.data, name.len) ^ (ns * 2654435761u)) & (DOTNET_TYPE_SLOTS - 1);
}

u32 dotnet_types_find(const DotnetTypes* t, u32 ns, String name) {
    if (!t->type_slots || !name.len || ns == INVALID_INDEX) return INVALID_INDEX;
    for (u32 at = dn_type_hash(ns, name);; at = (at + 1) & (DOTNET_TYPE_SLOTS - 1)) {
        u32 v = t->type_slots[at];
        if (!v) return INVALID_INDEX;
        u32 i = v - 1;
        if (t->type_namespace[i] == ns && dotnet_name(t, t->type_name[i]) == name) return i;
    }
}

// "List`1" is "List".
static String dn_type_name(String name) {
    u32 tick = str_find_char(name, '`', 0);
    return tick == INVALID_INDEX ? name : str_prefix(name, tick);
}

// The ref (kind, name, namespace, arg, next), added when new; INVALID_INDEX
// when it does not fit.
static u32 dn_ref(DotnetTypes* t, u32 kind, u32 name, u32 space, u32 arg, u32 next) {
    u32 h = (kind * 0x9E3779B1u) ^ (name * 0x85EBCA77u) ^ (space * 0xC2B2AE3Du) ^ (arg * 0x27D4EB2Fu) ^
            (next * 0x165667B1u);
    h ^= h >> 15;
    u32 at = h & (DOTNET_REF_SLOTS - 1);
    for (;;) {
        u32 v = t->ref_slots[at];
        if (!v) break;
        u32 i = v - 1;
        if (t->ref_kind[i] == kind && t->ref_name[i] == name && t->ref_namespace[i] == space &&
            t->ref_arg[i] == arg && t->ref_next[i] == next) {
            return i;
        }
        at = (at + 1) & (DOTNET_REF_SLOTS - 1);
    }
    if (t->ref_count >= MIN(t->ref_capacity, (u32)DOTNET_MAX_REFS)) {
        t->truncated = 1;
        return INVALID_INDEX;
    }
    u32 i = t->ref_count++;
    t->ref_kind[i] = (u8)kind;
    t->ref_name[i] = name;
    t->ref_namespace[i] = space;
    t->ref_arg[i] = arg;
    t->ref_next[i] = next;
    t->ref_slots[at] = i + 1;
    return i;
}

u32 dotnet_ref_type(const DotnetTypes* t, const DotnetNamespaces* ns, u32 ref) {
    if (!t || !ns || ref >= t->ref_count || t->ref_kind[ref] != DOTNET_REF_TYPE) return INVALID_INDEX;
    u32 name = t->ref_name[ref], space = t->ref_namespace[ref];
    if (name >= t->name_count || space >= t->name_count) return INVALID_INDEX;
    return dotnet_types_find(t, dotnet_namespaces_find(ns, dotnet_name(t, space)), dotnet_name(t, name));
}

u32 dotnet_ref_argument(const DotnetTypes* t, u32 ref, u32 n) {
    if (!t || ref >= t->ref_count || t->ref_kind[ref] != DOTNET_REF_TYPE) return INVALID_INDEX;
    u32 a = t->ref_arg[ref];
    for (u32 i = 0; i < n && a < t->ref_count; ++i) a = t->ref_next[a];
    return a < t->ref_count ? a : INVALID_INDEX;
}

// C#'s keyword for a System type ("int" for Int32), or "".
static String dn_keyword(String ns, String name) {
    static const char* const k_names[][2] = {
        { "Boolean", "bool" }, { "Char", "char" },     { "SByte", "sbyte" },   { "Byte", "byte" },
        { "Int16", "short" },  { "UInt16", "ushort" }, { "Int32", "int" },     { "UInt32", "uint" },
        { "Int64", "long" },   { "UInt64", "ulong" },  { "Single", "float" },  { "Double", "double" },
        { "String", "string" }, { "Object", "object" }, { "Decimal", "decimal" }, { "Void", "void" },
        { "IntPtr", "nint" },  { "UIntPtr", "nuint" },
    };
    if (ns != STR("System")) return str_make("", 0);
    for (u32 i = 0; i < ARRAY_COUNT(k_names); ++i) {
        if (name == str_cstr(k_names[i][0])) return str_cstr(k_names[i][1]);
    }
    return str_make("", 0);
}

struct DnSpell {
    const DotnetTypes* t;
    const u32* subst;
    u32   subst_count;
    char* out;
    u32   len;
    u32   capacity;
    b32   full;
};

static void dn_spell_put(DnSpell* s, String text) {
    if (s->full || text.len >= s->capacity - s->len) {
        s->full = 1;
        return;
    }
    memcpy(s->out + s->len, text.data, text.len);
    s->len += text.len;
}

static void dn_spell(DnSpell* s, u32 ref, b32 substituted, u32 depth) {
    const DotnetTypes* t = s->t;
    if (ref >= t->ref_count || depth > 16) {
        dn_spell_put(s, STR("?"));
        return;
    }
    u32 kind = t->ref_kind[ref];
    if (kind == DOTNET_REF_ARRAY) {
        dn_spell(s, t->ref_arg[ref], substituted, depth + 1);
        dn_spell_put(s, STR("[]"));
        return;
    }
    if (kind == DOTNET_REF_VAR || kind == DOTNET_REF_MVAR) {
        u32 n = t->ref_name[ref];
        if (kind == DOTNET_REF_VAR && !substituted && n < s->subst_count && s->subst[n] < t->ref_count) {
            dn_spell(s, s->subst[n], 1, depth + 1);
            return;
        }
        // "T", "T1", "TMethod2": the parameter's name is not kept.
        dn_spell_put(s, kind == DOTNET_REF_MVAR ? STR("TMethod") : STR("T"));
        if (n) {
            char digits[10];
            u32 d = sizeof(digits);
            for (; n && d; n /= 10) digits[--d] = (char)('0' + n % 10);
            dn_spell_put(s, str_make(digits + d, (u32)sizeof(digits) - d));
        }
        return;
    }
    u32 name = t->ref_name[ref], space = t->ref_namespace[ref];
    String n = name < t->name_count ? dotnet_name(t, name) : STR("?");
    String ns = space < t->name_count ? dotnet_name(t, space) : str_make("", 0);
    u32 arg = t->ref_arg[ref];
    if (ns == STR("System") && n == STR("Nullable") && arg < t->ref_count) {
        dn_spell(s, arg, substituted, depth + 1);
        dn_spell_put(s, STR("?"));
        return;
    }
    String keyword = dn_keyword(ns, n);
    dn_spell_put(s, keyword.len ? keyword : n);
    if (arg >= t->ref_count) return;
    dn_spell_put(s, STR("<"));
    for (u32 i = 0; arg < t->ref_count && i < 64; ++i, arg = t->ref_next[arg]) {
        if (i) dn_spell_put(s, STR(", "));
        dn_spell(s, arg, substituted, depth + 1);
    }
    dn_spell_put(s, STR(">"));
}

u32 dotnet_ref_spell(const DotnetTypes* t, u32 ref, const u32* subst, u32 subst_count, char* out, u32 capacity) {
    if (!out || !capacity) return 0;
    out[0] = 0;
    if (!t || ref >= t->ref_count) return 0;
    DnSpell s = { t, subst, subst ? subst_count : 0, out, 0, capacity, 0 };
    dn_spell(&s, ref, 0, 0);
    if (s.full) {
        out[0] = 0;
        return 0;
    }
    out[s.len] = 0;
    return s.len;
}

// ---------------------------------------------------------------------------
// What C# highlighting colors.

const char* const dotnet_implicit_usings[DOTNET_IMPLICIT_USINGS] = {
    "System", "System.Collections.Generic", "System.IO", "System.Linq", "System.Net.Http", "System.Threading",
    "System.Threading.Tasks",
};

#define DOTNET_VALUE_SLOTS (DOTNET_COLOR_VALUES * 2)   // a power of two
#define DOTNET_COLOR_CHARS (DOTNET_NAMESPACE_BYTES + DOTNET_COLOR_BYTES)

u64 dotnet_colors_memory_required(void) {
    return DOTNET_COLOR_CHARS + (u64)DOTNET_MAX_NAMESPACES * (sizeof(u32) + 2 * sizeof(u16)) +
           (u64)DOTNET_SLOTS * sizeof(u32) + (u64)DOTNET_MAX_TYPES * (sizeof(u32) + 2 * sizeof(u8) + sizeof(u16)) +
           (u64)DOTNET_TYPE_SLOTS * sizeof(u32) + (u64)DOTNET_COLOR_VALUES * (2 * sizeof(u32) + sizeof(u8)) +
           (u64)DOTNET_VALUE_SLOTS * sizeof(u32) + 14 * 64;
}

b32 dotnet_colors_init(DotnetColors* c, Arena* arena) {
    memset(c, 0, sizeof(*c));
    c->chars = (char*)arena_push(arena, DOTNET_COLOR_CHARS, 64);
    c->ns_start = (u32*)arena_push(arena, (u64)DOTNET_MAX_NAMESPACES * sizeof(u32), 64);
    c->ns_len = (u16*)arena_push(arena, (u64)DOTNET_MAX_NAMESPACES * sizeof(u16), 64);
    c->ns_parent = (u16*)arena_push(arena, (u64)DOTNET_MAX_NAMESPACES * sizeof(u16), 64);
    c->ns_slots = (u32*)arena_push_zero(arena, (u64)DOTNET_SLOTS * sizeof(u32), 64);
    c->type_start = (u32*)arena_push(arena, (u64)DOTNET_MAX_TYPES * sizeof(u32), 64);
    c->type_len = (u8*)arena_push(arena, (u64)DOTNET_MAX_TYPES * sizeof(u8), 64);
    c->type_kind = (u8*)arena_push(arena, (u64)DOTNET_MAX_TYPES * sizeof(u8), 64);
    c->type_namespace = (u16*)arena_push(arena, (u64)DOTNET_MAX_TYPES * sizeof(u16), 64);
    c->type_slots = (u32*)arena_push_zero(arena, (u64)DOTNET_TYPE_SLOTS * sizeof(u32), 64);
    c->value_start = (u32*)arena_push(arena, (u64)DOTNET_COLOR_VALUES * sizeof(u32), 64);
    c->value_len = (u8*)arena_push(arena, (u64)DOTNET_COLOR_VALUES * sizeof(u8), 64);
    c->value_type = (u32*)arena_push(arena, (u64)DOTNET_COLOR_VALUES * sizeof(u32), 64);
    c->value_slots = (u32*)arena_push_zero(arena, (u64)DOTNET_VALUE_SLOTS * sizeof(u32), 64);
    return c->chars && c->ns_start && c->ns_len && c->ns_parent && c->ns_slots && c->type_start && c->type_len &&
           c->type_kind && c->type_namespace && c->type_slots && c->value_start && c->value_len && c->value_type &&
           c->value_slots;
}

static u32 dn_part_hash(u32 parent, const char* s, u32 len) {
    return dn_hash(s, len) ^ ((parent + 1) * 2654435761u);
}

static b32 dn_color_is(const DotnetColors* c, u32 start, u32 len, String name) {
    return len == name.len && memcmp(c->chars + start, name.data, len) == 0;
}

// Where DotnetTypes name `name` is in c->chars: copied there the first
// time (`map` remembers it), INVALID_INDEX when it does not fit.
static u32 dn_color_chars(DotnetColors* c, const DotnetTypes* t, u32* map, u32 name) {
    if (map[name]) return map[name] - 1;
    u32 len = t->name_len[name];
    u32 start = t->name_start[name];
    if (start > t->chars_used || len > t->chars_used - start || len > DOTNET_COLOR_CHARS - c->chars_used) {
        c->truncated = 1;
        return INVALID_INDEX;
    }
    memcpy(c->chars + c->chars_used, t->chars + start, len);
    map[name] = c->chars_used + 1;
    c->chars_used += len;
    return map[name] - 1;
}

void dotnet_colors_build(DotnetColors* c, const DotnetNamespaces* ns, const DotnetTypes* t, u32* scratch) {
    if (!c->chars) return;
    if (c->ns_count) memset(c->ns_slots, 0, (u64)DOTNET_SLOTS * sizeof(u32));
    if (c->type_count) memset(c->type_slots, 0, (u64)DOTNET_TYPE_SLOTS * sizeof(u32));
    if (c->value_count) memset(c->value_slots, 0, (u64)DOTNET_VALUE_SLOTS * sizeof(u32));
    c->chars_used = 0;
    c->ns_count = 0;
    c->type_count = 0;
    c->value_count = 0;
    c->truncated = 0;
    // Namespaces keep their indices. A parent comes before its children
    // (dotnet_namespaces_add), and their parts fit as their names did.
    u32 ns_count = MIN(ns->count, (u32)DOTNET_MAX_NAMESPACES);
    for (u32 i = 0; i < ns_count; ++i) {
        String full = dotnet_namespace(ns, i);
        u32 parent_len = ns->parent_len[i];
        u32 parent = DOTNET_COLOR_ROOT;
        String part = full;
        if (parent_len && parent_len < full.len) {
            parent = dotnet_namespaces_find(ns, str_prefix(full, parent_len));
            part = str_skip(full, parent_len + 1);
        }
        c->ns_start[i] = c->chars_used;
        c->ns_len[i] = 0;
        c->ns_parent[i] = DOTNET_COLOR_ROOT;
        c->ns_count = i + 1;
        if (parent != DOTNET_COLOR_ROOT && parent >= i) continue;   // damaged: never found
        if (!part.len || part.len > DOTNET_COLOR_CHARS - c->chars_used) continue;
        memcpy(c->chars + c->chars_used, part.data, part.len);
        c->chars_used += part.len;
        c->ns_len[i] = (u16)part.len;
        c->ns_parent[i] = (u16)parent;
        u32 at = dn_part_hash(parent, part.data, part.len) & (DOTNET_SLOTS - 1);
        while (c->ns_slots[at]) at = (at + 1) & (DOTNET_SLOTS - 1);
        c->ns_slots[at] = i + 1;
    }
    // Types and enum values. Every type fits (as many as DotnetTypes
    // holds); the tables stay at most half full, so probing always ends.
    u32 names = MIN(t->name_count, (u32)DOTNET_MAX_NAMES);
    memset(scratch, 0, (u64)names * sizeof(u32));
    u32 type_count = MIN(t->type_count, (u32)DOTNET_MAX_TYPES);
    for (u32 i = 0; i < type_count; ++i) {
        u32 name = t->type_name[i];
        u32 space = t->type_namespace[i];
        if (name >= names || space >= c->ns_count) continue;
        u32 start = dn_color_chars(c, t, scratch, name);
        if (start == INVALID_INDEX) continue;
        u32 type = c->type_count++;
        u32 len = t->name_len[name];
        c->type_start[type] = start;
        c->type_len[type] = (u8)len;
        c->type_kind[type] = t->type_kind[i];
        c->type_namespace[type] = (u16)space;
        u32 at = dn_hash(c->chars + start, len) & (DOTNET_TYPE_SLOTS - 1);
        while (c->type_slots[at]) at = (at + 1) & (DOTNET_TYPE_SLOTS - 1);
        c->type_slots[at] = type + 1;
        if (t->type_kind[i] != SYMBOL_ENUM) continue;
        u32 first = t->type_first[i];
        u32 end = first + MIN(t->type_member_count[i], t->member_count - MIN(first, t->member_count));
        for (u32 m = first; m < end; ++m) {
            u32 value_name = t->member_name[m];
            if (t->member_kind[m] != SYMBOL_ENUMERATOR || value_name >= names) continue;
            if (c->value_count >= DOTNET_COLOR_VALUES) {
                c->truncated = 1;
                break;
            }
            u32 value_start = dn_color_chars(c, t, scratch, value_name);
            if (value_start == INVALID_INDEX) continue;
            u32 value = c->value_count++;
            u32 value_len = t->name_len[value_name];
            c->value_start[value] = value_start;
            c->value_len[value] = (u8)value_len;
            c->value_type[value] = type;
            u32 slot = dn_part_hash(type, c->chars + value_start, value_len) & (DOTNET_VALUE_SLOTS - 1);
            while (c->value_slots[slot]) slot = (slot + 1) & (DOTNET_VALUE_SLOTS - 1);
            c->value_slots[slot] = value + 1;
        }
    }
}

u32 dotnet_colors_namespace(const DotnetColors* c, u32 parent, String part) {
    if (!c->ns_count || !part.len) return INVALID_INDEX;
    for (u32 at = dn_part_hash(parent, part.data, part.len) & (DOTNET_SLOTS - 1);; at = (at + 1) & (DOTNET_SLOTS - 1)) {
        u32 v = c->ns_slots[at];
        if (!v) return INVALID_INDEX;
        u32 i = v - 1;
        if (c->ns_parent[i] == parent && dn_color_is(c, c->ns_start[i], c->ns_len[i], part)) return i;
    }
}

u32 dotnet_colors_namespace_named(const DotnetColors* c, String name) {
    u32 at = DOTNET_COLOR_ROOT;
    u32 from = 0;
    for (u32 i = 0; i <= name.len; ++i) {
        if (i < name.len && name.data[i] != '.') continue;
        at = dotnet_colors_namespace(c, at, str_make(name.data + from, i - from));
        if (at == INVALID_INDEX) return INVALID_INDEX;
        from = i + 1;
    }
    return at == DOTNET_COLOR_ROOT ? INVALID_INDEX : at;
}

// The first type `name` of namespace `ns`, or with `visible` of a namespace set in it.
static u32 dn_color_type(const DotnetColors* c, String name, const u64* visible, u32 ns) {
    if (!c->type_count || !name.len) return INVALID_INDEX;
    for (u32 at = dn_hash(name.data, name.len) & (DOTNET_TYPE_SLOTS - 1);; at = (at + 1) & (DOTNET_TYPE_SLOTS - 1)) {
        u32 v = c->type_slots[at];
        if (!v) return INVALID_INDEX;
        u32 i = v - 1;
        u32 space = c->type_namespace[i];
        b32 wanted = visible ? ((visible[space >> 6] >> (space & 63)) & 1) != 0 : space == ns;
        if (wanted && dn_color_is(c, c->type_start[i], c->type_len[i], name)) return i;
    }
}

u32 dotnet_colors_type(const DotnetColors* c, String name, const u64* visible) {
    return dn_color_type(c, name, visible, INVALID_INDEX);
}

u32 dotnet_colors_type_in(const DotnetColors* c, u32 ns, String name) {
    return ns < c->ns_count ? dn_color_type(c, name, 0, ns) : INVALID_INDEX;
}

b32 dotnet_colors_value(const DotnetColors* c, u32 type, String name) {
    if (!c->value_count || !name.len || type >= c->type_count) return 0;
    for (u32 at = dn_part_hash(type, name.data, name.len) & (DOTNET_VALUE_SLOTS - 1);;
         at = (at + 1) & (DOTNET_VALUE_SLOTS - 1)) {
        u32 v = c->value_slots[at];
        if (!v) return 0;
        u32 i = v - 1;
        if (c->value_type[i] == type && dn_color_is(c, c->value_start[i], c->value_len[i], name)) return 1;
    }
}

// ---------------------------------------------------------------------------
// Assembly metadata (ECMA-335 partition II).

static u32 dn_u16(const u8* p) { return (u32)p[0] | ((u32)p[1] << 8); }
static u32 dn_u32(const u8* p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }

// Whether [at, at + size) lies in a buffer of `total` bytes.
static b32 dn_in(u64 at, u64 size, u64 total) {
    return at <= total && size <= total - at;
}

// Metadata tables.
enum {
    T_MODULE = 0x00, T_TYPEREF, T_TYPEDEF, T_FIELDPTR, T_FIELD, T_METHODPTR, T_METHOD, T_PARAMPTR, T_PARAM,
    T_INTERFACEIMPL, T_MEMBERREF, T_CONSTANT, T_CUSTOMATTRIBUTE, T_FIELDMARSHAL, T_DECLSECURITY, T_CLASSLAYOUT,
    T_FIELDLAYOUT, T_STANDALONESIG, T_EVENTMAP, T_EVENTPTR, T_EVENT, T_PROPERTYMAP, T_PROPERTYPTR, T_PROPERTY,
    T_METHODSEMANTICS, T_METHODIMPL, T_MODULEREF, T_TYPESPEC, T_IMPLMAP, T_FIELDRVA, T_ENCLOG, T_ENCMAP,
    T_ASSEMBLY, T_ASSEMBLYPROCESSOR, T_ASSEMBLYOS, T_ASSEMBLYREF, T_ASSEMBLYREFPROCESSOR, T_ASSEMBLYREFOS, T_FILE,
    T_EXPORTEDTYPE, T_MANIFESTRESOURCE, T_NESTEDCLASS, T_GENERICPARAM, T_METHODSPEC, T_GENERICPARAMCONSTRAINT,
    T_KNOWN,          // tables after these are never needed
    T_NONE = 0x3F,    // an unused tag of a coded index
};

// Column kinds: below 0x40 an index into that table, from 0x40 a coded index
// (k_coded), from 0x80 a constant or heap index.
enum {
    CI_TYPEDEFORREF = 0x40, CI_HASCONSTANT, CI_HASCUSTOMATTRIBUTE, CI_HASFIELDMARSHAL, CI_HASDECLSECURITY,
    CI_MEMBERREFPARENT, CI_HASSEMANTICS, CI_METHODDEFORREF, CI_MEMBERFORWARDED, CI_IMPLEMENTATION,
    CI_CUSTOMATTRIBUTETYPE, CI_RESOLUTIONSCOPE, CI_TYPEORMETHODDEF, CI_COUNT,
    C_2 = 0x80, C_4, C_STRING, C_GUID, C_BLOB, C_END = 0xFF,
};

struct DnCoded {
    u8 bits;
    u8 count;
    u8 tables[22];
};

static const DnCoded k_coded[CI_COUNT - CI_TYPEDEFORREF] = {
    { 2, 3, { T_TYPEDEF, T_TYPEREF, T_TYPESPEC } },
    { 2, 3, { T_FIELD, T_PARAM, T_PROPERTY } },
    { 5, 22, { T_METHOD, T_FIELD, T_TYPEREF, T_TYPEDEF, T_PARAM, T_INTERFACEIMPL, T_MEMBERREF, T_MODULE,
               T_DECLSECURITY, T_PROPERTY, T_EVENT, T_STANDALONESIG, T_MODULEREF, T_TYPESPEC, T_ASSEMBLY,
               T_ASSEMBLYREF, T_FILE, T_EXPORTEDTYPE, T_MANIFESTRESOURCE, T_GENERICPARAM, T_GENERICPARAMCONSTRAINT,
               T_METHODSPEC } },
    { 1, 2, { T_FIELD, T_PARAM } },
    { 2, 3, { T_TYPEDEF, T_METHOD, T_ASSEMBLY } },
    { 3, 5, { T_TYPEDEF, T_TYPEREF, T_MODULEREF, T_METHOD, T_TYPESPEC } },
    { 1, 2, { T_EVENT, T_PROPERTY } },
    { 1, 2, { T_METHOD, T_MEMBERREF } },
    { 1, 2, { T_FIELD, T_METHOD } },
    { 2, 3, { T_FILE, T_ASSEMBLYREF, T_EXPORTEDTYPE } },
    { 3, 5, { T_NONE, T_NONE, T_METHOD, T_MEMBERREF, T_NONE } },
    { 2, 4, { T_MODULE, T_MODULEREF, T_ASSEMBLYREF, T_TYPEREF } },
    { 1, 2, { T_TYPEDEF, T_METHOD } },
};

// The columns of every table up to GenericParamConstraint, the last one read.
static const u8 k_columns[T_KNOWN][10] = {
    /* Module */                 { C_2, C_STRING, C_GUID, C_GUID, C_GUID, C_END },
    /* TypeRef */                { CI_RESOLUTIONSCOPE, C_STRING, C_STRING, C_END },
    /* TypeDef */                { C_4, C_STRING, C_STRING, CI_TYPEDEFORREF, T_FIELD, T_METHOD, C_END },
    /* FieldPtr */               { T_FIELD, C_END },
    /* Field */                  { C_2, C_STRING, C_BLOB, C_END },
    /* MethodPtr */              { T_METHOD, C_END },
    /* MethodDef */              { C_4, C_2, C_2, C_STRING, C_BLOB, T_PARAM, C_END },
    /* ParamPtr */               { T_PARAM, C_END },
    /* Param */                  { C_2, C_2, C_STRING, C_END },
    /* InterfaceImpl */          { T_TYPEDEF, CI_TYPEDEFORREF, C_END },
    /* MemberRef */              { CI_MEMBERREFPARENT, C_STRING, C_BLOB, C_END },
    /* Constant */               { C_2, CI_HASCONSTANT, C_BLOB, C_END },
    /* CustomAttribute */        { CI_HASCUSTOMATTRIBUTE, CI_CUSTOMATTRIBUTETYPE, C_BLOB, C_END },
    /* FieldMarshal */           { CI_HASFIELDMARSHAL, C_BLOB, C_END },
    /* DeclSecurity */           { C_2, CI_HASDECLSECURITY, C_BLOB, C_END },
    /* ClassLayout */            { C_2, C_4, T_TYPEDEF, C_END },
    /* FieldLayout */            { C_4, T_FIELD, C_END },
    /* StandAloneSig */          { C_BLOB, C_END },
    /* EventMap */               { T_TYPEDEF, T_EVENT, C_END },
    /* EventPtr */               { T_EVENT, C_END },
    /* Event */                  { C_2, C_STRING, CI_TYPEDEFORREF, C_END },
    /* PropertyMap */            { T_TYPEDEF, T_PROPERTY, C_END },
    /* PropertyPtr */            { T_PROPERTY, C_END },
    /* Property */               { C_2, C_STRING, C_BLOB, C_END },
    /* MethodSemantics */        { C_2, T_METHOD, CI_HASSEMANTICS, C_END },
    /* MethodImpl */             { T_TYPEDEF, CI_METHODDEFORREF, CI_METHODDEFORREF, C_END },
    /* ModuleRef */              { C_STRING, C_END },
    /* TypeSpec */               { C_BLOB, C_END },
    /* ImplMap */                { C_2, CI_MEMBERFORWARDED, C_STRING, T_MODULEREF, C_END },
    /* FieldRVA */               { C_4, T_FIELD, C_END },
    /* EncLog */                 { C_4, C_4, C_END },
    /* EncMap */                 { C_4, C_END },
    /* Assembly */               { C_4, C_2, C_2, C_2, C_2, C_4, C_BLOB, C_STRING, C_STRING, C_END },
    /* AssemblyProcessor */      { C_4, C_END },
    /* AssemblyOS */             { C_4, C_4, C_4, C_END },
    /* AssemblyRef */            { C_2, C_2, C_2, C_2, C_4, C_BLOB, C_STRING, C_STRING, C_BLOB, C_END },
    /* AssemblyRefProcessor */   { C_4, T_ASSEMBLYREF, C_END },
    /* AssemblyRefOS */          { C_4, C_4, C_4, T_ASSEMBLYREF, C_END },
    /* File */                   { C_4, C_STRING, C_BLOB, C_END },
    /* ExportedType */           { C_4, C_4, C_STRING, C_STRING, CI_IMPLEMENTATION, C_END },
    /* ManifestResource */       { C_4, C_4, C_STRING, CI_IMPLEMENTATION, C_END },
    /* NestedClass */            { T_TYPEDEF, T_TYPEDEF, C_END },
    /* GenericParam */           { C_2, C_2, CI_TYPEORMETHODDEF, C_STRING, C_END },
    /* MethodSpec */             { CI_METHODDEFORREF, C_BLOB, C_END },
    /* GenericParamConstraint */ { T_GENERICPARAM, CI_TYPEDEFORREF, C_END },
};

struct DnTables {
    u32 rows[64];
    u32 string_size, guid_size, blob_size;   // bytes of a heap index
};

static u32 dn_column_size(const DnTables* t, u8 column) {
    if (column == C_2) return 2;
    if (column == C_4) return 4;
    if (column == C_STRING) return t->string_size;
    if (column == C_GUID) return t->guid_size;
    if (column == C_BLOB) return t->blob_size;
    if (column < 0x40) return t->rows[column] < 0x10000 ? 2 : 4;
    const DnCoded* c = &k_coded[column - CI_TYPEDEFORREF];
    u32 most = 0;
    for (u32 i = 0; i < c->count; ++i) {
        if (c->tables[i] != T_NONE) most = MAX(most, t->rows[c->tables[i]]);
    }
    return most < (1u << (16 - c->bits)) ? 2 : 4;
}

static u32 dn_row_size(const DnTables* t, u32 table) {
    u32 size = 0;
    for (u32 i = 0; k_columns[table][i] != C_END; ++i) size += dn_column_size(t, k_columns[table][i]);
    return size;
}

// The PE headers in the first bytes of a file.
struct DnPe {
    u32 sections;        // the section table's offset
    u32 section_count;
    u32 cli_rva;         // data directory 14
};

static b32 dn_pe(String head, DnPe* out) {
    const u8* p = (const u8*)head.data;
    u64 n = head.len;
    // DOS header, then the PE signature and the COFF header.
    if (n < 0x40 || p[0] != 'M' || p[1] != 'Z') return 0;
    u32 pe = dn_u32(p + 0x3C);
    if (!dn_in(pe, 24, n) || memcmp(p + pe, "PE\0\0", 4) != 0) return 0;
    u32 section_count = dn_u16(p + pe + 6);
    u32 optional_size = dn_u16(p + pe + 20);
    u32 optional = pe + 24;
    if (!dn_in(optional, optional_size, n) || optional_size < 2) return 0;
    // The CLI header is data directory 14.
    u32 magic = dn_u16(p + optional);
    u32 count_at = magic == 0x10B ? 92u : magic == 0x20B ? 108u : 0u;
    if (!count_at || optional_size < count_at + 4 + 15 * 8) return 0;
    if (dn_u32(p + optional + count_at) < 15) return 0;
    out->cli_rva = dn_u32(p + optional + count_at + 4 + 14 * 8);
    out->sections = optional + optional_size;
    out->section_count = section_count;
    return section_count <= 96 && dn_in(out->sections, (u64)section_count * 40, n);
}

// The file offset of `size` bytes at `rva`, or INVALID_INDEX when they are
// not all in one section's data (or past `file_size`).
static u32 dn_rva(String head, const DnPe* pe, u32 rva, u32 size, u64 file_size) {
    const u8* p = (const u8*)head.data;
    for (u32 i = 0; i < pe->section_count; ++i) {
        u32 h = pe->sections + i * 40;
        u32 virtual_size = dn_u32(p + h + 8), address = dn_u32(p + h + 12);
        u32 raw_size = dn_u32(p + h + 16), raw = dn_u32(p + h + 20);
        u32 extent = MAX(virtual_size, raw_size);
        if (rva < address || rva - address >= extent) continue;
        u64 within = (u64)rva - address;
        if (within + size > raw_size || !dn_in((u64)raw + within, size, file_size)) return INVALID_INDEX;
        return raw + (u32)within;
    }
    return INVALID_INDEX;
}

b32 dotnet_assembly_cli(String head, u64 file_size, u32* offset) {
    DnPe pe;
    memset(&pe, 0, sizeof(pe));
    if (!dn_pe(head, &pe)) return 0;
    *offset = dn_rva(head, &pe, pe.cli_rva, DOTNET_CLI_BYTES, file_size);
    return *offset != INVALID_INDEX;
}

b32 dotnet_assembly_metadata(String head, String cli, u64 file_size, u32* offset, u32* size) {
    DnPe pe;
    memset(&pe, 0, sizeof(pe));
    if (!dn_pe(head, &pe) || cli.len < DOTNET_CLI_BYTES) return 0;
    const u8* c = (const u8*)cli.data;
    if (dn_u32(c) < DOTNET_CLI_BYTES) return 0;
    *size = dn_u32(c + 12);
    *offset = dn_rva(head, &pe, dn_u32(c + 8), *size, file_size);
    return *offset != INVALID_INDEX && *size >= 20;
}

b32 dotnet_read_assembly(String image, DotnetNamespaces* out, DotnetTypes* types) {
    u32 cli = 0, metadata = 0, size = 0;
    if (!dotnet_assembly_cli(image, image.len, &cli)) return 0;
    String cli_bytes = str_make(image.data + cli, DOTNET_CLI_BYTES);
    if (!dotnet_assembly_metadata(image, cli_bytes, image.len, &metadata, &size)) return 0;
    return dotnet_read_metadata(str_make(image.data + metadata, size), out, types);
}

// A zero terminated string of the #Strings heap.
static String dn_heap_string(String heap, u32 index) {
    if (index >= heap.len) return str_make("", 0);
    u32 end = index;
    while (end < heap.len && heap.data[end] && end - index <= DOTNET_NAME_MAX) ++end;
    if (end >= heap.len || heap.data[end]) return str_make("", 0);
    return str_make(heap.data + index, end - index);
}

static u32 dn_index(const u8* p, u32 size) {
    return size == 2 ? dn_u16(p) : dn_u32(p);
}

// The tables stream, laid out.
struct DnMeta {
    const u8* t;
    u64       len;
    String    strings;
    String    blob;                        // the #Blob heap (signatures, constants)
    DnTables  info;
    u64       sorted;                      // which tables are sorted
    u64       ok;                          // which tables have all their rows in the stream
    u64       at[T_KNOWN];                 // where each table's rows start
};

// Whether all rows of `table` are in the stream.
static b32 dn_table_ok(const DnMeta* m, u32 table) {
    return dn_in(m->at[table], (u64)m->info.rows[table] * dn_row_size(&m->info, table), m->len);
}

// Column `column` of 1-based row `row` of `table`, which dn_table_ok checked.
static u32 dn_cell(const DnMeta* m, u32 table, u32 row, u32 column) {
    u32 offset = 0;
    for (u32 i = 0; i < column; ++i) offset += dn_column_size(&m->info, k_columns[table][i]);
    u32 size = dn_column_size(&m->info, k_columns[table][column]);
    const u8* p = m->t + m->at[table] + (u64)(row - 1) * dn_row_size(&m->info, table) + offset;
    return size == 2 ? dn_u16(p) : dn_u32(p);
}

static String dn_cell_string(const DnMeta* m, u32 table, u32 row, u32 column) {
    return dn_heap_string(m->strings, dn_cell(m, table, row, column));
}

// A list column's range [*first, *end) of `target` rows: from this row's
// value to the next row's (or the end of the target table).
static void dn_list_range(const DnMeta* m, u32 table, u32 row, u32 column, u32 target, u32* first, u32* end) {
    u32 last = m->info.rows[target] + 1;
    *first = MIN(MAX(dn_cell(m, table, row, column), 1u), last);
    *end = row < m->info.rows[table] ? MIN(dn_cell(m, table, row + 1, column), last) : last;
    if (*end < *first) *end = *first;
}

// The first row of sorted `table` whose `column` is at least `key`.
static u32 dn_lower_bound(const DnMeta* m, u32 table, u32 column, u32 key) {
    u32 lo = 1, hi = m->info.rows[table] + 1;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        if (dn_cell(m, table, mid, column) < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

// A property's or event's visibility, from its accessors (MethodSemantics):
// public when one of them is, static when that one is.
static b32 dn_accessor_public(const DnMeta* m, u32 association, b32* is_static) {
    if (!(m->sorted & (1ull << T_METHODSEMANTICS))) return 0;
    u32 rows = m->info.rows[T_METHODSEMANTICS];
    for (u32 r = dn_lower_bound(m, T_METHODSEMANTICS, 2, association); r <= rows; ++r) {
        if (dn_cell(m, T_METHODSEMANTICS, r, 2) != association) break;
        u32 semantics = dn_cell(m, T_METHODSEMANTICS, r, 0);
        u32 method = dn_cell(m, T_METHODSEMANTICS, r, 1);
        if (!(semantics & (1 | 2 | 8)) || method == 0 || method > m->info.rows[T_METHOD]) continue;   // set, get, add
        u32 flags = dn_cell(m, T_METHOD, method, 2);
        if ((flags & 7) != 6) continue;
        *is_static = (flags & 0x10) != 0;
        return 1;
    }
    return 0;
}

// The row of map `table` (PropertyMap, EventMap) whose parent is TypeDef
// `type`, or 0.
static u32 dn_map_row(const DnMeta* m, u32 table, u32 type) {
    if (!(m->sorted & (1ull << table))) return 0;   // unsorted maps would need a scan per type
    u32 r = dn_lower_bound(m, table, 0, type);
    return r <= m->info.rows[table] && dn_cell(m, table, r, 0) == type ? r : 0;
}

// A signature or value in the #Blob heap, read with bounds checks.
struct DnBlob {
    const u8* p;
    u32 len;
    u32 at;
    b32 bad;
};

static b32 dn_blob(const DnMeta* m, u32 index, DnBlob* out) {
    memset(out, 0, sizeof(*out));
    out->bad = 1;
    if (index >= m->blob.len) return 0;
    const u8* p = (const u8*)m->blob.data + index;
    u32 avail = m->blob.len - index;
    u32 len, head;
    if (!(p[0] & 0x80)) {
        len = p[0];
        head = 1;
    } else if ((p[0] & 0xC0) == 0x80 && avail >= 2) {
        len = ((u32)(p[0] & 0x3F) << 8) | p[1];
        head = 2;
    } else if ((p[0] & 0xE0) == 0xC0 && avail >= 4) {
        len = ((u32)(p[0] & 0x1F) << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
        head = 4;
    } else {
        return 0;
    }
    if (len > avail - head) return 0;
    out->p = p + head;
    out->len = len;
    out->bad = 0;
    return 1;
}

static u32 dn_blob_byte(DnBlob* b) {
    if (b->bad || b->at >= b->len) {
        b->bad = 1;
        return 0;
    }
    return b->p[b->at++];
}

static u32 dn_blob_peek(const DnBlob* b) {
    return !b->bad && b->at < b->len ? b->p[b->at] : 0;
}

// A compressed unsigned integer (ECMA-335 II.23.2).
static u32 dn_blob_uint(DnBlob* b) {
    u32 first = dn_blob_byte(b);
    if (!(first & 0x80)) return first;
    if ((first & 0xC0) == 0x80) return ((first & 0x3F) << 8) | dn_blob_byte(b);
    if ((first & 0xE0) == 0xC0) {
        u32 v = (first & 0x1F) << 24;
        v |= dn_blob_byte(b) << 16;
        v |= dn_blob_byte(b) << 8;
        return v | dn_blob_byte(b);
    }
    b->bad = 1;
    return 0;
}

// The ref a TypeDef or TypeRef row names (by namespace and name; a nested
// type has no namespace), or INVALID_INDEX.
static u32 dn_row_ref(const DnMeta* m, DotnetTypes* out, u32 table, u32 row, u32 arg) {
    if (!row || row > m->info.rows[table] || !(m->ok & (1ull << table))) return INVALID_INDEX;
    String name = dn_type_name(dn_cell_string(m, table, row, 1));
    String space = dn_cell_string(m, table, row, 2);
    u32 n = dn_name(out, name);
    if (n == INVALID_INDEX) return INVALID_INDEX;
    u32 ns = space.len ? dn_name(out, space) : INVALID_INDEX;
    if (space.len && ns == INVALID_INDEX) return INVALID_INDEX;
    return dn_ref(out, DOTNET_REF_TYPE, n, ns, arg, INVALID_INDEX);
}

static u32 dn_system_ref(DotnetTypes* out, const char* name) {
    u32 n = dn_name(out, str_cstr(name));
    u32 ns = dn_name(out, STR("System"));
    return n == INVALID_INDEX || ns == INVALID_INDEX ? INVALID_INDEX
                                                     : dn_ref(out, DOTNET_REF_TYPE, n, ns, INVALID_INDEX, INVALID_INDEX);
}

// The same ref with `next` as the argument after it.
static u32 dn_ref_with_next(DotnetTypes* out, u32 ref, u32 next) {
    if (ref == INVALID_INDEX) return INVALID_INDEX;
    return dn_ref(out, out->ref_kind[ref], out->ref_name[ref], out->ref_namespace[ref], out->ref_arg[ref], next);
}

#define DN_REF_ARGS 16   // type arguments kept (more are read past)

// Reads a Type of a signature (II.23.2.12) and returns its ref; with
// `out` null only reads past it. INVALID_INDEX for types not kept
// (pointers, function pointers) and for what does not fit or is damaged.
static u32 dn_read_ref(const DnMeta* m, DnBlob* b, DotnetTypes* out, u32 depth) {
    static const char* const k_elements[] = {
        0, "Void", "Boolean", "Char", "SByte", "Byte", "Int16", "UInt16", "Int32", "UInt32", "Int64", "UInt64",
        "Single", "Double", "String",
    };
    if (depth > 32) b->bad = 1;
    while (!b->bad && (dn_blob_peek(b) == 0x1F || dn_blob_peek(b) == 0x20)) {   // custom modifiers
        dn_blob_byte(b);
        dn_blob_uint(b);
    }
    u32 e = dn_blob_byte(b);
    if (b->bad) return INVALID_INDEX;
    if (e >= 0x01 && e <= 0x0E) return out && e != 0x01 ? dn_system_ref(out, k_elements[e]) : INVALID_INDEX;
    switch (e) {
    case 0x0F:   // PTR
        dn_read_ref(m, b, 0, depth + 1);
        return INVALID_INDEX;
    case 0x10:   // BYREF
    case 0x41:   // SENTINEL
    case 0x45:   // PINNED
        return dn_read_ref(m, b, out, depth + 1);
    case 0x11:   // VALUETYPE
    case 0x12: { // CLASS
        u32 coded = dn_blob_uint(b);
        if (!out || b->bad) return INVALID_INDEX;
        u32 tag = coded & 3;
        return tag > 1 ? INVALID_INDEX : dn_row_ref(m, out, tag == 0 ? T_TYPEDEF : T_TYPEREF, coded >> 2, INVALID_INDEX);
    }
    case 0x13:   // VAR
    case 0x1E: { // MVAR
        u32 n = dn_blob_uint(b);
        if (!out || b->bad) return INVALID_INDEX;
        return dn_ref(out, e == 0x13 ? DOTNET_REF_VAR : DOTNET_REF_MVAR, n, INVALID_INDEX, INVALID_INDEX, INVALID_INDEX);
    }
    case 0x14: {   // ARRAY: type rank sizes lower bounds
        u32 element = dn_read_ref(m, b, out, depth + 1);
        dn_blob_uint(b);
        u32 sizes = dn_blob_uint(b);
        for (u32 i = 0; i < sizes && !b->bad; ++i) dn_blob_uint(b);
        u32 bounds = dn_blob_uint(b);
        for (u32 i = 0; i < bounds && !b->bad; ++i) dn_blob_uint(b);
        if (!out || b->bad || element == INVALID_INDEX) return INVALID_INDEX;
        return dn_ref(out, DOTNET_REF_ARRAY, 0, INVALID_INDEX, element, INVALID_INDEX);
    }
    case 0x1D: {   // SZARRAY
        u32 element = dn_read_ref(m, b, out, depth + 1);
        if (!out || b->bad || element == INVALID_INDEX) return INVALID_INDEX;
        return dn_ref(out, DOTNET_REF_ARRAY, 0, INVALID_INDEX, element, INVALID_INDEX);
    }
    case 0x15: {   // GENERICINST: (CLASS | VALUETYPE) type count args
        dn_blob_byte(b);
        u32 coded = dn_blob_uint(b);
        u32 count = dn_blob_uint(b);
        u32 args[DN_REF_ARGS];
        u32 kept = 0;
        b32 complete = 1;
        for (u32 i = 0; i < count && !b->bad; ++i) {
            u32 a = dn_read_ref(m, b, out, depth + 1);
            if (a == INVALID_INDEX) complete = 0;
            if (kept < DN_REF_ARGS) args[kept++] = a;
            else complete = 0;
        }
        // An argument that did not fit (or could not be read) leaves the
        // whole type unknown rather than wrong.
        if (!out || b->bad || (coded & 3) > 1 || !complete) return INVALID_INDEX;
        // The arguments as a list, built from the last.
        u32 first = INVALID_INDEX;
        for (u32 i = kept; i-- > 0;) {
            first = dn_ref_with_next(out, args[i], first);
            if (first == INVALID_INDEX) return INVALID_INDEX;
        }
        return dn_row_ref(m, out, (coded & 3) == 0 ? T_TYPEDEF : T_TYPEREF, coded >> 2, first);
    }
    case 0x16: return out ? dn_system_ref(out, "TypedReference") : INVALID_INDEX;
    case 0x18: return out ? dn_system_ref(out, "IntPtr") : INVALID_INDEX;
    case 0x19: return out ? dn_system_ref(out, "UIntPtr") : INVALID_INDEX;
    case 0x1B: {   // FNPTR: a method signature
        u32 conv = dn_blob_byte(b);
        if (conv & 0x10) dn_blob_uint(b);
        u32 count = dn_blob_uint(b);
        for (u32 i = 0; i <= count && i <= 256 && !b->bad; ++i) dn_read_ref(m, b, 0, depth + 1);
        return INVALID_INDEX;
    }
    case 0x1C: return out ? dn_system_ref(out, "Object") : INVALID_INDEX;
    default:
        b->bad = 1;
        return INVALID_INDEX;
    }
}

// The ref of a TypeDefOrRef(OrSpec) coded index (an event's type).
static u32 dn_coded_ref(const DnMeta* m, DotnetTypes* out, u32 coded) {
    u32 tag = coded & 3, row = coded >> 2;
    if (tag == 0) return dn_row_ref(m, out, T_TYPEDEF, row, INVALID_INDEX);
    if (tag == 1) return dn_row_ref(m, out, T_TYPEREF, row, INVALID_INDEX);
    if (tag != 2 || !(m->ok & (1ull << T_TYPESPEC)) || !row || row > m->info.rows[T_TYPESPEC]) return INVALID_INDEX;
    DnBlob b;
    if (!dn_blob(m, dn_cell(m, T_TYPESPEC, row, 0), &b)) return INVALID_INDEX;
    return dn_read_ref(m, &b, out, 0);
}

// A field's type, from its signature.
static u32 dn_field_ref(const DnMeta* m, DotnetTypes* out, u32 field) {
    DnBlob b;
    if (!dn_blob(m, dn_cell(m, T_FIELD, field, 2), &b) || dn_blob_byte(&b) != 0x06) return INVALID_INDEX;
    return dn_read_ref(m, &b, out, 0);
}

// A property's type, from its signature.
static u32 dn_property_ref(const DnMeta* m, DotnetTypes* out, u32 property) {
    DnBlob b;
    if (!dn_blob(m, dn_cell(m, T_PROPERTY, property, 2), &b) || (dn_blob_byte(&b) & 0x0F) != 0x08) return INVALID_INDEX;
    dn_blob_uint(&b);   // parameters (an indexer's)
    return dn_read_ref(m, &b, out, 0);
}

static u32 dn_param(const DnMeta* m, u32 method, u32 sequence);

// A method's return type, and the type of its last out parameter.
static void dn_method_refs(const DnMeta* m, DotnetTypes* out, u32 method, u32* ret, u32* out_param) {
    *ret = *out_param = INVALID_INDEX;
    DnBlob b;
    if (!dn_blob(m, dn_cell(m, T_METHOD, method, 4), &b)) return;
    u32 conv = dn_blob_byte(&b);
    if (conv & 0x10) dn_blob_uint(&b);   // generic parameters
    u32 count = dn_blob_uint(&b);
    *ret = dn_read_ref(m, &b, out, 0);
    b32 params = (m->ok & (1ull << T_PARAM)) != 0;
    for (u32 i = 0; i < count && i < 256 && !b.bad; ++i) {
        // Only a by-ref parameter marked [Out] is read as a type.
        u32 at = b.at;
        while (at < b.len && (b.p[at] == 0x1F || b.p[at] == 0x20)) {
            DnBlob skip = b;
            skip.at = at + 1;
            dn_blob_uint(&skip);
            if (skip.bad) break;
            at = skip.at;
        }
        b32 by_ref = at < b.len && b.p[at] == 0x10;
        u32 p = by_ref && params ? dn_param(m, method, i + 1) : 0;
        b32 is_out = p && (dn_cell(m, T_PARAM, p, 0) & 0x2) && !(dn_cell(m, T_PARAM, p, 0) & 0x1);
        u32 r = dn_read_ref(m, &b, is_out ? out : 0, 0);
        if (is_out && r != INVALID_INDEX) *out_param = r;
    }
}

// Adds a member; returns its index, or INVALID_INDEX when it is not added
// (an overload of the member before it, a name that is not an identifier,
// or no room).
static u32 dn_add_member(DotnetTypes* out, String name, u8 kind, u8 flags) {
    if (!name.len || !dn_ident_char(name.data[0]) || (name.data[0] >= '0' && name.data[0] <= '9')) {
        return INVALID_INDEX;
    }
    for (u32 i = 0; i < name.len; ++i) {
        if (!dn_ident_char(name.data[i])) return INVALID_INDEX;   // explicit implementations, compiler names
    }
    u32 n = dn_name(out, name);
    if (n == INVALID_INDEX) return INVALID_INDEX;
    // Overloads are next to each other: one item.
    if (out->member_count && out->member_name[out->member_count - 1] == n) return INVALID_INDEX;
    if (out->member_count >= DOTNET_MAX_MEMBERS) {
        out->truncated = 1;
        return INVALID_INDEX;
    }
    u32 i = out->member_count++;
    out->member_name[i] = n;
    out->member_kind[i] = kind;
    out->member_flags[i] = flags;
    out->member_type[i] = INVALID_INDEX;
    out->member_out[i] = INVALID_INDEX;
    return i;
}

// TypeDef row `type`'s public fields, methods, properties and events.
static void dn_read_members(const DnMeta* m, u32 type, b32 is_enum, DotnetTypes* out) {
    u32 first = 0, end = 0;
    dn_list_range(m, T_TYPEDEF, type, 4, T_FIELD, &first, &end);
    for (u32 f = first; f < end; ++f) {
        u32 flags = dn_cell(m, T_FIELD, f, 0);
        if ((flags & 7) != 6 || (flags & 0x600)) continue;   // public, not special (an enum's value__)
        b32 is_static = (flags & (0x10 | 0x40)) != 0;
        u8 kind = is_enum && is_static ? (u8)SYMBOL_ENUMERATOR : (u8)SYMBOL_VARIABLE;
        u32 i = dn_add_member(out, dn_cell_string(m, T_FIELD, f, 1), kind, is_static ? DOTNET_MEMBER_STATIC : 0);
        if (i != INVALID_INDEX) out->member_type[i] = dn_field_ref(m, out, f);
    }
    dn_list_range(m, T_TYPEDEF, type, 5, T_METHOD, &first, &end);
    for (u32 f = first; f < end; ++f) {
        u32 flags = dn_cell(m, T_METHOD, f, 2);
        if ((flags & 7) != 6 || (flags & 0x800)) continue;   // public, not accessors, operators or constructors
        u32 i = dn_add_member(out, dn_cell_string(m, T_METHOD, f, 3), SYMBOL_FUNCTION,
                              (flags & 0x10) ? DOTNET_MEMBER_STATIC : 0);
        if (i != INVALID_INDEX) dn_method_refs(m, out, f, &out->member_type[i], &out->member_out[i]);
    }
    static const u32 maps[2][3] = { { T_PROPERTYMAP, T_PROPERTY, SYMBOL_PROPERTY },
                                    { T_EVENTMAP, T_EVENT, SYMBOL_VARIABLE } };
    for (u32 k = 0; k < 2; ++k) {
        u32 map = dn_map_row(m, maps[k][0], type);
        if (!map) continue;
        dn_list_range(m, maps[k][0], map, 1, maps[k][1], &first, &end);
        for (u32 p = first; p < end; ++p) {
            b32 is_static = 0;
            // HasSemantics: an event is tag 0, a property tag 1.
            b32 property = maps[k][1] == T_PROPERTY;
            if (!dn_accessor_public(m, (p << 1) | (property ? 1u : 0u), &is_static)) continue;
            u32 i = dn_add_member(out, dn_cell_string(m, maps[k][1], p, 1), (u8)maps[k][2],
                                  is_static ? DOTNET_MEMBER_STATIC : 0);
            if (i == INVALID_INDEX) continue;
            out->member_type[i] = property ? dn_property_ref(m, out, p) : dn_coded_ref(m, out, dn_cell(m, T_EVENT, p, 2));
        }
    }
}

// The public top-level types, with their members.
static void dn_read_types(const DnMeta* m, const DotnetNamespaces* ns, DotnetTypes* out) {
    static const u32 needed[] = { T_TYPEREF, T_TYPEDEF, T_FIELD, T_METHOD, T_PROPERTYMAP, T_PROPERTY, T_EVENTMAP,
                                  T_EVENT, T_METHODSEMANTICS };
    for (u32 i = 0; i < ARRAY_COUNT(needed); ++i) {
        if (!dn_table_ok(m, needed[i])) return;
    }
    // The indirection tables of unoptimized metadata are not followed.
    b32 members = !m->info.rows[T_FIELDPTR] && !m->info.rows[T_METHODPTR] && !m->info.rows[T_PROPERTYPTR] &&
                  !m->info.rows[T_EVENTPTR];
    u32 rows = m->info.rows[T_TYPEDEF];
    for (u32 r = 1; r <= rows; ++r) {
        u32 flags = dn_cell(m, T_TYPEDEF, r, 0);
        if ((flags & 7) != 1) continue;
        String name = dn_type_name(dn_cell_string(m, T_TYPEDEF, r, 1));
        u32 space = dotnet_namespaces_find(ns, dn_cell_string(m, T_TYPEDEF, r, 2));
        if (!name.len || space == INVALID_INDEX || space > 0xFFFF || !dn_ident_char(name.data[0])) continue;
        if (dotnet_types_find(out, space, name) != INVALID_INDEX) continue;   // the first assembly's
        if (out->type_count >= DOTNET_MAX_TYPES) {
            out->truncated = 1;
            return;
        }
        u32 n = dn_name(out, name);
        if (n == INVALID_INDEX) continue;
        // The base type: System.Enum makes an enum, System.ValueType a struct.
        u32 extends = dn_cell(m, T_TYPEDEF, r, 3);
        u32 tag = extends & 3, base = extends >> 2;
        String base_name = str_make("", 0), base_space = str_make("", 0);
        if (tag == 0 && base && base <= rows) {
            base_name = dn_cell_string(m, T_TYPEDEF, base, 1);
            base_space = dn_cell_string(m, T_TYPEDEF, base, 2);
        } else if (tag == 1 && base && base <= m->info.rows[T_TYPEREF]) {
            base_name = dn_cell_string(m, T_TYPEREF, base, 1);
            base_space = dn_cell_string(m, T_TYPEREF, base, 2);
        }
        base_name = dn_type_name(base_name);
        b32 system = base_space == STR("System");
        u8 kind = (flags & 0x20) ? (u8)SYMBOL_INTERFACE
                : system && base_name == STR("Enum") ? (u8)SYMBOL_ENUM
                : system && base_name == STR("ValueType") ? (u8)SYMBOL_STRUCT
                : (u8)SYMBOL_CLASS;
        u32 t = out->type_count++;
        out->type_name[t] = n;
        out->type_namespace[t] = (u16)space;
        out->type_kind[t] = kind;
        out->type_base_name[t] = base_name.len ? dn_name(out, base_name) : INVALID_INDEX;
        out->type_base_namespace[t] = base_space.len ? dn_name(out, base_space) : INVALID_INDEX;
        out->type_assembly[t] = (u16)MIN(out->assembly, 0xFFFFu);
        out->type_row[t] = r;
        out->type_first[t] = out->member_count;
        if (members) dn_read_members(m, r, kind == SYMBOL_ENUM, out);
        out->type_member_count[t] = out->member_count - out->type_first[t];
        u32 at = dn_type_hash(space, name);
        while (out->type_slots[at]) at = (at + 1) & (DOTNET_TYPE_SLOTS - 1);
        out->type_slots[at] = t + 1;
    }
}

// Lays out the tables stream of `metadata_bytes` (the metadata root and its
// streams, then which tables are present, their row counts and where the
// rows of each start, in table order). Returns 0 when it is not metadata.
static b32 dn_open(String metadata_bytes, DnMeta* meta) {
    memset(meta, 0, sizeof(*meta));
    const u8* m = (const u8*)metadata_bytes.data;
    u32 metadata_size = metadata_bytes.len;
    if (metadata_size < 20 || dn_u32(m) != 0x424A5342u) return 0;
    u32 version_length = dn_u32(m + 12);
    if (version_length > 255 || !dn_in(16 + (u64)version_length, 4, metadata_size)) return 0;
    u32 at = 16 + version_length;
    u32 stream_count = dn_u16(m + at + 2);
    at += 4;
    String tables = str_make("", 0), strings = str_make("", 0), blob = str_make("", 0);
    for (u32 s = 0; s < stream_count && s < 16; ++s) {
        if (!dn_in(at, 9, metadata_size)) return 0;
        u32 offset = dn_u32(m + at), size = dn_u32(m + at + 4);
        u32 name = at + 8;
        u32 end = name;
        while (end < metadata_size && m[end] && end - name < 32) ++end;
        if (end >= metadata_size || m[end]) return 0;
        String stream_name = str_make((const char*)m + name, end - name);
        at = name + ((end - name + 4) & ~3u);
        if (!dn_in(offset, size, metadata_size)) return 0;
        String bytes = str_make((const char*)m + offset, size);
        if (stream_name == STR("#~") || stream_name == STR("#-")) tables = bytes;
        else if (stream_name == STR("#Strings")) strings = bytes;
        else if (stream_name == STR("#Blob")) blob = bytes;
    }
    if (tables.len < 24 || !strings.len) return 0;

    const u8* t = (const u8*)tables.data;
    DnTables info;
    memset(&info, 0, sizeof(info));
    u32 heaps = t[6];
    info.string_size = (heaps & 1) ? 4 : 2;
    info.guid_size = (heaps & 2) ? 4 : 2;
    info.blob_size = (heaps & 4) ? 4 : 2;
    u64 valid = (u64)dn_u32(t + 8) | ((u64)dn_u32(t + 12) << 32);
    at = 24;
    for (u32 i = 0; i < 64; ++i) {
        if (!(valid & (1ull << i))) continue;
        if (!dn_in(at, 4, tables.len)) return 0;
        info.rows[i] = dn_u32(t + at);
        at += 4;
    }
    if (heaps & 0x40) at += 4;   // extra data some compilers write
    meta->t = t;
    meta->len = tables.len;
    meta->strings = strings;
    meta->blob = blob;
    meta->info = info;
    meta->sorted = (u64)dn_u32(t + 16) | ((u64)dn_u32(t + 20) << 32);
    u64 offset = at;
    for (u32 i = 0; i < T_KNOWN; ++i) {
        meta->at[i] = offset;
        offset += (u64)info.rows[i] * dn_row_size(&info, i);
        if (dn_table_ok(meta, i)) meta->ok |= 1ull << i;
    }
    // PropertyMap and EventMap need not be sorted (ECMA-335 II.22), and
    // compilers leave them out of the Sorted mask even though they write them
    // in TypeDef order, as Roslyn does. Ones that are in order are searched
    // like sorted tables; without this a real assembly had no properties or
    // events (`client.Messages`).
    static const u32 maps[] = { T_PROPERTYMAP, T_EVENTMAP };
    for (u32 k = 0; k < ARRAY_COUNT(maps); ++k) {
        u32 table = maps[k];
        if ((meta->sorted & (1ull << table)) || !(meta->ok & (1ull << table))) continue;
        b32 in_order = 1;
        for (u32 r = 2; r <= info.rows[table] && in_order; ++r) {
            in_order = dn_cell(meta, table, r - 1, 0) <= dn_cell(meta, table, r, 0);
        }
        if (in_order) meta->sorted |= 1ull << table;
    }
    return 1;
}

b32 dotnet_read_metadata(String metadata_bytes, DotnetNamespaces* out, DotnetTypes* types) {
    DnMeta meta;
    if (!dn_open(metadata_bytes, &meta)) return 0;
    const u8* t = meta.t;
    String tables = str_make((const char*)meta.t, (u32)meta.len);
    String strings = meta.strings;
    DnTables info = meta.info;
    u64 typedef_at = meta.at[T_TYPEDEF], exported_at = meta.at[T_EXPORTEDTYPE];

    // TypeDef: Flags, TypeName, TypeNamespace, ... Public types only (the
    // visibility is the low three bits: 1 is public, nested types have no
    // namespace).
    u32 row = dn_row_size(&info, T_TYPEDEF);
    if (!dn_in(typedef_at, (u64)info.rows[T_TYPEDEF] * row, tables.len)) return 0;
    for (u32 r = 0; r < info.rows[T_TYPEDEF]; ++r) {
        const u8* at_row = t + typedef_at + (u64)r * row;
        if ((dn_u32(at_row) & 7) != 1) continue;
        String ns = dn_heap_string(strings, dn_index(at_row + 4 + info.string_size, info.string_size));
        if (ns.len) dotnet_namespaces_add(out, ns);
    }
    if (types && types->type_slots) dn_read_types(&meta, out, types);
    // ExportedType: Flags, TypeDefId, TypeName, TypeNamespace, ...: the
    // types a facade forwards to another assembly (System.Runtime's to
    // System.Private.CoreLib) and public types of other modules.
    row = dn_row_size(&info, T_EXPORTEDTYPE);
    if (!dn_in(exported_at, (u64)info.rows[T_EXPORTEDTYPE] * row, tables.len)) return 1;
    for (u32 r = 0; r < info.rows[T_EXPORTEDTYPE]; ++r) {
        const u8* at_row = t + exported_at + (u64)r * row;
        u32 flags = dn_u32(at_row);
        if ((flags & 7) != 1 && !(flags & 0x00200000u)) continue;
        String ns = dn_heap_string(strings, dn_index(at_row + 8 + info.string_size, info.string_size));
        if (ns.len) dotnet_namespaces_add(out, ns);
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Metadata as source (Go To Definition).

// A row of `table`'s `column`, 0 when the row or table is not there.
static u32 dn_get(const DnMeta* m, u32 table, u32 row, u32 column) {
    if (table >= T_KNOWN || !(m->ok & (1ull << table)) || row == 0 || row > m->info.rows[table]) return 0;
    return dn_cell(m, table, row, column);
}

// Rows of `table` whose `column` is `key`, in order: a binary search when the
// table is sorted, else a scan.
struct DnRows {
    u32 table, column, key;
    u32 next;
    b32 sorted;
};

static void dn_rows_begin(const DnMeta* m, DnRows* it, u32 table, u32 column, u32 key) {
    it->table = table;
    it->column = column;
    it->key = key;
    it->sorted = (m->sorted & (1ull << table)) != 0;
    it->next = (m->ok & (1ull << table)) ? (it->sorted ? dn_lower_bound(m, table, column, key) : 1u)
                                         : m->info.rows[table] + 1;
}

static u32 dn_rows_next(const DnMeta* m, DnRows* it) {
    u32 rows = m->info.rows[it->table];
    while (it->next <= rows) {
        u32 r = it->next++;
        u32 v = dn_cell(m, it->table, r, it->column);
        if (v == it->key) return r;
        if (it->sorted) break;
    }
    it->next = rows + 1;
    return 0;
}

// Text written up to a capacity; what does not fit sets `full`.
struct DnText {
    char* p;
    u32   len;
    u32   cap;
    b32   full;
};

static void dn_put(DnText* o, const char* s, u32 n) {
    if (o->full || o->len > o->cap || n > o->cap - o->len) {
        o->full = 1;
        return;
    }
    memcpy(o->p + o->len, s, n);
    o->len += n;
}

static void dn_puts(DnText* o, String s) { dn_put(o, s.data, s.len); }
static void dn_putz(DnText* o, const char* s) { dn_put(o, s, (u32)strlen(s)); }

static void dn_putf(DnText* o, const char* format, ...) {
    char buffer[64];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    if (n > 0) dn_put(o, buffer, (u32)MIN((u32)n, (u32)sizeof(buffer) - 1));
}

static void dn_indent(DnText* o, u32 depth) {
    for (u32 i = 0; i < depth; ++i) dn_putz(o, "    ");
}

#define DN_SOURCE_IMPORTS 64
#define DN_SOURCE_DEPTH 4      // nested types shown inside each other
#define DN_SOURCE_RESERVE 256  // kept for the closing lines when members do not fit
#define DN_SOURCE_USINGS KB(8) // the usings' lines at most (an eighth of a smaller text)

struct DnSource {
    const DnMeta* m;
    DnText* out;
    String  own_ns;             // the shown type's namespace (needs no using)
    u32     generic_type;       // the TypeDef whose generic parameters VAR names
    u32     generic_method;     // the MethodDef whose generic parameters MVAR names
    String  member;             // the member asked for
    u32     member_at;          // where its name was written, INVALID_INDEX until then
    u32     type_at;            // where the type's name was written
    u32     shown;              // the TypeDef shown
    u32     dropped;            // members left out (full)
    b32     external_init;      // the type just read had modreq(IsExternalInit)
    u32     import_count;
    u32     import_bytes;       // of their using lines
    u32     import_cap;
    String  imports[DN_SOURCE_IMPORTS];
};

// A namespace the text names a type of; more than fit get no using.
static void dn_import(DnSource* s, String ns) {
    if (!ns.len || ns == s->own_ns) return;
    for (u32 i = 0; i < s->import_count; ++i) {
        if (s->imports[i] == ns) return;
    }
    u32 bytes = ns.len + 8;   // "using " ns ";\n"
    if (s->import_count >= DN_SOURCE_IMPORTS || bytes > s->import_cap - s->import_bytes) return;
    s->imports[s->import_count++] = ns;
    s->import_bytes += bytes;
}

// C#'s name for a System type ("int" for System.Int32), or "".
static String dn_alias(String ns, String name) {
    static const char* const k_aliases[][2] = {
        { "Object", "object" }, { "String", "string" }, { "Boolean", "bool" },   { "Char", "char" },
        { "SByte", "sbyte" },   { "Byte", "byte" },     { "Int16", "short" },    { "UInt16", "ushort" },
        { "Int32", "int" },     { "UInt32", "uint" },   { "Int64", "long" },     { "UInt64", "ulong" },
        { "Single", "float" },  { "Double", "double" }, { "Decimal", "decimal" }, { "Void", "void" },
        { "IntPtr", "nint" },   { "UIntPtr", "nuint" },
    };
    if (ns != STR("System")) return str_make("", 0);
    for (u32 i = 0; i < ARRAY_COUNT(k_aliases); ++i) {
        if (name == str_cstr(k_aliases[i][0])) return str_cstr(k_aliases[i][1]);
    }
    return str_make("", 0);
}

// The TypeDef that encloses nested TypeDef `row`, or 0.
static u32 dn_enclosing(const DnMeta* m, u32 row) {
    DnRows it;
    dn_rows_begin(m, &it, T_NESTEDCLASS, 0, row);
    u32 r = dn_rows_next(m, &it);
    u32 outer = r ? dn_cell(m, T_NESTEDCLASS, r, 1) : 0;
    return outer != row ? outer : 0;
}

// The namespace and name of a TypeDefOrRef coded index (tag 0 TypeDef, 1
// TypeRef); 0 for a TypeSpec or a row that is not there.
static b32 dn_coded_name(const DnMeta* m, u32 coded, String* ns, String* name) {
    u32 tag = coded & 3, row = coded >> 2;
    u32 table = tag == 0 ? (u32)T_TYPEDEF : tag == 1 ? (u32)T_TYPEREF : (u32)T_NONE;
    if (table == T_NONE || !row || row > m->info.rows[table] || !(m->ok & (1ull << table))) return 0;
    *name = dn_type_name(dn_cell_string(m, table, row, 1));
    *ns = dn_cell_string(m, table, row, 2);
    return 1;
}

static b32 dn_coded_is(const DnMeta* m, u32 coded, const char* ns, const char* name) {
    String n, space;
    return dn_coded_name(m, coded, &space, &n) && space == str_cstr(ns) && n == str_cstr(name);
}

static void dn_put_type(DnSource* s, DnBlob* b, u32 depth);

// A type's name: "Outer.Inner" for nested types, C#'s alias for System types.
static void dn_put_type_row(DnSource* s, u32 table, u32 row, u32 depth) {
    const DnMeta* m = s->m;
    if (!row || row > m->info.rows[table] || !(m->ok & (1ull << table)) || depth > 8) {
        dn_putz(s->out, "?");
        return;
    }
    String name = dn_type_name(dn_cell_string(m, table, row, 1));
    String ns = dn_cell_string(m, table, row, 2);
    u32 outer = 0;
    if (table == T_TYPEDEF) {
        outer = dn_enclosing(m, row);
    } else {
        u32 scope = dn_cell(m, T_TYPEREF, row, 0);
        if ((scope & 3) == 3 && (scope >> 2) != row) outer = scope >> 2;   // ResolutionScope: a TypeRef
    }
    if (outer) {
        dn_put_type_row(s, table, outer, depth + 1);
        dn_putz(s->out, ".");
    } else {
        String alias = dn_alias(ns, name);
        if (alias.len) {
            dn_puts(s->out, alias);
            return;
        }
        dn_import(s, ns);
    }
    dn_puts(s->out, name.len ? name : STR("?"));
}

// A TypeDefOrRef(OrSpec) coded index.
static void dn_put_coded(DnSource* s, u32 coded, u32 depth) {
    u32 tag = coded & 3, row = coded >> 2;
    if (tag == 0) {
        dn_put_type_row(s, T_TYPEDEF, row, depth);
    } else if (tag == 1) {
        dn_put_type_row(s, T_TYPEREF, row, depth);
    } else if (tag == 2 && depth < 16) {
        DnBlob b;
        if (dn_blob(s->m, dn_get(s->m, T_TYPESPEC, row, 0), &b)) dn_put_type(s, &b, depth + 1);
        else dn_putz(s->out, "?");
    } else {
        dn_putz(s->out, "?");
    }
}

// The name of generic parameter `number` of `owner` (TypeOrMethodDef coded).
static String dn_generic_name(const DnMeta* m, u32 owner, u32 number) {
    DnRows it;
    dn_rows_begin(m, &it, T_GENERICPARAM, 2, owner);
    for (u32 r = dn_rows_next(m, &it); r; r = dn_rows_next(m, &it)) {
        if (dn_cell(m, T_GENERICPARAM, r, 0) == number) return dn_cell_string(m, T_GENERICPARAM, r, 3);
    }
    return str_make("", 0);
}

static void dn_put_generic_param(DnSource* s, u32 owner, u32 number, const char* fallback) {
    String name = dn_generic_name(s->m, owner, number);
    if (name.len) {
        dn_puts(s->out, name);
    } else {
        dn_putz(s->out, fallback);
        dn_putf(s->out, "%u", number);
    }
}

// Custom modifiers before a type; notes modreq(IsExternalInit) (an init accessor).
static void dn_skip_modifiers(DnSource* s, DnBlob* b) {
    while (!b->bad && (dn_blob_peek(b) == 0x1F || dn_blob_peek(b) == 0x20)) {
        dn_blob_byte(b);
        u32 coded = dn_blob_uint(b);
        if (dn_coded_is(s->m, coded, "System.Runtime.CompilerServices", "IsExternalInit")) s->external_init = 1;
    }
}

static void dn_put_method_sig_tail(DnSource* s, DnBlob* b, u32 count, u32 depth);

// A Type of a signature (II.23.2.12).
static void dn_put_type(DnSource* s, DnBlob* b, u32 depth) {
    static const char* const k_elements[] = {
        0, "void", "bool", "char", "sbyte", "byte", "short", "ushort", "int", "uint", "long", "ulong", "float",
        "double", "string",
    };
    DnText* o = s->out;
    if (depth > 32) b->bad = 1;
    dn_skip_modifiers(s, b);
    u32 e = dn_blob_byte(b);
    if (b->bad) {
        dn_putz(o, "?");
        return;
    }
    if (e >= 0x01 && e <= 0x0E) {
        dn_putz(o, k_elements[e]);
        return;
    }
    switch (e) {
    case 0x0F:   // PTR
        dn_put_type(s, b, depth + 1);
        dn_putz(o, "*");
        break;
    case 0x10:   // BYREF
        dn_putz(o, "ref ");
        dn_put_type(s, b, depth + 1);
        break;
    case 0x11:   // VALUETYPE
    case 0x12:   // CLASS
        dn_put_coded(s, dn_blob_uint(b), depth + 1);
        break;
    case 0x13: dn_put_generic_param(s, s->generic_type << 1, dn_blob_uint(b), "T"); break;
    case 0x1E: dn_put_generic_param(s, (s->generic_method << 1) | 1, dn_blob_uint(b), "M"); break;
    case 0x14: {   // ARRAY: type rank sizes lower bounds
        dn_put_type(s, b, depth + 1);
        u32 rank = dn_blob_uint(b);
        u32 sizes = dn_blob_uint(b);
        for (u32 i = 0; i < sizes && !b->bad; ++i) dn_blob_uint(b);
        u32 bounds = dn_blob_uint(b);
        for (u32 i = 0; i < bounds && !b->bad; ++i) dn_blob_uint(b);
        dn_putz(o, "[");
        for (u32 i = 1; i < rank && i < 32; ++i) dn_putz(o, ",");
        dn_putz(o, "]");
        break;
    }
    case 0x15: {   // GENERICINST: (CLASS | VALUETYPE) type count args
        dn_blob_byte(b);
        u32 coded = dn_blob_uint(b);
        u32 count = dn_blob_uint(b);
        if (count == 1 && dn_coded_is(s->m, coded, "System", "Nullable")) {
            dn_put_type(s, b, depth + 1);
            dn_putz(o, "?");
            break;
        }
        dn_put_coded(s, coded, depth + 1);
        dn_putz(o, "<");
        for (u32 i = 0; i < count && !b->bad; ++i) {
            if (i) dn_putz(o, ", ");
            dn_put_type(s, b, depth + 1);
        }
        dn_putz(o, ">");
        break;
    }
    case 0x16: dn_putz(o, "TypedReference"); break;
    case 0x18: dn_putz(o, "nint"); break;
    case 0x19: dn_putz(o, "nuint"); break;
    case 0x1B: {   // FNPTR: a method signature
        u32 conv = dn_blob_byte(b);
        if (conv & 0x10) dn_blob_uint(b);
        u32 count = dn_blob_uint(b);
        dn_putz(o, "delegate*<");
        DnText* saved = s->out;
        // The return type comes last in C#: written after the parameters.
        char ret_text[256];
        DnText ret = { ret_text, 0, sizeof(ret_text), 0 };
        s->out = &ret;
        dn_put_type(s, b, depth + 1);
        s->out = saved;
        dn_put_method_sig_tail(s, b, count, depth + 1);
        if (count) dn_putz(o, ", ");
        dn_put(o, ret.p, ret.len);
        dn_putz(o, ">");
        break;
    }
    case 0x1C: dn_putz(o, "object"); break;
    case 0x1D:   // SZARRAY
        dn_put_type(s, b, depth + 1);
        dn_putz(o, "[]");
        break;
    case 0x41:   // SENTINEL, PINNED: what follows
    case 0x45: dn_put_type(s, b, depth + 1); break;
    default:
        b->bad = 1;
        dn_putz(o, "?");
        break;
    }
}

// The parameter types of a function pointer, comma separated.
static void dn_put_method_sig_tail(DnSource* s, DnBlob* b, u32 count, u32 depth) {
    for (u32 i = 0; i < count && i < 256 && !b->bad; ++i) {
        if (i) dn_putz(s->out, ", ");
        dn_put_type(s, b, depth);
    }
}

// Whether `parent` (a HasCustomAttribute coded index) has the attribute
// `name` of System or System.Runtime.CompilerServices.
static u32 dn_method_owner(const DnMeta* m, u32 method);

static b32 dn_has_attribute(const DnMeta* m, u32 parent, const char* name) {
    DnRows it;
    dn_rows_begin(m, &it, T_CUSTOMATTRIBUTE, 0, parent);
    for (u32 r = dn_rows_next(m, &it); r; r = dn_rows_next(m, &it)) {
        u32 type = dn_cell(m, T_CUSTOMATTRIBUTE, r, 1);
        u32 tag = type & 7, row = type >> 3;
        String ns, n;
        if (tag == 3) {   // a MemberRef: its class
            u32 klass = dn_get(m, T_MEMBERREF, row, 0);
            u32 ktag = klass & 7, krow = klass >> 3;
            if (ktag > 1 || !dn_coded_name(m, (krow << 2) | (ktag == 0 ? 0u : 1u), &ns, &n)) continue;
        } else if (tag == 2) {   // a MethodDef: the type that declares it
            u32 owner = dn_method_owner(m, row);
            if (!owner || !dn_coded_name(m, owner << 2, &ns, &n)) continue;
        } else {
            continue;
        }
        if (n == str_cstr(name) && (ns == STR("System") || ns == STR("System.Runtime.CompilerServices"))) return 1;
    }
    return 0;
}

// The TypeDef whose method list holds MethodDef `method`, or 0.
static u32 dn_method_owner(const DnMeta* m, u32 method) {
    u32 rows = m->info.rows[T_TYPEDEF];
    if (!(m->ok & (1ull << T_TYPEDEF)) || !rows) return 0;
    u32 lo = 1, hi = rows + 1;   // the last row whose MethodList is at most `method`
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        if (dn_cell(m, T_TYPEDEF, mid, 5) <= method) lo = mid + 1;
        else hi = mid;
    }
    return lo > 1 ? lo - 1 : 0;
}

// A constant's value (Constant table) for a HasConstant coded index.
static b32 dn_put_constant(DnSource* s, u32 parent) {
    const DnMeta* m = s->m;
    DnRows it;
    dn_rows_begin(m, &it, T_CONSTANT, 1, parent);
    u32 r = dn_rows_next(m, &it);
    if (!r) return 0;
    u32 type = dn_cell(m, T_CONSTANT, r, 0) & 0xFF;
    DnBlob b;
    if (!dn_blob(m, dn_cell(m, T_CONSTANT, r, 2), &b)) return 0;
    DnText* o = s->out;
    u64 v = 0;
    u32 size = type == 0x02 || type == 0x04 || type == 0x05 ? 1u
             : type == 0x03 || type == 0x06 || type == 0x07 ? 2u
             : type == 0x08 || type == 0x09 || type == 0x0C ? 4u
             : type == 0x0A || type == 0x0B || type == 0x0D ? 8u : 0u;
    if (size) {
        if (b.len < size) return 0;
        for (u32 i = 0; i < size; ++i) v |= (u64)b.p[i] << (8 * i);
    }
    switch (type) {
    case 0x02: dn_putz(o, v ? "true" : "false"); break;
    case 0x03:
        if (v >= 0x20 && v < 0x7F && v != '\'' && v != '\\') dn_putf(o, "'%c'", (int)v);
        else dn_putf(o, "'\\u%04X'", (u32)v);
        break;
    case 0x04: dn_putf(o, "%d", (int)(s8)v); break;
    case 0x05: dn_putf(o, "%u", (u32)v); break;
    case 0x06: dn_putf(o, "%d", (int)(s16)v); break;
    case 0x07: dn_putf(o, "%u", (u32)v); break;
    case 0x08: dn_putf(o, "%d", (int)(s32)v); break;
    case 0x09: dn_putf(o, "%u", (u32)v); break;
    case 0x0A: dn_putf(o, "%lld", (long long)(s64)v); break;
    case 0x0B: dn_putf(o, "%llu", (unsigned long long)v); break;
    case 0x0C:
    case 0x0D: {
        f64 d;
        if (type == 0x0C) {
            u32 bits = (u32)v;
            f32 f;
            memcpy(&f, &bits, 4);
            d = f;
        } else {
            memcpy(&d, &v, 8);
        }
        const char* kind = type == 0x0C ? "float" : "double";
        if (d != d) dn_putf(o, "%s.NaN", kind);
        else if (d > 1.7976931348623157e308) dn_putf(o, "%s.PositiveInfinity", kind);
        else if (d < -1.7976931348623157e308) dn_putf(o, "%s.NegativeInfinity", kind);
        else dn_putf(o, type == 0x0C ? "%.9gF" : "%.17g", d);
        break;
    }
    case 0x0E: {   // UTF-16 text
        dn_putz(o, "\"");
        for (u32 i = 0; i + 1 < b.len; i += 2) {
            u32 c = (u32)b.p[i] | ((u32)b.p[i + 1] << 8);
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < b.len) {
                u32 low = (u32)b.p[i + 2] | ((u32)b.p[i + 3] << 8);
                if (low >= 0xDC00 && low < 0xE000) {
                    c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
                    i += 2;
                }
            }
            char u[4];
            u32 n = 0;
            if (c == '"' || c == '\\') {
                u[0] = '\\';
                u[1] = (char)c;
                n = 2;
            } else if (c < 0x20 || (c >= 0xD800 && c < 0xE000)) {
                dn_putf(o, "\\u%04X", c);
            } else if (c < 0x80) {
                u[n++] = (char)c;
            } else if (c < 0x800) {
                u[n++] = (char)(0xC0 | (c >> 6));
                u[n++] = (char)(0x80 | (c & 0x3F));
            } else if (c < 0x10000) {
                u[n++] = (char)(0xE0 | (c >> 12));
                u[n++] = (char)(0x80 | ((c >> 6) & 0x3F));
                u[n++] = (char)(0x80 | (c & 0x3F));
            } else {
                u[n++] = (char)(0xF0 | (c >> 18));
                u[n++] = (char)(0x80 | ((c >> 12) & 0x3F));
                u[n++] = (char)(0x80 | ((c >> 6) & 0x3F));
                u[n++] = (char)(0x80 | (c & 0x3F));
            }
            dn_put(o, u, n);
        }
        dn_putz(o, "\"");
        break;
    }
    case 0x12: dn_putz(o, "null"); break;
    default: return 0;
    }
    return 1;
}

// Writes the name of a member; the first one named `s->member` is where
// Go To Definition puts the caret.
static void dn_put_member_name(DnSource* s, String name) {
    if (s->member_at == INVALID_INDEX && s->member.len && name == s->member && !s->out->full) {
        s->member_at = s->out->len;
    }
    dn_puts(s->out, name);
}

// `<T, U>` of a type (with variance) or method.
static void dn_put_generic_params(DnSource* s, u32 owner, b32 variance) {
    const DnMeta* m = s->m;
    DnRows it;
    dn_rows_begin(m, &it, T_GENERICPARAM, 2, owner);
    u32 n = 0;
    for (u32 r = dn_rows_next(m, &it); r && n < 256; r = dn_rows_next(m, &it), ++n) {
        dn_putz(s->out, n ? ", " : "<");
        u32 flags = dn_cell(m, T_GENERICPARAM, r, 1);
        if (variance && (flags & 3) == 1) dn_putz(s->out, "out ");
        if (variance && (flags & 3) == 2) dn_putz(s->out, "in ");
        String name = dn_cell_string(m, T_GENERICPARAM, r, 3);
        dn_puts(s->out, name.len ? name : STR("T"));
    }
    if (n) dn_putz(s->out, ">");
}

// ` where T : class, IComparable<T>, new()` for each constrained parameter.
static void dn_put_constraints(DnSource* s, u32 owner) {
    const DnMeta* m = s->m;
    DnRows it;
    dn_rows_begin(m, &it, T_GENERICPARAM, 2, owner);
    u32 n = 0;
    for (u32 r = dn_rows_next(m, &it); r && n < 256; r = dn_rows_next(m, &it), ++n) {
        u32 flags = dn_cell(m, T_GENERICPARAM, r, 1);
        b32 is_struct = (flags & 0x08) != 0;
        u32 parts = 0;
        DnRows c;
        dn_rows_begin(m, &c, T_GENERICPARAMCONSTRAINT, 0, r);
        u32 first = dn_rows_next(m, &c);
        if (!(flags & 0x1C) && !first) continue;
        dn_putz(s->out, " where ");
        String name = dn_cell_string(m, T_GENERICPARAM, r, 3);
        dn_puts(s->out, name.len ? name : STR("T"));
        dn_putz(s->out, " : ");
        if (flags & 0x04) {
            dn_putz(s->out, "class");
            ++parts;
        } else if (is_struct) {
            dn_putz(s->out, "struct");
            ++parts;
        }
        for (u32 k = first; k && parts < 64; k = dn_rows_next(m, &c)) {
            u32 coded = dn_cell(m, T_GENERICPARAMCONSTRAINT, k, 1);
            if (is_struct && dn_coded_is(m, coded, "System", "ValueType")) continue;
            if (parts++) dn_putz(s->out, ", ");
            dn_put_coded(s, coded, 0);
        }
        if ((flags & 0x10) && !is_struct) {
            if (parts++) dn_putz(s->out, ", ");
            dn_putz(s->out, "new()");
        }
    }
}

static b32 dn_visible(u32 access) {
    return access == 6 || access == 4 || access == 5;   // public, family, family or assembly
}

static void dn_put_access(DnText* o, u32 access) {
    dn_putz(o, access == 6 ? "public " : "protected ");
}

// `static`, `abstract`, `virtual`, `override` ... of a method's flags.
static void dn_put_method_modifiers(DnText* o, u32 flags, b32 in_interface) {
    b32 is_static = (flags & 0x10) != 0, is_abstract = (flags & 0x400) != 0, is_virtual = (flags & 0x40) != 0;
    b32 is_final = (flags & 0x20) != 0, new_slot = (flags & 0x100) != 0;
    if (in_interface) {
        if (is_static) dn_putz(o, is_abstract ? "static abstract " : is_virtual ? "static virtual " : "static ");
        return;
    }
    if (is_static) dn_putz(o, "static ");
    else if (is_abstract) dn_putz(o, new_slot ? "abstract " : "abstract override ");
    else if (is_virtual && !new_slot) dn_putz(o, is_final ? "sealed override " : "override ");
    else if (is_virtual && !is_final) dn_putz(o, "virtual ");
}

// The Param row of sequence `sequence` of a method (0 is its return), or 0.
static u32 dn_param(const DnMeta* m, u32 method, u32 sequence) {
    u32 first = 0, end = 0;
    if (!(m->ok & (1ull << T_METHOD)) || !method || method > m->info.rows[T_METHOD]) return 0;
    dn_list_range(m, T_METHOD, method, 5, T_PARAM, &first, &end);
    for (u32 p = first; p < end && p - first < 1024; ++p) {
        if (dn_cell(m, T_PARAM, p, 1) == sequence) return p;
    }
    return 0;
}

// `(int index, out T value, params object[] args)`: the parameters of
// `method` read from a signature at its parameters. With `brackets` an
// indexer's `[...]`; `skip_last` leaves out a setter's value.
static void dn_put_params(DnSource* s, DnBlob* b, u32 count, u32 method, b32 extension, b32 brackets) {
    const DnMeta* m = s->m;
    DnText* o = s->out;
    dn_putz(o, brackets ? "[" : "(");
    for (u32 i = 1; i <= count && i <= 1024 && !b->bad; ++i) {
        if (i > 1) dn_putz(o, ", ");
        u32 p = dn_param(m, method, i);
        u32 flags = p ? dn_cell(m, T_PARAM, p, 0) : 0;
        if (i == 1 && extension) dn_putz(o, "this ");
        if (p && dn_has_attribute(m, (p << 5) | 4, "ParamArrayAttribute")) dn_putz(o, "params ");
        dn_skip_modifiers(s, b);
        if (dn_blob_peek(b) == 0x10) {   // BYREF: ref, out or in
            dn_blob_byte(b);
            dn_putz(o, (flags & 2) ? "out " : (flags & 1) ? "in " : "ref ");
        }
        dn_put_type(s, b, 0);
        dn_putz(o, " ");
        String name = p ? dn_cell_string(m, T_PARAM, p, 2) : str_make("", 0);
        if (name.len) dn_puts(o, name);
        else dn_putf(o, "arg%u", i);
        if (p && (flags & 0x1000)) {
            u32 mark = o->len;
            dn_putz(o, " = ");
            if (!dn_put_constant(s, (p << 2) | 1)) o->len = mark;
        }
    }
    dn_putz(o, brackets ? "]" : ")");
}

// C#'s operator for an op_ method, "" for none ("implicit"/"explicit" for conversions).
static String dn_operator(String name) {
    static const char* const k_operators[][2] = {
        { "op_Addition", "+" },        { "op_Subtraction", "-" },     { "op_Multiply", "*" },
        { "op_Division", "/" },        { "op_Modulus", "%" },         { "op_BitwiseAnd", "&" },
        { "op_BitwiseOr", "|" },       { "op_ExclusiveOr", "^" },     { "op_LeftShift", "<<" },
        { "op_RightShift", ">>" },     { "op_UnsignedRightShift", ">>>" }, { "op_Equality", "==" },
        { "op_Inequality", "!=" },     { "op_LessThan", "<" },        { "op_GreaterThan", ">" },
        { "op_LessThanOrEqual", "<=" }, { "op_GreaterThanOrEqual", ">=" }, { "op_UnaryNegation", "-" },
        { "op_UnaryPlus", "+" },       { "op_LogicalNot", "!" },      { "op_OnesComplement", "~" },
        { "op_Increment", "++" },      { "op_Decrement", "--" },      { "op_True", "true" },
        { "op_False", "false" },       { "op_Implicit", "implicit" }, { "op_Explicit", "explicit" },
        { "op_CheckedAddition", "checked +" }, { "op_CheckedSubtraction", "checked -" },
        { "op_CheckedMultiply", "checked *" }, { "op_CheckedDivision", "checked /" },
        { "op_CheckedUnaryNegation", "checked -" }, { "op_CheckedIncrement", "checked ++" },
        { "op_CheckedDecrement", "checked --" }, { "op_CheckedExplicit", "explicit" },
    };
    for (u32 i = 0; i < ARRAY_COUNT(k_operators); ++i) {
        if (name == str_cstr(k_operators[i][0])) return str_cstr(k_operators[i][1]);
    }
    return str_make("", 0);
}

enum DnMethodShape {
    DN_METHOD = 0,
    DN_CONSTRUCTOR,
    DN_OPERATOR,
    DN_FINALIZER,
    DN_DELEGATE,     // a delegate type, from its Invoke method
};

// One method declaration (without indentation or the line's end).
static void dn_put_method(DnSource* s, u32 method, u32 shape, String type_name, u32 type_row, b32 in_interface) {
    const DnMeta* m = s->m;
    DnText* o = s->out;
    u32 flags = dn_cell(m, T_METHOD, method, 2);
    String name = dn_cell_string(m, T_METHOD, method, 3);
    s->generic_method = method;
    DnBlob b;
    dn_blob(m, dn_cell(m, T_METHOD, method, 4), &b);
    u32 conv = dn_blob_byte(&b);
    if (conv & 0x10) dn_blob_uint(&b);
    u32 count = dn_blob_uint(&b);
    if (shape == DN_DELEGATE) {
        dn_putz(o, (dn_cell(m, T_TYPEDEF, type_row, 0) & 7) == 4 ? "protected delegate " : "public delegate ");
    } else {
        if (!in_interface) dn_put_access(o, flags & 7);
        if (shape != DN_CONSTRUCTOR && shape != DN_FINALIZER) dn_put_method_modifiers(o, flags, in_interface);
        else if (shape == DN_CONSTRUCTOR && (flags & 0x10)) dn_putz(o, "static ");
    }
    String op = shape == DN_OPERATOR ? dn_operator(name) : str_make("", 0);
    b32 conversion = op == STR("implicit") || op == STR("explicit");
    if (shape == DN_CONSTRUCTOR || shape == DN_FINALIZER) {
        dn_skip_modifiers(s, &b);
        dn_blob_byte(&b);   // void
        if (shape == DN_FINALIZER) dn_putz(o, "~");
        dn_put_member_name(s, type_name);
    } else if (conversion) {
        // `implicit operator Target(Source value)`: found by its metadata name.
        dn_puts(o, op);
        dn_putz(o, " operator ");
        if (s->member_at == INVALID_INDEX && s->member.len && name == s->member && !o->full) s->member_at = o->len;
        dn_put_type(s, &b, 0);
    } else {
        dn_put_type(s, &b, 0);
        dn_putz(o, " ");
        if (op.len) {
            if (s->member_at == INVALID_INDEX && s->member.len && name == s->member && !o->full) s->member_at = o->len;
            dn_putz(o, "operator ");
            dn_puts(o, op);
        } else if (shape == DN_DELEGATE) {
            dn_put_member_name(s, type_name);
            dn_put_generic_params(s, type_row << 1, 1);
        } else {
            dn_put_member_name(s, name);
            dn_put_generic_params(s, (method << 1) | 1, 0);
        }
    }
    b32 extension = (flags & 0x10) && dn_has_attribute(m, method << 5, "ExtensionAttribute");
    if (shape == DN_FINALIZER) dn_putz(o, "()");
    else dn_put_params(s, &b, count, method, extension, 0);
    if (shape == DN_DELEGATE) dn_put_constraints(s, type_row << 1);
    else if (shape == DN_METHOD) dn_put_constraints(s, (method << 1) | 1);
    dn_putz(o, ";");
    s->generic_method = 0;
}

static void dn_source_type(DnSource* s, u32 row, u32 depth);

// Ends a member's line; when it did not fit, takes it back and counts it.
static void dn_end_member(DnSource* s, u32 mark) {
    dn_putz(s->out, "\n");
    if (s->out->full) {
        s->out->len = mark;
        if (s->member_at != INVALID_INDEX && s->member_at >= mark) s->member_at = INVALID_INDEX;
        ++s->dropped;
    }
}

// The accessor of a property or event (MethodSemantics `semantics`: 1
// setter, 2 getter, 8 adder) and its flags; 0 when it has none.
static u32 dn_accessor(const DnMeta* m, u32 association, u32 semantics) {
    DnRows it;
    dn_rows_begin(m, &it, T_METHODSEMANTICS, 2, association);
    for (u32 r = dn_rows_next(m, &it); r; r = dn_rows_next(m, &it)) {
        if (!(dn_cell(m, T_METHODSEMANTICS, r, 0) & semantics)) continue;
        u32 method = dn_cell(m, T_METHODSEMANTICS, r, 1);
        if (method && method <= m->info.rows[T_METHOD]) return method;
    }
    return 0;
}

// Whether a setter is `init` (its return type has modreq(IsExternalInit)).
static b32 dn_init_setter(DnSource* s, u32 setter) {
    DnBlob b;
    if (!dn_blob(s->m, dn_cell(s->m, T_METHOD, setter, 4), &b)) return 0;
    u32 conv = dn_blob_byte(&b);
    if (conv & 0x10) dn_blob_uint(&b);
    dn_blob_uint(&b);
    s->external_init = 0;
    dn_skip_modifiers(s, &b);
    return s->external_init;
}

static void dn_source_members(DnSource* s, u32 row, u32 depth, b32 is_interface, b32 is_enum, String type_name) {
    const DnMeta* m = s->m;
    DnText* o = s->out;
    u32 first = 0, end = 0;
    // Fields: an enum's values, constants, then the others.
    dn_list_range(m, T_TYPEDEF, row, 4, T_FIELD, &first, &end);
    u32 values = 0;
    for (u32 f = first; f < end; ++f) values += is_enum && (dn_cell(m, T_FIELD, f, 0) & 0x50) == 0x50 ? 1u : 0u;
    u32 written = 0;
    for (u32 f = first; f < end; ++f) {
        u32 flags = dn_cell(m, T_FIELD, f, 0);
        if (!dn_visible(flags & 7) || (flags & 0x600)) continue;   // value__ is special
        u32 mark = o->len;
        dn_indent(o, depth + 1);
        if (is_enum && (flags & 0x50) == 0x50) {
            dn_put_member_name(s, dn_cell_string(m, T_FIELD, f, 1));
            u32 at = o->len;
            dn_putz(o, " = ");
            if (!dn_put_constant(s, (f << 2) | 0)) o->len = at;
            if (++written < values) dn_putz(o, ",");
            dn_end_member(s, mark);
            continue;
        }
        dn_put_access(o, flags & 7);
        if (flags & 0x40) dn_putz(o, "const ");
        else if (flags & 0x10) dn_putz(o, (flags & 0x20) ? "static readonly " : "static ");
        else if (flags & 0x20) dn_putz(o, "readonly ");
        DnBlob b;
        dn_blob(m, dn_cell(m, T_FIELD, f, 2), &b);
        dn_blob_byte(&b);   // FIELD
        dn_put_type(s, &b, 0);
        dn_putz(o, " ");
        dn_put_member_name(s, dn_cell_string(m, T_FIELD, f, 1));
        if (flags & 0x40) {
            u32 at = o->len;
            dn_putz(o, " = ");
            if (!dn_put_constant(s, (f << 2) | 0)) o->len = at;
        }
        dn_putz(o, ";");
        dn_end_member(s, mark);
    }
    // Constructors, properties, events, methods, operators.
    dn_list_range(m, T_TYPEDEF, row, 5, T_METHOD, &first, &end);
    u32 method_first = first, method_end = end;
    for (u32 f = method_first; f < method_end; ++f) {
        u32 flags = dn_cell(m, T_METHOD, f, 2);
        if (!dn_visible(flags & 7) || (flags & 0x10) || dn_cell_string(m, T_METHOD, f, 3) != STR(".ctor")) continue;
        u32 mark = o->len;
        dn_indent(o, depth + 1);
        dn_put_method(s, f, DN_CONSTRUCTOR, type_name, row, is_interface);
        dn_end_member(s, mark);
    }
    static const u32 maps[2][2] = { { T_PROPERTYMAP, T_PROPERTY }, { T_EVENTMAP, T_EVENT } };
    for (u32 k = 0; k < 2; ++k) {
        DnRows it;
        dn_rows_begin(m, &it, maps[k][0], 0, row);
        u32 map = dn_rows_next(m, &it);
        if (!map) continue;
        dn_list_range(m, maps[k][0], map, 1, maps[k][1], &first, &end);
        b32 property = maps[k][1] == T_PROPERTY;
        for (u32 p = first; p < end; ++p) {
            u32 association = (p << 1) | (property ? 1u : 0u);
            u32 getter = dn_accessor(m, association, property ? 2u : 8u);
            u32 setter = property ? dn_accessor(m, association, 1) : 0;
            u32 get_access = getter ? dn_cell(m, T_METHOD, getter, 2) & 7 : 0;
            u32 set_access = setter ? dn_cell(m, T_METHOD, setter, 2) & 7 : 0;
            b32 get_shown = getter && dn_visible(get_access), set_shown = setter && dn_visible(set_access);
            if (!get_shown && !set_shown) continue;
            u32 lead = get_shown && (!set_shown || get_access >= set_access) ? getter : setter;
            u32 access = dn_cell(m, T_METHOD, lead, 2) & 7;
            u32 mark = o->len;
            dn_indent(o, depth + 1);
            if (!is_interface) dn_put_access(o, access);
            dn_put_method_modifiers(o, dn_cell(m, T_METHOD, lead, 2), is_interface);
            String name = dn_cell_string(m, maps[k][1], p, 1);
            if (!property) {
                dn_putz(o, "event ");
                dn_put_coded(s, dn_cell(m, T_EVENT, p, 2), 0);
                dn_putz(o, " ");
                dn_put_member_name(s, name);
                dn_putz(o, ";");
                dn_end_member(s, mark);
                continue;
            }
            DnBlob b;
            dn_blob(m, dn_cell(m, T_PROPERTY, p, 2), &b);
            dn_blob_byte(&b);   // PROPERTY | HASTHIS
            u32 count = dn_blob_uint(&b);
            dn_put_type(s, &b, 0);
            dn_putz(o, " ");
            if (count) {
                // An indexer: named `this`, its parameters named by an accessor.
                if (s->member_at == INVALID_INDEX && s->member.len && name == s->member) s->member_at = o->len;
                dn_putz(o, "this");
                dn_put_params(s, &b, count, getter ? getter : setter, 0, 1);
            } else {
                dn_put_member_name(s, name);
            }
            dn_putz(o, " { ");
            if (get_shown) {
                if (get_access != access) dn_putz(o, "protected ");
                dn_putz(o, "get; ");
            }
            if (set_shown) {
                if (set_access != access) dn_putz(o, "protected ");
                dn_putz(o, dn_init_setter(s, setter) ? "init; " : "set; ");
            }
            dn_putz(o, "}");
            dn_end_member(s, mark);
        }
    }
    for (u32 pass = 0; pass < 2; ++pass) {
        for (u32 f = method_first; f < method_end; ++f) {
            u32 flags = dn_cell(m, T_METHOD, f, 2);
            if (!dn_visible(flags & 7)) continue;
            String name = dn_cell_string(m, T_METHOD, f, 3);
            b32 special = (flags & 0x800) != 0;
            b32 op = special && str_starts_with(name, STR("op_")) && dn_operator(name).len;
            if (pass == 0 ? special : !op) continue;   // accessors and constructors are shown above
            b32 finalizer = !special && !op && name == STR("Finalize") && (flags & 0x40) && !(flags & 0x10) &&
                            !is_interface && dn_param(m, f, 1) == 0;
            if (finalizer) {
                DnBlob b;
                dn_blob(m, dn_cell(m, T_METHOD, f, 4), &b);
                dn_blob_byte(&b);
                finalizer = dn_blob_uint(&b) == 0;
            }
            u32 mark = o->len;
            dn_indent(o, depth + 1);
            dn_put_method(s, f, op ? DN_OPERATOR : finalizer ? DN_FINALIZER : DN_METHOD, type_name, row, is_interface);
            dn_end_member(s, mark);
        }
    }
    // Nested types.
    if (depth + 1 >= DN_SOURCE_DEPTH) return;
    u32 nested_rows = m->info.rows[T_NESTEDCLASS];
    if (!(m->ok & (1ull << T_NESTEDCLASS))) return;
    for (u32 r = 1; r <= nested_rows; ++r) {
        if (dn_cell(m, T_NESTEDCLASS, r, 1) != row) continue;
        u32 nested = dn_cell(m, T_NESTEDCLASS, r, 0);
        if (!nested || nested == row || nested > m->info.rows[T_TYPEDEF]) continue;
        u32 access = dn_cell(m, T_TYPEDEF, nested, 0) & 7;
        if (access != 2 && access != 4 && access != 7) continue;   // nested public, family, famorassem
        dn_putz(o, "\n");
        dn_source_type(s, nested, depth + 1);
    }
}

// A type declaration and its members, at `depth` levels of indentation.
static void dn_source_type(DnSource* s, u32 row, u32 depth) {
    const DnMeta* m = s->m;
    DnText* o = s->out;
    u32 flags = dn_cell(m, T_TYPEDEF, row, 0);
    u32 extends = dn_cell(m, T_TYPEDEF, row, 3);
    String type_name = dn_type_name(dn_cell_string(m, T_TYPEDEF, row, 1));
    if (!type_name.len) type_name = STR("?");
    b32 is_interface = (flags & 0x20) != 0;
    b32 is_enum = !is_interface && dn_coded_is(m, extends, "System", "Enum");
    b32 is_struct = !is_interface && dn_coded_is(m, extends, "System", "ValueType");
    b32 is_delegate = !is_interface && dn_coded_is(m, extends, "System", "MulticastDelegate");
    u32 saved_type = s->generic_type;
    s->generic_type = row;
    u32 mark = o->len;
    dn_indent(o, depth);
    if (is_delegate) {
        u32 first = 0, end = 0;
        dn_list_range(m, T_TYPEDEF, row, 5, T_METHOD, &first, &end);
        u32 invoke = 0;
        for (u32 f = first; f < end && !invoke; ++f) {
            if (dn_cell_string(m, T_METHOD, f, 3) == STR("Invoke")) invoke = f;
        }
        if (invoke) {
            // `public delegate R Name<T>(...)`: the caret goes to its name.
            u32 before = s->member_at;
            String saved_member = s->member;
            s->member = type_name;
            s->member_at = INVALID_INDEX;
            dn_put_method(s, invoke, DN_DELEGATE, type_name, row, 0);
            if (row == s->shown && s->member_at != INVALID_INDEX) s->type_at = s->member_at;
            s->member = saved_member;
            s->member_at = before;
            dn_putz(o, "\n");
            s->generic_type = saved_type;
            if (o->full) {
                o->len = mark;
                ++s->dropped;
            }
            return;
        }
    }
    u32 access = flags & 7;
    dn_putz(o, access == 4 || access == 5 ? "protected " : "public ");
    if (!is_interface && !is_enum && !is_struct) {
        b32 is_abstract = (flags & 0x80) != 0, is_sealed = (flags & 0x100) != 0;
        if (is_abstract && is_sealed) dn_putz(o, "static ");
        else if (is_abstract) dn_putz(o, "abstract ");
        else if (is_sealed) dn_putz(o, "sealed ");
    }
    dn_putz(o, is_interface ? "interface " : is_enum ? "enum " : is_struct ? "struct " : "class ");
    if (row == s->shown) s->type_at = o->len;
    dn_puts(o, type_name);
    dn_put_generic_params(s, row << 1, is_interface || is_delegate);
    // The base type and interfaces.
    u32 bases = 0;
    String base_ns, base_name;
    if (!is_interface && !is_enum && !is_struct && extends && dn_coded_name(m, extends, &base_ns, &base_name) &&
        !(base_ns == STR("System") && base_name == STR("Object"))) {
        dn_putz(o, " : ");
        dn_put_coded(s, extends, 0);
        ++bases;
    } else if (!is_interface && !is_enum && !is_struct && extends && (extends & 3) == 2) {
        dn_putz(o, " : ");   // a generic base: a TypeSpec
        dn_put_coded(s, extends, 0);
        ++bases;
    }
    if (is_enum) {
        // The underlying type: the type of value__, when not int.
        u32 first = 0, end = 0;
        dn_list_range(m, T_TYPEDEF, row, 4, T_FIELD, &first, &end);
        for (u32 f = first; f < end; ++f) {
            if (!(dn_cell(m, T_FIELD, f, 0) & 0x400)) continue;
            DnBlob b;
            if (!dn_blob(m, dn_cell(m, T_FIELD, f, 2), &b) || b.len < 2 || b.p[1] == 0x08) break;
            dn_putz(o, " : ");
            dn_blob_byte(&b);
            dn_put_type(s, &b, 0);
            break;
        }
    }
    DnRows it;
    dn_rows_begin(m, &it, T_INTERFACEIMPL, 0, row);
    for (u32 r = dn_rows_next(m, &it); r && bases < 256; r = dn_rows_next(m, &it)) {
        dn_putz(o, bases++ ? ", " : " : ");
        dn_put_coded(s, dn_cell(m, T_INTERFACEIMPL, r, 1), 0);
    }
    dn_put_constraints(s, row << 1);
    dn_putz(o, "\n");
    dn_indent(o, depth);
    dn_putz(o, "{\n");
    if (o->full) {
        // Not even the declaration fits.
        o->len = mark;
        s->generic_type = saved_type;
        return;
    }
    dn_source_members(s, row, depth, is_interface, is_enum, type_name);
    s->generic_type = saved_type;
    // The closing lines always fit: the reserve is theirs.
    u32 cap = o->cap;
    o->cap += DN_SOURCE_RESERVE;
    b32 was_full = o->full;
    o->full = 0;
    if (s->dropped && row == s->shown) {
        dn_indent(o, depth + 1);
        dn_putf(o, "// %u more member%s did not fit.\n", s->dropped, s->dropped == 1 ? "" : "s");
    }
    dn_indent(o, depth);
    dn_putz(o, "}\n");
    o->full = was_full || o->full;
    o->cap = cap;
}

// Orders usings as Visual Studio does: System first, then by name.
static b32 dn_import_before(String a, String b) {
    b32 sa = a == STR("System") || str_starts_with(a, STR("System.")),
        sb = b == STR("System") || str_starts_with(b, STR("System."));
    if (sa != sb) return sa;
    u32 n = MIN(a.len, b.len);
    s32 c = memcmp(a.data, b.data, n);
    return c < 0 || (c == 0 && a.len < b.len);
}

b32 dotnet_type_source(String metadata, String assembly_path, u32 row, String ns, String name, String member,
                       Arena* scratch, DotnetSource* out) {
    out->length = 0;
    out->line = out->column = 0;
    out->truncated = 0;
    if (!out->text || out->capacity < 4 * DN_SOURCE_RESERVE) return 0;
    DnMeta meta;
    if (!dn_open(metadata, &meta) || !(meta.ok & (1ull << T_TYPEDEF))) return 0;
    // The indirection tables of unoptimized metadata are not followed.
    if (meta.info.rows[T_FIELDPTR] || meta.info.rows[T_METHODPTR] || meta.info.rows[T_PARAMPTR] ||
        meta.info.rows[T_PROPERTYPTR] || meta.info.rows[T_EVENTPTR]) {
        return 0;
    }
    static const u32 needed[] = { T_TYPEREF, T_FIELD, T_METHOD, T_PARAM, T_PROPERTYMAP, T_PROPERTY, T_EVENTMAP,
                                  T_EVENT, T_METHODSEMANTICS };
    for (u32 i = 0; i < ARRAY_COUNT(needed); ++i) {
        if (!(meta.ok & (1ull << needed[i]))) return 0;
    }
    u32 rows = meta.info.rows[T_TYPEDEF];
    b32 same = row && row <= rows && (dn_cell(&meta, T_TYPEDEF, row, 0) & 7) == 1 &&
               dn_type_name(dn_cell_string(&meta, T_TYPEDEF, row, 1)) == name &&
               dn_cell_string(&meta, T_TYPEDEF, row, 2) == ns;
    for (u32 r = 1; !same && r <= rows; ++r) {
        if ((dn_cell(&meta, T_TYPEDEF, r, 0) & 7) == 1 && dn_type_name(dn_cell_string(&meta, T_TYPEDEF, r, 1)) == name &&
            dn_cell_string(&meta, T_TYPEDEF, r, 2) == ns) {
            row = r;
            same = 1;
        }
    }
    if (!same) return 0;

    // The assembly first, then the type (which decides the usings) after
    // room for them, then the usings and the type in its namespace.
    DnText o = { out->text, 0, out->capacity, 0 };
    String assembly = path_stem(assembly_path);
    if ((meta.ok & (1ull << T_ASSEMBLY)) && meta.info.rows[T_ASSEMBLY]) {
        String n = dn_cell_string(&meta, T_ASSEMBLY, 1, 7);
        if (n.len) assembly = n;
    }
    dn_putz(&o, "#region Assembly ");
    dn_puts(&o, assembly);
    if ((meta.ok & (1ull << T_ASSEMBLY)) && meta.info.rows[T_ASSEMBLY]) {
        dn_putf(&o, ", Version=%u.%u.%u.%u", dn_cell(&meta, T_ASSEMBLY, 1, 1), dn_cell(&meta, T_ASSEMBLY, 1, 2),
                dn_cell(&meta, T_ASSEMBLY, 1, 3), dn_cell(&meta, T_ASSEMBLY, 1, 4));
    }
    dn_putz(&o, "\n// ");
    dn_puts(&o, str_prefix(assembly_path, MIN(assembly_path.len, 1024u)));
    dn_putz(&o, "\n#endregion\n\n");
    u32 usings = MIN((u32)DN_SOURCE_USINGS, out->capacity / 8);
    u32 room = usings + 2 * DN_SOURCE_RESERVE + ns.len + 16;
    if (o.full || room >= out->capacity - o.len) return 0;
    ArenaMark mark = arena_mark(scratch);
    char* body_chars = (char*)arena_push(scratch, out->capacity, 8);
    if (!body_chars) return 0;
    DnText body = { body_chars, 0, out->capacity - o.len - room, 0 };
    DnSource s;
    memset(&s, 0, sizeof(s));
    s.m = &meta;
    s.out = &body;
    s.own_ns = ns;
    s.member = member;
    s.member_at = INVALID_INDEX;
    s.shown = row;
    s.import_cap = usings;
    dn_source_type(&s, row, ns.len ? 1u : 0u);
    out->truncated = s.dropped > 0;
    // Usings, sorted.
    for (u32 i = 1; i < s.import_count; ++i) {
        String v = s.imports[i];
        u32 j = i;
        for (; j > 0 && dn_import_before(v, s.imports[j - 1]); --j) s.imports[j] = s.imports[j - 1];
        s.imports[j] = v;
    }
    for (u32 i = 0; i < s.import_count; ++i) {
        dn_putz(&o, "using ");
        dn_puts(&o, s.imports[i]);
        dn_putz(&o, ";\n");
    }
    if (s.import_count) dn_putz(&o, "\n");
    if (ns.len) {
        dn_putz(&o, "namespace ");
        dn_puts(&o, ns);
        dn_putz(&o, "\n{\n");
    }
    u32 body_at = o.len;
    dn_put(&o, body.p, body.len);
    if (ns.len) dn_putz(&o, "}\n");
    arena_restore(mark);
    if (o.full) return 0;
    out->length = o.len;
    // Where the caret goes: the member's name, else the type's.
    u32 at = body_at + (s.member_at != INVALID_INDEX ? s.member_at : s.type_at);
    u32 line = 1, line_start = 0;
    for (u32 i = 0; i < at && i < o.len; ++i) {
        if (o.p[i] == '\n') {
            ++line;
            line_start = i + 1;
        }
    }
    out->line = line;
    out->column = at - line_start;
    return 1;
}

// ---------------------------------------------------------------------------
// What the C# projects compile against.

struct DnSpec {
    char* out;
    u32   capacity;
    u32   length;
    u64   seen[2048];     // hashes of the lines written (0: free)
    b32   truncated;
};

static u64 dn_hash64(String s) {
    u64 h = 1469598103934665603ull;
    for (u32 i = 0; i < s.len; ++i) h = (h ^ (u8)s.data[i]) * 1099511628211ull;
    return h | 1;
}

static void dn_spec_line(DnSpec* spec, char kind, String a, String b) {
    a = str_trim(a);
    b = str_trim(b);
    // Values MSBuild would still have to evaluate are left out.
    if (!a.len || str_contains_char(a, '\n') || str_contains_char(b, '\n') ||
        str_find(a, STR("$("), 0) != INVALID_INDEX) {
        return;
    }
    char line[2048];
    int length = b.len ? snprintf(line, sizeof(line), "%c %.*s %.*s\n", kind, (int)a.len, a.data, (int)b.len, b.data)
                       : snprintf(line, sizeof(line), "%c %.*s\n", kind, (int)a.len, a.data);
    if (length <= 0 || (u32)length >= sizeof(line)) return;
    // Once per line: the hash set is open addressed, a full one stops adding.
    u64 h = dn_hash64(str_make(line, (u32)length));
    u32 at = (u32)h & (ARRAY_COUNT(spec->seen) - 1);
    u32 probes = 0;
    while (spec->seen[at] && spec->seen[at] != h && probes < ARRAY_COUNT(spec->seen)) {
        at = (at + 1) & (ARRAY_COUNT(spec->seen) - 1);
        ++probes;
    }
    if (spec->seen[at] == h) return;
    if (probes >= ARRAY_COUNT(spec->seen) / 2 || spec->length + (u32)length + 1 > spec->capacity) {
        spec->truncated = 1;
        return;
    }
    spec->seen[at] = h;
    memcpy(spec->out + spec->length, line, (u32)length);
    spec->length += (u32)length;
    spec->out[spec->length] = 0;
}

static b32 dn_true(String value) {
    return str_eq_nocase(str_trim(value), STR("true"));
}

u32 dotnet_solution_spec(const Solution* sol, Arena* scratch, char* out, u32 capacity, b32* truncated) {
    if (truncated) *truncated = 0;
    if (!capacity) return 0;
    out[0] = 0;
    ArenaMark mark = arena_mark(scratch);
    DnSpec* spec = (DnSpec*)arena_push_zero(scratch, sizeof(DnSpec), 8);
    if (!spec) {
        if (truncated) *truncated = 1;
        return 0;
    }
    spec->out = out;
    spec->capacity = capacity;
    for (u32 pi = 0; pi < sol->project_count; ++pi) {
        const Project* p = &sol->projects[pi];
        if (p->kind != PROJECT_KIND_CSHARP || !(p->flags & PROJECT_FLAG_LOADED)) continue;
        String tfm = str_make("", 0), tfms = str_make("", 0), version = str_make("", 0), sdk = str_make("", 0);
        b32 desktop = 0;
        for (u32 i = p->first_property; i < p->first_property + p->property_count && i < sol->property_count; ++i) {
            const ProjectProperty* prop = &sol->properties[i];
            if (str_eq_nocase(prop->name, STR("TargetFramework"))) tfm = prop->value;
            else if (str_eq_nocase(prop->name, STR("TargetFrameworks"))) tfms = prop->value;
            else if (str_eq_nocase(prop->name, STR("TargetFrameworkVersion"))) version = prop->value;
            else if (str_eq_nocase(prop->name, STR("Sdk"))) sdk = prop->value;
            else if (str_eq_nocase(prop->name, STR("UseWPF")) || str_eq_nocase(prop->name, STR("UseWindowsForms"))) {
                desktop |= dn_true(prop->value);
            }
        }
        if (tfms.len) {
            String piece;
            while (str_next_token(&tfms, ';', &piece)) dn_spec_line(spec, 'F', piece, str_make("", 0));
        } else if (tfm.len) {
            dn_spec_line(spec, 'F', tfm, str_make("", 0));
        } else if (version.len > 1 && (version.data[0] == 'v' || version.data[0] == 'V')) {
            // .NET Framework projects: "v4.7.2" is net472.
            char name[32] = "net";
            u32 k = 3;
            for (u32 i = 1; i < version.len && k + 1 < sizeof(name); ++i) {
                if (version.data[i] != '.') name[k++] = version.data[i];
            }
            name[k] = 0;
            dn_spec_line(spec, 'F', str_cstr(name), str_make("", 0));
        }
        if (str_find(sdk, STR("Microsoft.NET.Sdk.Web"), 0) != INVALID_INDEX ||
            str_find(sdk, STR("Microsoft.NET.Sdk.Razor"), 0) != INVALID_INDEX) {
            dn_spec_line(spec, 'R', STR("Microsoft.AspNetCore.App"), str_make("", 0));
        }
        if (desktop || str_find(sdk, STR("WindowsDesktop"), 0) != INVALID_INDEX) {
            dn_spec_line(spec, 'R', STR("Microsoft.WindowsDesktop.App"), str_make("", 0));
        }
        for (u32 i = p->first_reference; i < p->first_reference + p->reference_count && i < sol->reference_count;
             ++i) {
            const ProjectReference* r = &sol->references[i];
            if (r->kind == REFERENCE_PACKAGE) {
                dn_spec_line(spec, 'P', r->name, r->detail);
            } else if (r->kind == REFERENCE_FRAMEWORK) {
                dn_spec_line(spec, 'R', r->name, str_make("", 0));
            } else if (r->kind == REFERENCE_ASSEMBLY && r->detail.len) {
                ArenaMark path_mark = arena_mark(scratch);
                String path = path_join_normalize(scratch, p->dir, str_trim(r->detail), PATH_SEP);
                dn_spec_line(spec, 'A', path, str_make("", 0));
                arena_restore(path_mark);
            }
        }
    }
    u32 length = spec->length;
    if (truncated) *truncated = spec->truncated;
    arena_restore(mark);
    return length;
}

// ---------------------------------------------------------------------------
// Finding the assemblies.

// The digits at *at, as a number (capped), and *at past them.
static u64 dn_number(String s, u32* at) {
    u64 value = 0;
    while (*at < s.len && s.data[*at] >= '0' && s.data[*at] <= '9') {
        value = MIN(value * 10 + (u64)(s.data[*at] - '0'), 1ull << 40);
        ++*at;
    }
    return value;
}

s32 dotnet_version_compare(String a, String b) {
    u32 ai = 0, bi = 0;
    // The numeric parts: 1.2.3.4.
    for (u32 part = 0; part < 8; ++part) {
        u64 x = dn_number(a, &ai), y = dn_number(b, &bi);
        if (x != y) return x < y ? -1 : 1;
        b32 a_more = ai < a.len && a.data[ai] == '.';
        b32 b_more = bi < b.len && b.data[bi] == '.';
        if (!a_more && !b_more) break;
        if (a_more) ++ai;
        if (b_more) ++bi;
    }
    // A pre-release ("-rc.1") comes before its release.
    String ra = str_skip(a, ai), rb = str_skip(b, bi);
    b32 pa = ra.len && ra.data[0] == '-', pb = rb.len && rb.data[0] == '-';
    if (pa != pb) return pa ? -1 : 1;
    s32 c = str_cmp_nocase(ra, rb);
    return c < 0 ? -1 : c > 0 ? 1 : 0;
}

enum DnFrameworkKind {
    DN_NONE = 0,
    DN_NET,          // netcoreapp3.1, net5.0 and later
    DN_NETFX,        // .NET Framework: net48
    DN_NETSTANDARD,
};

struct DnFramework {
    u32 kind;
    u32 version;     // major << 16 | minor << 8 | patch
};

static DnFramework dn_parse_framework(String tfm) {
    DnFramework f;
    f.kind = DN_NONE;
    f.version = 0;
    tfm = str_trim(tfm);
    u32 dash = str_find_char(tfm, '-', 0);   // "net8.0-windows"
    if (dash != INVALID_INDEX) tfm = str_prefix(tfm, dash);
    String digits = str_make("", 0);
    if (str_starts_with_nocase(tfm, STR("netstandard"))) {
        f.kind = DN_NETSTANDARD;
        digits = str_skip(tfm, 11);
    } else if (str_starts_with_nocase(tfm, STR("netcoreapp"))) {
        f.kind = DN_NET;
        digits = str_skip(tfm, 10);
    } else if (str_starts_with_nocase(tfm, STR("net"))) {
        digits = str_skip(tfm, 3);
        f.kind = str_contains_char(digits, '.') ? DN_NET : DN_NETFX;
    }
    if (!digits.len || digits.data[0] < '0' || digits.data[0] > '9') {
        f.kind = DN_NONE;
        return f;
    }
    u32 parts[3] = { 0, 0, 0 };
    if (f.kind == DN_NETFX) {
        // "net472": one digit a part.
        for (u32 i = 0; i < digits.len && i < 3; ++i) {
            if (digits.data[i] < '0' || digits.data[i] > '9') break;
            parts[i] = (u32)(digits.data[i] - '0');
        }
    } else {
        u32 part = 0;
        for (u32 i = 0; i < digits.len && part < 3; ++i) {
            char c = digits.data[i];
            if (c == '.') ++part;
            else if (c >= '0' && c <= '9') parts[part] = MIN(parts[part] * 10 + (u32)(c - '0'), 255u);
            else break;
        }
    }
    f.version = (MIN(parts[0], 255u) << 16) | (parts[1] << 8) | parts[2];
    return f;
}

#define DN_LIST_NAMES 1024
#define DN_LIST_BYTES KB(48)

// A directory listing, copied.
struct DnList {
    String names[DN_LIST_NAMES];
    u32    count;
    char   chars[DN_LIST_BYTES];
    u32    used;
    b32    directories;   // list directories (else files)
    b32    dropped;       // names that did not fit were left out
};

static void dn_list_visit(void* user, String name, b32 is_directory) {
    DnList* l = (DnList*)user;
    if ((is_directory != 0) != (l->directories != 0)) return;
    if (!l->directories && !str_eq_nocase(path_extension(name), STR(".dll"))) return;   // only these are read
    if (l->count >= DN_LIST_NAMES || name.len > DN_LIST_BYTES - l->used) {
        l->dropped = 1;
        return;
    }
    memcpy(l->chars + l->used, name.data, name.len);
    l->names[l->count++] = str_make(l->chars + l->used, name.len);
    l->used += name.len;
}

struct DnResolve {
    Arena*            arena;
    Arena*            scratch;
    const DotnetRoots* roots;
    DotnetAssemblies* out;
    DnList*           list;
};

// What does not fit (a listing's names, a path in a full arena) leaves
// assemblies out, and `truncated` says so.
static u32 dn_list(DnResolve* r, String dir, b32 directories) {
    DnList* l = r->list;
    l->count = 0;
    l->used = 0;
    l->directories = directories;
    l->dropped = 0;
    if (dir.len) platform_list_directory(r->scratch, dir, dn_list_visit, l);
    if (l->dropped) r->out->truncated = 1;
    return l->count;
}

// "" when `a` is (a join before it did not fit).
static String dn_join(DnResolve* r, Arena* arena, String a, String b) {
    if (!a.len) return str_make("", 0);
    String s = str_concat3(arena, a, STR(PATH_SEP_STR), b);
    if (!s.len) r->out->truncated = 1;
    return s;
}

static void dn_add_path(DnResolve* r, String path) {
    DotnetAssemblies* out = r->out;
    if (!path.len) {
        out->truncated = 1;   // it did not fit
        return;
    }
    for (u32 i = 0; i < out->count; ++i) {
        if (path_eq(out->paths[i], path)) return;
    }
    if (out->count >= out->capacity) {
        out->truncated = 1;
        return;
    }
    out->paths[out->count++] = path;
    for (u32 i = 0; i < path.len; ++i) out->hash = (out->hash ^ (u8)path.data[i]) * 1099511628211ull;
    out->hash = (out->hash ^ 0xFF) * 1099511628211ull;
}

// Every .dll in `dir`.
static void dn_add_dlls(DnResolve* r, String dir) {
    ArenaMark mark = arena_mark(r->scratch);
    String copy = dir.len ? str_copy(r->scratch, dir) : str_make("", 0);
    if (dir.len && !copy.len) r->out->truncated = 1;
    u32 count = dn_list(r, copy, 0);
    // Listed names (only .dll files) live in the list, which the next listing reuses.
    for (u32 i = 0; i < count; ++i) {
        dn_add_path(r, dn_join(r, r->arena, copy, r->list->names[i]));
    }
    arena_restore(mark);
}

// The newest version folder of `dir` ("10.0.2"); with `major` set, the
// newest of that major version if there is one. Stable versions win over
// pre-releases. Copied into `out`.
static b32 dn_pick_version(DnResolve* r, String dir, u32 major, String exact, char* out, u32 capacity) {
    u32 count = dn_list(r, dir, 1);
    s32 best = -1;
    s32 best_rank = -1;
    for (u32 i = 0; i < count; ++i) {
        String v = r->list->names[i];
        if (!v.len || v.data[0] < '0' || v.data[0] > '9' || v.len >= capacity) continue;
        if (exact.len && str_eq_nocase(v, exact)) {
            best = (s32)i;
            break;
        }
        u32 digits = 0;
        u64 v_major = dn_number(v, &digits);
        s32 rank = (major && v_major == major ? 2 : 0) + (str_contains_char(v, '-') ? 0 : 1);
        if (best < 0 || rank > best_rank ||
            (rank == best_rank && dotnet_version_compare(v, r->list->names[best]) > 0)) {
            best = (s32)i;
            best_rank = rank;
        }
    }
    if (best < 0) return 0;
    String v = r->list->names[best];
    memcpy(out, v.data, v.len);
    out[v.len] = 0;
    return 1;
}

static void dn_framework_folder(DnFramework f, char* out, u32 capacity) {
    u32 major = f.version >> 16, minor = (f.version >> 8) & 255;
    if (f.kind == DN_NETSTANDARD) snprintf(out, capacity, "netstandard%u.%u", major, minor);
    else if (major < 5) snprintf(out, capacity, "netcoreapp%u.%u", major, minor);
    else snprintf(out, capacity, "net%u.%u", major, minor);
}

// A targeting pack of the SDK: packs\<pack>\<version>\ref\<framework>.
static void dn_add_pack(DnResolve* r, String pack, DnFramework f) {
    if (!r->roots->sdk.len) return;
    ArenaMark mark = arena_mark(r->scratch);
    String dir = dn_join(r, r->scratch, dn_join(r, r->scratch, r->roots->sdk, STR("packs")), pack);
    char version[128];
    if (dir.len && dn_pick_version(r, dir, f.version >> 16, str_make("", 0), version, sizeof(version))) {
        String refs = dn_join(r, r->scratch, dn_join(r, r->scratch, dir, str_cstr(version)), STR("ref"));
        char folder[64];
        dn_framework_folder(f, folder, sizeof(folder));
        String exact = dn_join(r, r->scratch, refs, str_cstr(folder));
        if (exact.len && platform_directory_exists(r->scratch, exact)) {
            dn_add_dlls(r, exact);
        } else if (refs.len && dn_list(r, refs, 1)) {
            // The pack's only framework folder, whatever it is called.
            dn_add_dlls(r, dn_join(r, r->scratch, refs, r->list->names[0]));
        }
    }
    arena_restore(mark);
}

static void dn_add_framework(DnResolve* r, DnFramework f) {
    ArenaMark mark = arena_mark(r->scratch);
    u32 major = f.version >> 16, minor = (f.version >> 8) & 255, patch = f.version & 255;
    if (f.kind == DN_NET) {
        dn_add_pack(r, STR("Microsoft.NETCore.App.Ref"), f);
    } else if (f.kind == DN_NETSTANDARD && f.version >= (2u << 16 | 1u << 8)) {
        dn_add_pack(r, STR("NETStandard.Library.Ref"), f);
    } else if (f.kind == DN_NETSTANDARD && r->roots->packages.len) {
        // netstandard2.0 and older come as the NETStandard.Library package.
        String dir = dn_join(r, r->scratch, r->roots->packages, STR("netstandard.library"));
        char version[128];
        if (dir.len && dn_pick_version(r, dir, 2, str_make("", 0), version, sizeof(version))) {
            String build = dn_join(r, r->scratch, dn_join(r, r->scratch, dir, str_cstr(version)), STR("build"));
            dn_add_dlls(r, dn_join(r, r->scratch, dn_join(r, r->scratch, build, STR("netstandard2.0")), STR("ref")));
        }
    } else if (f.kind == DN_NETFX && r->roots->framework.len) {
        char folder[32];
        if (patch) snprintf(folder, sizeof(folder), "v%u.%u.%u", major, minor, patch);
        else snprintf(folder, sizeof(folder), "v%u.%u", major, minor);
        dn_add_dlls(r, dn_join(r, r->scratch, r->roots->framework, str_cstr(folder)));
    }
    arena_restore(mark);
}

// How well a package's framework folder suits the project's framework: -1
// when it cannot be used, else higher for nearer.
static s32 dn_framework_rank(String folder, DnFramework target) {
    if (str_contains_char(folder, '-')) return -1;   // platform specific ("net8.0-android")
    DnFramework f = dn_parse_framework(folder);
    if (f.kind == DN_NONE) return -1;
    if (target.kind == DN_NONE) {
        target.kind = DN_NET;
        target.version = 255u << 16;
    }
    b32 compatible = 0;
    if (f.kind == target.kind) {
        compatible = f.version <= target.version;
    } else if (f.kind == DN_NETSTANDARD) {
        u32 most = target.kind == DN_NET ? ((target.version >> 16) >= 3 ? (2u << 16 | 1u << 8) : (2u << 16))
                   : target.kind == DN_NETFX && target.version >= (4u << 16 | 6u << 8 | 1u) ? (2u << 16)
                                                                                           : 0u;
        compatible = f.version <= most;
    }
    if (!compatible) return -1;
    return (s32)((f.kind == target.kind ? 1u << 24 : 0u) + f.version);
}

// A package id or shared framework name as NuGet allows it ("Anthropic",
// "Microsoft.AspNetCore.App"): letters, digits and single '.', '-' or '_'
// between them. It names a folder, and it comes from a project file, so
// anything else ("..\..\x", "C:", "a/b") names nothing.
static b32 dn_valid_name(String name) {
    if (!name.len || name.len > 128) return 0;
    for (u32 i = 0; i < name.len; ++i) {
        char c = name.data[i];
        b32 word = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        b32 joins = c == '.' || c == '-';
        if (!word && !joins) return 0;
        if (joins && (i == 0 || i + 1 == name.len || name.data[i + 1] == '.' || name.data[i + 1] == '-')) return 0;
    }
    return 1;
}

// The packages to read: those the projects reference, in the spec's order,
// then the packages they depend on, breadth first (as their .nuspec files
// list them), each id once.
#define DN_MAX_PACKAGES 512
#define DN_PACKAGE_CHARS KB(32)
// A .nuspec's dependencies come before its long texts (description, release
// notes) are over; a larger file is read this far.
#define DN_NUSPEC_BYTES KB(64)

struct DnPackages {
    u32  id_start[DN_MAX_PACKAGES];
    u8   id_len[DN_MAX_PACKAGES];
    u32  version_start[DN_MAX_PACKAGES];   // the version asked for: the project's, or
    u8   version_len[DN_MAX_PACKAGES];     // the highest lower bound a dependency names
    b32  direct[DN_MAX_PACKAGES];          // the project names it (its version is kept)
    u32  count;
    char chars[DN_PACKAGE_CHARS];
    u32  used;
};

static String dn_package_id(const DnPackages* p, u32 i) {
    return str_make(p->chars + p->id_start[i], p->id_len[i]);
}

static String dn_package_version(const DnPackages* p, u32 i) {
    return str_make(p->chars + p->version_start[i], p->version_len[i]);
}

static b32 dn_package_chars(DnPackages* p, String s, u32* start) {
    if (s.len > DN_PACKAGE_CHARS - p->used) return 0;
    memcpy(p->chars + p->used, s.data, s.len);
    *start = p->used;
    p->used += s.len;
    return 1;
}

// Queues package `id` (once; a dependency's higher version replaces the one
// a dependency asked for before). What does not fit sets `truncated`.
static void dn_queue_package(DnResolve* r, DnPackages* p, String id, String version, b32 direct) {
    if (!dn_valid_name(id) || version.len > 255) return;
    for (u32 i = 0; i < p->count; ++i) {
        if (!str_eq_nocase(dn_package_id(p, i), id)) continue;
        if (!direct && !p->direct[i] && version.len &&
            dotnet_version_compare(version, dn_package_version(p, i)) > 0) {
            u32 start = 0;
            if (dn_package_chars(p, version, &start)) {
                p->version_start[i] = start;
                p->version_len[i] = (u8)version.len;
            }
        }
        return;
    }
    u32 id_start = 0, version_start = 0;
    if (p->count >= DN_MAX_PACKAGES || !dn_package_chars(p, id, &id_start) ||
        !dn_package_chars(p, version, &version_start)) {
        r->out->truncated = 1;
        return;
    }
    u32 i = p->count++;
    p->id_start[i] = id_start;
    p->id_len[i] = (u8)id.len;
    p->version_start[i] = version_start;
    p->version_len[i] = (u8)version.len;
    p->direct[i] = direct;
}

// The folder of the version of package `id` that would be read, in the
// scratch arena: <packages>\<id>\<version>; "" when there is none. `lower`
// gets the id in lower case, as the global packages folder names it.
static String dn_package_root(DnResolve* r, String id, String version, char* lower) {
    if (!r->roots->packages.len || !dn_valid_name(id)) return str_make("", 0);
    for (u32 i = 0; i < id.len; ++i) lower[i] = char_lower(id.data[i]);
    lower[id.len] = 0;
    String dir = dn_join(r, r->scratch, r->roots->packages, str_make(lower, id.len));
    char picked[128];
    if (!dir.len || !dn_pick_version(r, dir, 0, version, picked, sizeof(picked))) return str_make("", 0);
    return dn_join(r, r->scratch, dir, str_cstr(picked));
}

static void dn_add_package(DnResolve* r, String id, String version, DnFramework target) {
    ArenaMark mark = arena_mark(r->scratch);
    char lower[129];
    String root = dn_package_root(r, id, version, lower);
    static const String kinds[] = { STR("ref"), STR("lib") };
    for (u32 k = 0; root.len && k < ARRAY_COUNT(kinds); ++k) {
        String assets = dn_join(r, r->scratch, root, kinds[k]);
        u32 count = assets.len ? dn_list(r, assets, 1) : 0;
        s32 best = -1, best_rank = -1;
        for (u32 i = 0; i < count; ++i) {
            s32 rank = dn_framework_rank(r->list->names[i], target);
            if (rank > best_rank) {
                best = (s32)i;
                best_rank = rank;
            }
        }
        if (best >= 0) {
            dn_add_dlls(r, dn_join(r, r->scratch, assets, r->list->names[best]));
            break;
        }
    }
    arena_restore(mark);
}

// A .nuspec's framework (".NETStandard2.0", ".NETFramework4.6.2",
// ".NETCoreApp3.1", "net8.0") as a folder name ("netstandard2.0", "net462",
// "netcoreapp3.1", "net8.0").
static String dn_nuspec_framework(String tfm, char* out, u32 capacity) {
    tfm = str_trim(tfm);
    if (tfm.len && tfm.data[0] == '.') tfm = str_skip(tfm, 1);
    const char* prefix = "";
    b32 drop_dots = 0;
    if (str_starts_with_nocase(tfm, STR("NETFramework"))) {
        prefix = "net";
        tfm = str_skip(tfm, 12);
        drop_dots = 1;
    } else if (str_starts_with_nocase(tfm, STR("NETStandard"))) {
        prefix = "netstandard";
        tfm = str_skip(tfm, 11);
    } else if (str_starts_with_nocase(tfm, STR("NETCoreApp"))) {
        prefix = "netcoreapp";
        tfm = str_skip(tfm, 10);
    }
    u32 n = 0;
    for (const char* c = prefix; *c && n + 1 < capacity; ++c) out[n++] = *c;
    for (u32 i = 0; i < tfm.len && n + 1 < capacity; ++i) {
        if (drop_dots && tfm.data[i] == '.') continue;
        out[n++] = char_lower(tfm.data[i]);
    }
    out[n] = 0;
    return str_make(out, n);
}

// "[10.8.0, )", "10.8.0", "(1.0,2.0]": the version a range starts from.
static String dn_lower_bound(String range) {
    range = str_trim(range);
    if (range.len && (range.data[0] == '[' || range.data[0] == '(')) range = str_skip(range, 1);
    u32 end = 0;
    while (end < range.len && range.data[end] != ',' && range.data[end] != ']' && range.data[end] != ')') ++end;
    return str_trim(str_prefix(range, end));
}

// Whether a dependency's `exclude` ("Build,Analyzers") leaves out what it
// compiles against.
static b32 dn_excludes_compile(String exclude) {
    String piece;
    while (str_next_token(&exclude, ',', &piece)) {
        piece = str_trim(piece);
        if (str_eq_nocase(piece, STR("Compile")) || str_eq_nocase(piece, STR("All"))) return 1;
    }
    return 0;
}

// Queues the packages package `id` depends on for `target`: the dependencies
// of its nearest framework group (else of the group for any framework, or of
// an old .nuspec without groups), not those excluded from compiling.
static void dn_queue_dependencies(DnResolve* r, DnPackages* p, String id, String version, DnFramework target) {
    ArenaMark mark = arena_mark(r->scratch);
    char lower[129];
    String root = dn_package_root(r, id, version, lower);
    String file = root.len ? str_concat(r->scratch, str_cstr(lower), STR(".nuspec")) : str_make("", 0);
    String path = file.len ? dn_join(r, r->scratch, root, file) : str_make("", 0);
    PlatformFile handle;
    memset(&handle, 0, sizeof(handle));
    PlatformFileInfo info;
    memset(&info, 0, sizeof(info));
    if (!path.len || !platform_file_open_read(r->scratch, path, &handle, &info)) {
        arena_restore(mark);
        return;
    }
    u32 size = (u32)MIN(info.size, (u64)DN_NUSPEC_BYTES);
    char* text = (char*)arena_push(r->scratch, size + 1, 8);
    b32 ok = text && platform_file_read(&handle, text, size);
    platform_file_close(&handle);
    if (!ok) {
        if (!text) r->out->truncated = 1;
        arena_restore(mark);
        return;
    }
    // Two passes: the best group first, then its dependencies.
    String xml = str_make(text, size);
    s32 best_rank = -2;   // -1: the group for any framework (or no groups)
    u32 best_group = 0;
    for (u32 pass = 0; pass < 2; ++pass) {
        XmlParser parser;
        xml_init(&parser, xml);
        XmlToken token;
        memset(&token, 0, sizeof(token));
        b32 in_dependencies = 0;
        u32 group = 0;          // 1-based, the group being read; 0 outside one
        u32 groups = 0;
        while (xml_next(&parser, &token)) {
            String name = xml_local_name(token.name);
            if (token.kind == XML_TOKEN_CLOSE) {
                if (name == STR("dependencies")) in_dependencies = 0;
                else if (name == STR("group")) group = 0;
                continue;
            }
            if (token.kind != XML_TOKEN_OPEN) continue;
            if (name == STR("dependencies")) {
                in_dependencies = 1;
            } else if (in_dependencies && name == STR("group")) {
                group = ++groups;
                if (pass == 0) {
                    String raw;
                    s32 rank = -1;
                    char folder[64];
                    if (xml_attr(token.attrs, STR("targetFramework"), &raw) && str_trim(raw).len) {
                        rank = dn_framework_rank(dn_nuspec_framework(raw, folder, sizeof(folder)), target);
                        if (rank < 0) rank = -2;   // not for this framework
                    }
                    if (rank > best_rank) {
                        best_rank = rank;
                        best_group = group;
                    }
                }
            } else if (in_dependencies && name == STR("dependency")) {
                if (pass == 0) {
                    if (!group && best_rank < -1) best_rank = -1;   // dependencies without groups
                    continue;
                }
                if (group != best_group) continue;
                String raw, dep_id = str_make("", 0), dep_version = str_make("", 0);
                if (xml_attr(token.attrs, STR("exclude"), &raw) && dn_excludes_compile(raw)) continue;
                if (xml_attr(token.attrs, STR("id"), &raw)) dep_id = str_trim(raw);
                if (xml_attr(token.attrs, STR("version"), &raw)) dep_version = dn_lower_bound(raw);
                dn_queue_package(r, p, dep_id, dep_version, 0);
            }
        }
        if (best_rank < -1) break;   // nothing applies to this framework
    }
    arena_restore(mark);
}

void dotnet_resolve(Arena* arena, Arena* scratch, String spec, const DotnetRoots* roots, DotnetAssemblies* out) {
    memset(out, 0, sizeof(*out));
    out->hash = 1469598103934665603ull;
    out->paths = (String*)arena_push(arena, (u64)DOTNET_MAX_ASSEMBLIES * sizeof(String), 8);
    out->capacity = out->paths ? DOTNET_MAX_ASSEMBLIES : 0;
    ArenaMark mark = arena_mark(scratch);
    // The spec's own S, N and X lines move the roots.
    DotnetRoots moved = *roots;
    String lines = spec;
    String line;
    while (str_next_token(&lines, '\n', &line)) {
        if (line.len < 3 || line.data[1] != ' ') continue;
        String value = str_trim(str_skip(line, 2));
        if (line.data[0] == 'S') moved.sdk = value;
        else if (line.data[0] == 'N') moved.packages = value;
        else if (line.data[0] == 'X') moved.framework = value;
    }
    DnResolve r;
    r.arena = arena;
    r.scratch = scratch;
    r.roots = &moved;
    r.out = out;
    r.list = (DnList*)arena_push(scratch, sizeof(DnList), 8);
    DnPackages* packages = (DnPackages*)arena_push(scratch, sizeof(DnPackages), 8);
    if (packages) {
        packages->count = 0;
        packages->used = 0;
    }
    if (!r.list || !packages || !out->paths) {
        out->truncated = 1;
        arena_restore(mark);
        return;
    }
    // Packages are read for the newest framework a project targets (.NET,
    // then .NET Framework, then .NET Standard).
    DnFramework target;
    target.kind = DN_NONE;
    target.version = 0;
    lines = spec;
    while (str_next_token(&lines, '\n', &line)) {
        if (line.len < 3 || line.data[0] != 'F') continue;
        DnFramework f = dn_parse_framework(str_skip(line, 2));
        static const u32 order[] = { 0, 3, 1, 2 };   // by kind: none, net, netfx, netstandard
        b32 better = order[f.kind] > order[target.kind] ||
                     (f.kind == target.kind && f.version > target.version);
        if (f.kind != DN_NONE && (target.kind == DN_NONE || better)) target = f;
    }
    lines = spec;
    while (str_next_token(&lines, '\n', &line)) {
        if (line.len < 3 || line.data[1] != ' ') continue;
        String rest = str_trim(str_skip(line, 2));
        switch (line.data[0]) {
        case 'F': dn_add_framework(&r, dn_parse_framework(rest)); break;
        case 'R': {
            // A shared framework's pack, for the .NET version targeted.
            ArenaMark name_mark = arena_mark(scratch);
            String pack = dn_valid_name(rest) ? str_concat(scratch, rest, STR(".Ref")) : str_make("", 0);
            DnFramework f = target.kind == DN_NET ? target : dn_parse_framework(STR("net99.0"));
            if (pack.len) dn_add_pack(&r, pack, f);
            arena_restore(name_mark);
            break;
        }
        case 'P': {
            u32 space = str_find_char(rest, ' ', 0);
            String id = space == INVALID_INDEX ? rest : str_prefix(rest, space);
            String version = space == INVALID_INDEX ? str_make("", 0) : str_trim(str_skip(rest, space + 1));
            dn_add_package(&r, id, version, target);
            dn_queue_package(&r, packages, id, version, 1);
            break;
        }
        case 'A': {
            // A file the projects name themselves may be rebuilt: its size
            // and write time are in the hash, so a new build is read again.
            PlatformFileInfo info;
            memset(&info, 0, sizeof(info));
            if (!platform_file_info(scratch, rest, &info)) break;
            dn_add_path(&r, str_copy(arena, rest));
            out->hash = (out->hash ^ info.size) * 1099511628211ull;
            out->hash = (out->hash ^ info.modified) * 1099511628211ull;
            break;
        }
        default: break;
        }
    }
    // The packages they depend on, and the packages those depend on: a
    // package's types (Microsoft.Extensions.AI's IChatClient) are often in a
    // package it depends on. The queue grows as it is walked; the versions
    // are settled once every .nuspec is read.
    for (u32 i = 0; i < packages->count; ++i) {
        dn_queue_dependencies(&r, packages, dn_package_id(packages, i), dn_package_version(packages, i), target);
    }
    for (u32 i = 0; i < packages->count; ++i) {
        if (!packages->direct[i]) dn_add_package(&r, dn_package_id(packages, i), dn_package_version(packages, i), target);
    }
    arena_restore(mark);
}

void dotnet_default_roots(Arena* arena, Arena* scratch, DotnetRoots* out) {
    memset(out, 0, sizeof(*out));
    String value = str_make("", 0);
#if defined(_WIN32)
    if (platform_environment(arena, scratch, "DOTNET_ROOT", &value) && value.len) out->sdk = value;
    else if (platform_environment(arena, scratch, "ProgramFiles", &value) && value.len) {
        out->sdk = str_concat(arena, value, STR("\\dotnet"));
    }
    if (platform_environment(arena, scratch, "NUGET_PACKAGES", &value) && value.len) out->packages = value;
    else if (platform_environment(arena, scratch, "USERPROFILE", &value) && value.len) {
        out->packages = str_concat(arena, value, STR("\\.nuget\\packages"));
    }
    if (platform_environment(arena, scratch, "ProgramFiles(x86)", &value) && value.len) {
        out->framework = str_concat(arena, value, STR("\\Reference Assemblies\\Microsoft\\Framework\\.NETFramework"));
    }
#else
    String home = str_make("", 0);
    platform_environment(arena, scratch, "HOME", &home);
    if (platform_environment(arena, scratch, "DOTNET_ROOT", &value) && value.len) {
        out->sdk = value;
    } else {
        String own = home.len ? str_concat(arena, home, STR("/.dotnet")) : str_make("", 0);
        static const String shared[] = { STR("/usr/share/dotnet"), STR("/usr/lib/dotnet") };
        if (own.len && platform_directory_exists(scratch, own)) out->sdk = own;
        for (u32 i = 0; i < ARRAY_COUNT(shared) && !out->sdk.len; ++i) {
            if (platform_directory_exists(scratch, shared[i])) out->sdk = shared[i];
        }
    }
    if (platform_environment(arena, scratch, "NUGET_PACKAGES", &value) && value.len) out->packages = value;
    else if (home.len) out->packages = str_concat(arena, home, STR("/.nuget/packages"));
#endif
}
