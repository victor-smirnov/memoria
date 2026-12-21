// The port (docs/sql-fts-extensions-design.md): fmgr.h's calling convention,
// no function manager: a call's arguments as Datums, its result a Datum.
// Not PostgreSQL's file.
#pragma once
#include "postgres.h"

typedef struct NullableDatum {
    Datum value;
    bool isnull;
} NullableDatum;

#define FUNC_MAX_ARGS 8
struct FunctionCallInfoBaseData;
typedef struct FmgrInfo {
    Datum (*fn_addr)(struct FunctionCallInfoBaseData*);   // FTS2: ts_cache's parser and dictionary methods
    void* fn_extra;
    MemoryContext fn_mcxt;
    Oid fn_oid;
    short fn_nargs;
    bool fn_strict;
} FmgrInfo;
typedef struct FunctionCallInfoBaseData {
    FmgrInfo* flinfo;
    void* context;
    void* resultinfo;
    Oid fncollation;
    bool isnull;
    short nargs;
    NullableDatum args[FUNC_MAX_ARGS];
} FunctionCallInfoBaseData;
typedef FunctionCallInfoBaseData* FunctionCallInfo;
typedef Datum (*PGFunction)(FunctionCallInfo fcinfo);
#define LOCAL_FCINFO(name, nargs) FunctionCallInfoBaseData name##data{}; FunctionCallInfo name = &name##data

#define PG_FUNCTION_ARGS FunctionCallInfo fcinfo
#define PG_FUNCTION_INFO_V1(funcname) extern Datum funcname(PG_FUNCTION_ARGS)
#define PG_MODULE_MAGIC_EXT(...) static_assert(true)
#define PG_MODULE_MAGIC static_assert(true)
#define PG_NARGS() (fcinfo->nargs)
#define PG_ARGISNULL(n) (fcinfo->args[n].isnull)
#define PG_GET_COLLATION() (fcinfo->fncollation)
#define PG_GETARG_DATUM(n) (fcinfo->args[n].value)
#define PG_GETARG_INT32(n) DatumGetInt32(PG_GETARG_DATUM(n))
#define PG_GETARG_UINT32(n) DatumGetUInt32(PG_GETARG_DATUM(n))
#define PG_GETARG_INT16(n) DatumGetInt16(PG_GETARG_DATUM(n))
#define PG_GETARG_INT64(n) DatumGetInt64(PG_GETARG_DATUM(n))
#define PG_GETARG_CHAR(n) DatumGetChar(PG_GETARG_DATUM(n))
#define PG_GETARG_BOOL(n) DatumGetBool(PG_GETARG_DATUM(n))
#define PG_GETARG_OID(n) DatumGetObjectId(PG_GETARG_DATUM(n))
#define PG_GETARG_POINTER(n) DatumGetPointer(PG_GETARG_DATUM(n))
#define PG_GETARG_CSTRING(n) DatumGetCString(PG_GETARG_DATUM(n))
#define PG_GETARG_FLOAT4(n) DatumGetFloat4(PG_GETARG_DATUM(n))
#define PG_GETARG_FLOAT8(n) DatumGetFloat8(PG_GETARG_DATUM(n))
#define PG_GETARG_TEXT_P(n) ((text*) PG_GETARG_POINTER(n))
#define PG_GETARG_TEXT_PP(n) ((text*) PG_GETARG_POINTER(n))
#define PG_GETARG_TEXT_P_COPY(n) ((text*) pg_port_copy_varlena((text*) PG_GETARG_POINTER(n)))
#define PG_GETARG_BYTEA_PP(n) ((bytea*) PG_GETARG_POINTER(n))
#define PG_GETARG_VARLENA_P(n) ((struct varlena*) PG_GETARG_POINTER(n))
#define PG_GETARG_VARLENA_PP(n) ((struct varlena*) PG_GETARG_POINTER(n))
#define PG_FREE_IF_COPY(ptr, n) ((void) 0)
#define PG_RETURN_DATUM(x) return (x)
#define PG_RETURN_NULL() do { fcinfo->isnull = true; return (Datum) 0; } while (0)
#define PG_RETURN_VOID() return (Datum) 0
#define PG_RETURN_INT32(x) return Int32GetDatum(x)
#define PG_RETURN_UINT32(x) return UInt32GetDatum(x)
#define PG_RETURN_INT16(x) return Int16GetDatum(x)
#define PG_RETURN_INT64(x) return Int64GetDatum(x)
#define PG_RETURN_CHAR(x) return CharGetDatum(x)
#define PG_RETURN_BOOL(x) return BoolGetDatum(x)
#define PG_RETURN_OID(x) return ObjectIdGetDatum(x)
#define PG_RETURN_POINTER(x) return PointerGetDatum(x)
#define PG_RETURN_CSTRING(x) return CStringGetDatum(x)
#define PG_RETURN_FLOAT4(x) return Float4GetDatum(x)
#define PG_RETURN_FLOAT8(x) return Float8GetDatum(x)
#define PG_RETURN_TEXT_P(x) PG_RETURN_POINTER(x)
#define PG_RETURN_BYTEA_P(x) PG_RETURN_POINTER(x)
#define PG_RETURN_VARCHAR_P(x) PG_RETURN_POINTER(x)

