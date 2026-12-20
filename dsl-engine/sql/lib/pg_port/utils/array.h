// The port: a one-dimensional array of a built-in type, as the sources make
// and read them (the engine's side converts). Not PostgreSQL's file.
#pragma once
#include "postgres.h"
#include "fmgr.h"
typedef struct ArrayType {
    int32 vl_len_;
    int ndim;
    int32 dataoffset;
    Oid elemtype;
    int nelems;
    Datum* elems;
    bool* nulls;
} ArrayType;
ArrayType* construct_array_builtin(Datum* elems, int nelems, Oid elmtype);
ArrayType* construct_md_array(Datum* elems, bool* nulls, int ndims, int* dims, int* lbs, Oid elmtype, int elmlen, bool elmbyval, char elmalign);
ArrayType* construct_empty_array(Oid elmtype);
void deconstruct_array_builtin(ArrayType* array, Oid elmtype, Datum** elemsp, bool** nullsp, int* nelemsp);
#define ARR_NDIM(a) ((a)->ndim)
#define ARR_ELEMTYPE(a) ((a)->elemtype)
#define ARR_HASNULL(a) ((a)->nulls != NULL)
#define PG_GETARG_ARRAYTYPE_P(n) ((ArrayType*) PG_GETARG_POINTER(n))
#define PG_RETURN_ARRAYTYPE_P(x) PG_RETURN_POINTER(x)
#define DatumGetArrayTypeP(X) ((ArrayType*) DatumGetPointer(X))
int ArrayGetNItems(int ndim, const int* dims);
// One dimension: its length the elements'. The data of a fixed-width type's
// elements contiguous (float4's, tsrank's weights), made on first use.
#define ARR_DIMS(a) (&(a)->nelems)
#define ARR_DATA_PTR(a) pg_port_array_data(a)
char* pg_port_array_data(ArrayType* a);
bool array_contains_nulls(const ArrayType* array);
