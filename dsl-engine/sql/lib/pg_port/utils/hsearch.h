// The port (docs/sql-fts-extensions-design.md, R2b): utils/hsearch.h's
// dynahash calls trgm_regexp.c makes (pg_port_rt.cpp): a table of fixed-size
// entries keyed by their first `keysize` bytes (HASH_BLOBS), allocated in the
// table's memory context, gone with it. Not PostgreSQL's file.
#pragma once
#include "postgres.h"

typedef struct HTAB HTAB;

typedef struct HASHCTL {
    Size keysize;
    Size entrysize;
    MemoryContext hcxt;
} HASHCTL;

#define HASH_ELEM 0x0010
#define HASH_BLOBS 0x0020
#define HASH_CONTEXT 0x0400

typedef enum {
    HASH_FIND,
    HASH_ENTER,
    HASH_REMOVE,
    HASH_ENTER_NULL
} HASHACTION;

typedef struct {
    HTAB* hashp;
    Size pos;
} HASH_SEQ_STATUS;

HTAB* hash_create(const char* tabname, long nelem, const HASHCTL* info, int flags);
void* hash_search(HTAB* hashp, const void* keyPtr, HASHACTION action, bool* foundPtr);
void hash_seq_init(HASH_SEQ_STATUS* status, HTAB* hashp);
void* hash_seq_search(HASH_SEQ_STATUS* status);
void hash_seq_term(HASH_SEQ_STATUS* status);
long hash_get_num_entries(HTAB* hashp);
void hash_destroy(HTAB* hashp);
