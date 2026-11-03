// sha256.h - SHA-256 (FIPS 180-4), streamed.
//
// The updater checks a downloaded build against the hash its release lists.
// The IDE's own code does the hashing, so it needs no OS crypto provider
// (which allocates) and works the same on every platform. Feed any number
// of pieces of any size; the state is a plain struct on the caller's stack.
#pragma once

#include "base/base.h"

#define SHA256_DIGEST_SIZE 32
#define SHA256_HEX_SIZE 64   // the digest as lowercase hex, without a terminator

struct Sha256 {
    u32 state[8];
    u64 length;       // bytes fed so far
    u8  block[64];    // the block being filled
    u32 used;         // bytes of it filled
};

void sha256_begin(Sha256* s);
void sha256_feed(Sha256* s, const void* data, u64 size);
void sha256_end(Sha256* s, u8 digest[SHA256_DIGEST_SIZE]);

// The digest as lowercase hex in `out` (SHA256_HEX_SIZE bytes, not terminated).
void sha256_hex(const u8 digest[SHA256_DIGEST_SIZE], char out[SHA256_HEX_SIZE]);
