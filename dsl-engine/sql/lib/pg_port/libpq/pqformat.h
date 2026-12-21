// The port (docs/sql-fts-extensions-design.md): libpq/pqformat.h's binary
// send and receive of a type (big-endian integers, text in the database's
// encoding, UTF8). Not PostgreSQL's file; pg_port_rt.cpp.
#pragma once
#include "postgres.h"
#include "lib/stringinfo.h"

void pq_begintypsend(StringInfo buf);
bytea* pq_endtypsend(StringInfo buf);
void pq_sendbyte(StringInfo buf, uint8 byt);
void pq_sendint8(StringInfo buf, uint8 i);
void pq_sendint16(StringInfo buf, uint16 i);
void pq_sendint32(StringInfo buf, uint32 i);
void pq_sendint64(StringInfo buf, uint64 i);
void pq_sendbytes(StringInfo buf, const void* data, int datalen);
void pq_sendtext(StringInfo buf, const char* str, int slen);
void pq_sendstring(StringInfo buf, const char* str);
void pq_sendfloat4(StringInfo buf, float4 f);
void pq_sendfloat8(StringInfo buf, float8 f);
int pq_getmsgbyte(StringInfo msg);
unsigned int pq_getmsgint(StringInfo msg, int b);
int64 pq_getmsgint64(StringInfo msg);
float4 pq_getmsgfloat4(StringInfo msg);
float8 pq_getmsgfloat8(StringInfo msg);
const char* pq_getmsgbytes(StringInfo msg, int datalen);
void pq_copymsgbytes(StringInfo msg, void* buf, int datalen);
char* pq_getmsgtext(StringInfo msg, int rawbytes, int* nbytes);
const char* pq_getmsgstring(StringInfo msg);
void pq_getmsgend(StringInfo msg);
