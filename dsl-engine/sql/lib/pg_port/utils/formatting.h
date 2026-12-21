// The port: utils/formatting.h's case functions (collation.cpp's under the
// database's or the given collation). Not PostgreSQL's file.
#pragma once
#include "postgres.h"
char* str_tolower(const char* buff, size_t nbytes, Oid collid);
char* str_toupper(const char* buff, size_t nbytes, Oid collid);
char* str_initcap(const char* buff, size_t nbytes, Oid collid);
char* str_casefold(const char* buff, size_t nbytes, Oid collid);
