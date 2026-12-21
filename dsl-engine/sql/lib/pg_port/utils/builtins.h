// The port: utils/builtins.h's text conversions. Not PostgreSQL's file.
#pragma once
#include "postgres.h"
#include "fmgr.h"
text* cstring_to_text(const char* s);
text* cstring_to_text_with_len(const char* s, int len);
char* text_to_cstring(const text* t);
void text_to_cstring_buffer(const text* src, char* dst, size_t dst_len);
#define CStringGetTextDatum(s) PointerGetDatum(cstring_to_text(s))
#define TextDatumGetCString(d) text_to_cstring((text *) DatumGetPointer(d))
// numutils.c's
int32 pg_strtoint32(const char* s);
#include "utils/fmgrprotos.h"
