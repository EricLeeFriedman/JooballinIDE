// dotnet.cpp - .NET namespaces, types and members from assembly metadata, and
// the assemblies a solution's C# projects compile against.
#include "code/dotnet.h"
#include "base/hash.h"
#include "base/platform.h"
#include "code/search.h"
#include "solution/solution.h"
#include "code/symbols.h"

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

u64 dotnet_types_memory_required(void) {
    return DOTNET_NAME_BYTES + (u64)DOTNET_MAX_NAMES * (2 * sizeof(u32) + sizeof(u8)) +
           (u64)DOTNET_NAME_SLOTS * sizeof(u32) +
           (u64)DOTNET_MAX_TYPES * (5 * sizeof(u32) + sizeof(u16) + sizeof(u8)) +
           (u64)DOTNET_TYPE_SLOTS * sizeof(u32) + (u64)DOTNET_MAX_MEMBERS * (sizeof(u32) + 2 * sizeof(u8)) + 16 * 64;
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
    t->type_slots = (u32*)arena_push_zero(arena, (u64)DOTNET_TYPE_SLOTS * sizeof(u32), 64);
    t->member_name = (u32*)arena_push(arena, (u64)DOTNET_MAX_MEMBERS * sizeof(u32), 64);
    t->member_kind = (u8*)arena_push(arena, (u64)DOTNET_MAX_MEMBERS * sizeof(u8), 64);
    t->member_flags = (u8*)arena_push(arena, (u64)DOTNET_MAX_MEMBERS * sizeof(u8), 64);
    return t->chars && t->name_start && t->name_len && t->name_mask && t->name_slots && t->type_name &&
           t->type_namespace && t->type_kind && t->type_base_name && t->type_base_namespace && t->type_first &&
           t->type_member_count && t->type_slots && t->member_name && t->member_kind && t->member_flags;
}

void dotnet_types_clear(DotnetTypes* t) {
    if (!t->chars) return;
    if (t->name_count) memset(t->name_slots, 0, (u64)DOTNET_NAME_SLOTS * sizeof(u32));
    if (t->type_count) memset(t->type_slots, 0, (u64)DOTNET_TYPE_SLOTS * sizeof(u32));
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

// The columns of every table up to ExportedType, the last one read.
static const u8 k_columns[T_EXPORTEDTYPE + 1][10] = {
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
    DnTables  info;
    u64       sorted;                      // which tables are sorted
    u64       at[T_EXPORTEDTYPE + 1];      // where each table's rows start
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

static void dn_add_member(DotnetTypes* out, String name, u8 kind, u8 flags) {
    if (!name.len || !dn_ident_char(name.data[0]) || (name.data[0] >= '0' && name.data[0] <= '9')) return;
    for (u32 i = 0; i < name.len; ++i) {
        if (!dn_ident_char(name.data[i])) return;   // explicit implementations, compiler names
    }
    u32 n = dn_name(out, name);
    if (n == INVALID_INDEX) return;
    // Overloads are next to each other: one item.
    if (out->member_count && out->member_name[out->member_count - 1] == n) return;
    if (out->member_count >= DOTNET_MAX_MEMBERS) {
        out->truncated = 1;
        return;
    }
    u32 i = out->member_count++;
    out->member_name[i] = n;
    out->member_kind[i] = kind;
    out->member_flags[i] = flags;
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
        dn_add_member(out, dn_cell_string(m, T_FIELD, f, 1), kind, is_static ? DOTNET_MEMBER_STATIC : 0);
    }
    dn_list_range(m, T_TYPEDEF, type, 5, T_METHOD, &first, &end);
    for (u32 f = first; f < end; ++f) {
        u32 flags = dn_cell(m, T_METHOD, f, 2);
        if ((flags & 7) != 6 || (flags & 0x800)) continue;   // public, not accessors, operators or constructors
        dn_add_member(out, dn_cell_string(m, T_METHOD, f, 3), SYMBOL_FUNCTION,
                      (flags & 0x10) ? DOTNET_MEMBER_STATIC : 0);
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
            if (!dn_accessor_public(m, (p << 1) | (maps[k][1] == T_PROPERTY ? 1u : 0u), &is_static)) continue;
            dn_add_member(out, dn_cell_string(m, maps[k][1], p, 1), (u8)maps[k][2],
                          is_static ? DOTNET_MEMBER_STATIC : 0);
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
        out->type_first[t] = out->member_count;
        if (members) dn_read_members(m, r, kind == SYMBOL_ENUM, out);
        out->type_member_count[t] = out->member_count - out->type_first[t];
        u32 at = dn_type_hash(space, name);
        while (out->type_slots[at]) at = (at + 1) & (DOTNET_TYPE_SLOTS - 1);
        out->type_slots[at] = t + 1;
    }
}

b32 dotnet_read_metadata(String metadata_bytes, DotnetNamespaces* out, DotnetTypes* types) {
    // The metadata root and its streams.
    const u8* m = (const u8*)metadata_bytes.data;
    u32 metadata_size = metadata_bytes.len;
    if (metadata_size < 20 || dn_u32(m) != 0x424A5342u) return 0;
    u32 version_length = dn_u32(m + 12);
    if (version_length > 255 || !dn_in(16 + (u64)version_length, 4, metadata_size)) return 0;
    u32 at = 16 + version_length;
    u32 stream_count = dn_u16(m + at + 2);
    at += 4;
    String tables = str_make("", 0), strings = str_make("", 0);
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
    }
    if (tables.len < 24 || !strings.len) return 0;

    // The tables stream: which tables are present, their row counts, then
    // the rows of each, in table order.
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
    DnMeta meta;
    memset(&meta, 0, sizeof(meta));
    meta.t = t;
    meta.len = tables.len;
    meta.strings = strings;
    meta.info = info;
    meta.sorted = (u64)dn_u32(t + 16) | ((u64)dn_u32(t + 20) << 32);
    u64 offset = at;
    for (u32 i = 0; i <= T_EXPORTEDTYPE; ++i) {
        meta.at[i] = offset;
        offset += (u64)info.rows[i] * dn_row_size(&info, i);
    }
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

static void dn_add_package(DnResolve* r, String id, String version, DnFramework target) {
    if (!r->roots->packages.len || !dn_valid_name(id)) return;
    ArenaMark mark = arena_mark(r->scratch);
    // The global packages folder names packages and versions in lower case.
    char lower[129];
    for (u32 i = 0; i < id.len; ++i) lower[i] = char_lower(id.data[i]);
    lower[id.len] = 0;
    String dir = dn_join(r, r->scratch, r->roots->packages, str_make(lower, id.len));
    char picked[128];
    if (dir.len && dn_pick_version(r, dir, 0, version, picked, sizeof(picked))) {
        String root = dn_join(r, r->scratch, dir, str_cstr(picked));
        static const String kinds[] = { STR("ref"), STR("lib") };
        for (u32 k = 0; k < ARRAY_COUNT(kinds); ++k) {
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
    if (!r.list || !out->paths) {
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
