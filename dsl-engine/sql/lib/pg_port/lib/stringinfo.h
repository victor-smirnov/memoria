// The port (docs/sql-fts-extensions-design.md): lib/stringinfo.h's growing
// buffer, palloc'd in the call's arena (pg_port_rt.cpp). Not PostgreSQL's file.
#pragma once
#include "postgres.h"

typedef struct StringInfoData {
    char* data;
    int len;
    int maxlen;
    int cursor;
} StringInfoData;
typedef StringInfoData* StringInfo;

StringInfo makeStringInfo(void);
void initStringInfo(StringInfo str);
void resetStringInfo(StringInfo str);
void appendStringInfo(StringInfo str, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void appendStringInfoString(StringInfo str, const char* s);
void appendStringInfoChar(StringInfo str, char ch);
void appendStringInfoSpaces(StringInfo str, int count);
void appendBinaryStringInfo(StringInfo str, const void* data, int datalen);
void appendBinaryStringInfoNT(StringInfo str, const void* data, int datalen);
void enlargeStringInfo(StringInfo str, int needed);
void destroyStringInfo(StringInfo str);
#define appendStringInfoCharMacro(str, ch) appendStringInfoChar(str, ch)
