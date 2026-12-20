// The port (docs/sql-fts-extensions-design.md): utils/jsonfuncs.h's iteration
// of a json(b) value's strings for to_tsvector's json forms; the engine walks
// its own json and jsonb (pg_port_rt.cpp). A Jsonb is the engine's image as a
// varlena. Not PostgreSQL's file.
#pragma once
#include "postgres.h"

typedef struct Jsonb Jsonb;
#define DatumGetJsonbP(d) ((Jsonb*) DatumGetPointer(d))
#define PG_GETARG_JSONB_P(x) DatumGetJsonbP(PG_GETARG_DATUM(x))

typedef enum JsonToIndex {
    jtiKey = 0x01,
    jtiString = 0x02,
    jtiNumeric = 0x04,
    jtiBool = 0x08,
    jtiAll = jtiKey | jtiString | jtiNumeric | jtiBool
} JsonToIndex;

#define JsonbPGetDatum(p) PointerGetDatum(p)
#define PG_RETURN_JSONB_P(x) PG_RETURN_POINTER(x)

typedef void (*JsonIterateStringValuesAction) (void* state, char* elem_value, int elem_len);
typedef text* (*JsonTransformStringValuesAction) (void* state, char* elem_value, int elem_len);
Jsonb* transform_jsonb_string_values(Jsonb* jsonb, void* action_state, JsonTransformStringValuesAction transform_action);
text* transform_json_string_values(text* json, void* action_state, JsonTransformStringValuesAction transform_action);
uint32 parse_jsonb_index_flags(Jsonb* jb);
void iterate_jsonb_values(Jsonb* jb, uint32 flags, void* state, JsonIterateStringValuesAction action);
void iterate_json_values(text* json, uint32 flags, void* action_state, JsonIterateStringValuesAction action);
