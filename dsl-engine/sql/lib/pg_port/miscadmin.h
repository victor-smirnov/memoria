// The port (docs/sql-fts-extensions-design.md): miscadmin.h's names it uses. Not PostgreSQL's file.
#pragma once
#include "postgres.h"
// The default char signedness of the cluster (pg_control's): x86's, signed.
inline bool GetDefaultCharSignedness(void) { return true; }
