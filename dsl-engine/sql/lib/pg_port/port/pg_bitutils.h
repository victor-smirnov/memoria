// The port (docs/sql-fts-extensions-design.md): port/pg_bitutils.h's bit
// arithmetic, by the compiler's builtins. Not PostgreSQL's file.
#pragma once
#include "postgres.h"

static inline int pg_leftmost_one_pos32(uint32 word) { return 31 - __builtin_clz(word); }
static inline int pg_leftmost_one_pos64(uint64 word) { return 63 - __builtin_clzll(word); }
static inline int pg_rightmost_one_pos32(uint32 word) { return __builtin_ctz(word); }
static inline int pg_rightmost_one_pos64(uint64 word) { return __builtin_ctzll(word); }
static inline uint32 pg_nextpower2_32(uint32 num) { return (num & (num - 1)) == 0 ? num : ((uint32) 1) << (pg_leftmost_one_pos32(num) + 1); }
static inline uint64 pg_nextpower2_64(uint64 num) { return (num & (num - 1)) == 0 ? num : ((uint64) 1) << (pg_leftmost_one_pos64(num) + 1); }
static inline uint32 pg_prevpower2_32(uint32 num) { return ((uint32) 1) << pg_leftmost_one_pos32(num); }
static inline int pg_popcount32(uint32 word) { return __builtin_popcount(word); }
static inline int pg_popcount64(uint64 word) { return __builtin_popcountll(word); }
// PB3 (varbit.c's bit_count): the one bits of `bytes` bytes.
static inline uint64 pg_popcount(const char* buf, int bytes)
{
    uint64 n = 0;
    for (int i = 0; i < bytes; i++) n += uint64(__builtin_popcount(unsigned((unsigned char) buf[i])));
    return n;
}
