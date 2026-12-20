// The port (docs/sql-fts-extensions-design.md): nodes/miscnodes.h's soft
// errors. A context the engine passes records the error (pg_input_is_valid)
// instead of the call's error. Not PostgreSQL's file.
#pragma once
#include "postgres.h"
#include "nodes/nodes.h"

typedef struct ErrorData ErrorData;
typedef struct ErrorSaveContext {
    NodeTag type;
    bool error_occurred;
    bool details_wanted;
    ErrorData* error_data;
} ErrorSaveContext;

#define SOFT_ERROR_OCCURRED(escontext) \
    ((escontext) != NULL && IsA(escontext, ErrorSaveContext) && ((ErrorSaveContext*) (escontext))->error_occurred)
