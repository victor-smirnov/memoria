// Full text search (docs/sql-fts-extensions-design.md, FTS1, FTS2): PostgreSQL
// 19.0's src/backend/utils/adt/ts*.c, src/backend/nodes/list.c and
// src/backend/tsearch's parser, its dictionary simple and to_tsvector's
// family (ts_utils.c, dict.c, dict_simple.c, ts_parse.c, wparser_def.c,
// to_tsany.c, wparser.c's headlines; ts_cache.c is the engine's,
// pg_ts_cache.cpp) and commands/tsearchcmds.c's deserialize_deflist, compiled as
// C++ in this translation unit against the port's stand-ins for the server
// (lib/pg_port, pg_port_rt.cpp). The sources are PostgreSQL's but for the parts
// the engine does itself (unnest(tsvector), ts_stat, the triggers,
// ts_rewrite(tsquery, text): marked MEMORIA in them). Their license:
// lib/pg_port/COPYRIGHT. The engine's side: pg_tsearch.cpp.

#define MEMORIA_PORT 1

// Every header the sources include, before `operator` is a name below.
#include "postgres.h"
#include <limits.h>
#include <math.h>
#include "catalog/pg_type.h"
#include "common/int.h"
#include "lib/qunique.h"
#include "lib/stringinfo.h"
#include "libpq/pqformat.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "nodes/miscnodes.h"
#include "nodes/pg_list.h"
#include "port/pg_bitutils.h"
#include "tsearch/ts_locale.h"
#include "tsearch/ts_type.h"
#include "tsearch/ts_utils.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/memdebug.h"
#include "utils/memutils.h"
#include "utils/pg_crc.h"
#include "varatt.h"
#include <ctype.h>
#include <wctype.h>
#include "catalog/pg_collation_d.h"
#include "commands/defrem.h"
#include "tsearch/ts_cache.h"
#include "tsearch/ts_public.h"
#include "utils/formatting.h"
#include "utils/jsonfuncs.h"
#include "utils/pg_locale.h"

// C's identifiers that are C++'s keywords (tsquery.c's `int8 *operator`).
#define operator pg_port_operator

#include "adt/list.c"
#include "adt/tsvector.c"
#include "adt/tsvector_parser.c"
#include "adt/tsvector_op.c"
#include "adt/tsquery.c"
#include "adt/tsquery_op.c"
#include "adt/tsquery_util.c"
#include "adt/tsquery_cleanup.c"
#include "adt/tsquery_rewrite.c"
#include "adt/tsrank.c"
#include "tsearch/ts_utils.c"
#include "tsearch/dict.c"
#include "tsearch/dict_simple.c"
#include "tsearch/ts_parse.c"
#include "tsearch/wparser_def.c"
#include "tsearch/to_tsany.c"
#include "tsearch/wparser.c"
#include "commands/tsearchcmds.c"

#undef operator
