// The port (FTS3b): catalog/namespace.h's lookup the thesaurus makes of its
// subdictionary, by the database's objects (pg_ts_cache.cpp).
#pragma once

#include "postgres.h"
#include "nodes/pg_list.h"

Oid get_ts_dict_oid(List* names, bool missing_ok);
Oid get_ts_config_oid(List* names, bool missing_ok);
