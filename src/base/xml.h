// xml.h - a minimal, non-allocating XML pull parser.
//
// The parser tokenizes in place: names, attribute blocks and text are slices
// of the input. It understands elements, attributes, text, CDATA, comments,
// processing instructions and DOCTYPE declarations, which is everything that
// .slnx and MSBuild project files use. It never recurses and never allocates.
// Entity decoding is done on demand with xml_decode().
#pragma once

#include "base/arena.h"

enum XmlTokenKind {
    XML_TOKEN_EOF = 0,
    XML_TOKEN_OPEN,   // <Name attr="v"> or <Name/> (a CLOSE token follows a self-closing tag)
    XML_TOKEN_CLOSE,  // </Name>
    XML_TOKEN_TEXT,   // character data (raw, may contain entities unless is_cdata)
    XML_TOKEN_ERROR,
};

struct XmlToken {
    XmlTokenKind kind;
    String       name;   // element name for OPEN/CLOSE
    String       attrs;  // raw attribute block for OPEN
    String       text;   // TEXT payload
    u32          depth;  // element depth: the document element has depth 1
    b32          self_closing;
    b32          is_cdata;
};

struct XmlParser {
    const char* at;
    const char* end;
    u32         depth;
    b32         pending_close;
    String      pending_name;
    b32         error;
};

void xml_init(XmlParser* parser, String text);
// Advances to the next token. Returns 0 on EOF or error (token->kind tells which).
b32  xml_next(XmlParser* parser, XmlToken* token);
// Skips the rest of the element whose OPEN token was just returned.
void xml_skip_element(XmlParser* parser, const XmlToken* open);
// Looks up attribute `name` (case-sensitive) and returns its raw value.
b32  xml_attr(String attrs, String name, String* out_raw_value);
// Consumes one attribute from the block, returning its name and raw value.
b32  xml_next_attr(String* attrs, String* out_name, String* out_raw_value);
// Strips a namespace prefix: "x:Name" -> "Name".
String xml_local_name(String name);
// Decodes entity references. Returns `raw` unchanged (zero copy) when it
// contains no '&'.
String xml_decode(Arena* arena, String raw);