// A direct call (fmgr.c's DirectFunctionCallN): a NULL result is an error.
Datum pg_port_direct_call(PGFunction func, Oid collation, int nargs, const Datum* args);
#define DirectFunctionCall1Coll(func, collation, a1) ({ Datum pg_port_a_[] = {(a1)}; pg_port_direct_call(func, collation, 1, pg_port_a_); })
#define DirectFunctionCall2Coll(func, collation, a1, a2) ({ Datum pg_port_a_[] = {(a1), (a2)}; pg_port_direct_call(func, collation, 2, pg_port_a_); })
#define DirectFunctionCall3Coll(func, collation, a1, a2, a3) ({ Datum pg_port_a_[] = {(a1), (a2), (a3)}; pg_port_direct_call(func, collation, 3, pg_port_a_); })
#define DirectFunctionCall4Coll(func, collation, a1, a2, a3, a4) ({ Datum pg_port_a_[] = {(a1), (a2), (a3), (a4)}; pg_port_direct_call(func, collation, 4, pg_port_a_); })
#define DirectFunctionCall1(func, a1) DirectFunctionCall1Coll(func, InvalidOid, a1)
#define DirectFunctionCall2(func, a1, a2) DirectFunctionCall2Coll(func, InvalidOid, a1, a2)
#define DirectFunctionCall3(func, a1, a2, a3) DirectFunctionCall3Coll(func, InvalidOid, a1, a2, a3)
#define DirectFunctionCall4(func, a1, a2, a3, a4) DirectFunctionCall4Coll(func, InvalidOid, a1, a2, a3, a4)

// A call through an FmgrInfo set up by the port (fn_addr): FunctionCallN's;
// a NULL result is an error.
Datum pg_port_fmgr_call(FmgrInfo* flinfo, Oid collation, int nargs, const Datum* args);
#define FunctionCall1Coll(flinfo, collation, a1) ({ Datum pg_port_a_[] = {(a1)}; pg_port_fmgr_call(flinfo, collation, 1, pg_port_a_); })
#define FunctionCall2Coll(flinfo, collation, a1, a2) ({ Datum pg_port_a_[] = {(a1), (a2)}; pg_port_fmgr_call(flinfo, collation, 2, pg_port_a_); })
#define FunctionCall3Coll(flinfo, collation, a1, a2, a3) ({ Datum pg_port_a_[] = {(a1), (a2), (a3)}; pg_port_fmgr_call(flinfo, collation, 3, pg_port_a_); })
#define FunctionCall4Coll(flinfo, collation, a1, a2, a3, a4) ({ Datum pg_port_a_[] = {(a1), (a2), (a3), (a4)}; pg_port_fmgr_call(flinfo, collation, 4, pg_port_a_); })
#define FunctionCall1(flinfo, a1) FunctionCall1Coll(flinfo, InvalidOid, a1)
#define FunctionCall2(flinfo, a1, a2) FunctionCall2Coll(flinfo, InvalidOid, a1, a2)
#define FunctionCall3(flinfo, a1, a2, a3) FunctionCall3Coll(flinfo, InvalidOid, a1, a2, a3)
#define FunctionCall4(flinfo, a1, a2, a3, a4) FunctionCall4Coll(flinfo, InvalidOid, a1, a2, a3, a4)
