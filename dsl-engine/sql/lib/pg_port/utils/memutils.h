// The port (docs/sql-fts-extensions-design.md): utils/memutils.h's memory
// contexts (pg_port_rt.cpp): a call's arena, a dictionary's longer-lived one
// (lib/pg_tsearch_port.cpp's ts_cache), contexts made under them. No sizes,
// no names kept. Not PostgreSQL's file.
#pragma once
#include "postgres.h"

MemoryContext pg_port_context_create(MemoryContext parent);
#define AllocSetContextCreate(parent, name, ...) pg_port_context_create(parent)
#define AllocSetContextCreateInternal(parent, name, ...) pg_port_context_create(parent)
#define GenerationContextCreate(parent, name, ...) pg_port_context_create(parent)
#define SlabContextCreate(parent, name, ...) pg_port_context_create(parent)
#define ALLOCSET_DEFAULT_SIZES 0, 0, 0
#define ALLOCSET_SMALL_SIZES 0, 0, 0
#define ALLOCSET_START_SMALL_SIZES 0, 0, 0
#define ALLOCSET_DEFAULT_MINSIZE 0
#define ALLOCSET_DEFAULT_INITSIZE 0
#define ALLOCSET_DEFAULT_MAXSIZE 0
// palloc.h's reset callbacks (FTS3b: a regex freed with its dictionary's context).
typedef void (*MemoryContextCallbackFunction)(void* arg);
typedef struct MemoryContextCallback {
    MemoryContextCallbackFunction func;
    void* arg;
    struct MemoryContextCallback* next;
} MemoryContextCallback;
void MemoryContextRegisterResetCallback(MemoryContext context, MemoryContextCallback* cb);

void MemoryContextDelete(MemoryContext context);
void MemoryContextReset(MemoryContext context);
void MemoryContextResetOnly(MemoryContext context);
void MemoryContextDeleteChildren(MemoryContext context);
void MemoryContextSetParent(MemoryContext context, MemoryContext new_parent);
#define MemoryContextSetIdentifier(context, id) ((void) 0)
#define MemoryContextCopyAndSetIdentifier(context, id) ((void) 0)
MemoryContext GetMemoryChunkContext(void* pointer);
#define MemoryContextIsValid(context) ((context) != NULL)
#define AllocSizeIsValid(size) ((Size) (size) <= MaxAllocSize)

static inline MemoryContext MemoryContextSwitchTo(MemoryContext context)
{
    MemoryContext old = CurrentMemoryContext;
    CurrentMemoryContext = context;
    return old;
}
