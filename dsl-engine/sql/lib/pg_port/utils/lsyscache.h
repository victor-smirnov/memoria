// The port: the type output function lookups the sources use. Not PostgreSQL's file.
#pragma once
#include "postgres.h"
void getTypeOutputInfo(Oid type, Oid* typOutput, bool* typIsVarlena);
char* OidOutputFunctionCall(Oid functionId, Datum val);
#include "utils/array.h"
#include "utils/builtins.h"
