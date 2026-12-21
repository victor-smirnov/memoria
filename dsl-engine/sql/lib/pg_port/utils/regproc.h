// The port (FTS3b): utils/regproc.h's stringToQualifiedNameList (pg_ts_cache.cpp).
#pragma once

#include "postgres.h"
#include "nodes/pg_list.h"

List* stringToQualifiedNameList(const char* string, Node* escontext);
