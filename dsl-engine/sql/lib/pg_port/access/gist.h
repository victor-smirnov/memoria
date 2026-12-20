// The port: GiST is not built (docs/sql-fts-extensions-design.md, 6); the
// names a header of the sources takes. Not PostgreSQL's file.
#pragma once
#include "postgres.h"
#include "access/stratnum.h"
#define GISTMaxIndexKeySize 2024
