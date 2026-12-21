// The port (docs/sql-fts-extensions-design.md): commands/defrem.h's option
// readers (define.c's) and tsearchcmds.c's deserialize_deflist (a headline's
// options). Not PostgreSQL's file.
#pragma once
#include "postgres.h"
#include "nodes/pg_list.h"

char* defGetString(DefElem* def);
bool defGetBoolean(DefElem* def);
int32 defGetInt32(DefElem* def);
double defGetNumeric(DefElem* def);
List* deserialize_deflist(Datum txt);
