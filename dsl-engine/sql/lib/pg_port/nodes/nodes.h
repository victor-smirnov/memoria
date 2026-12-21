// The port (docs/sql-fts-extensions-design.md): nodes/nodes.h's tags of the
// nodes the ported sources make (lists, the soft error context). Not
// PostgreSQL's file.
#pragma once
#include "postgres.h"

typedef enum NodeTag {
    T_Invalid = 0,
    T_List,
    T_IntList,
    T_OidList,
    T_XidList,
    T_ErrorSaveContext,
    T_Integer,
    T_Float,
    T_Boolean,
    T_String,
    T_DefElem,
} NodeTag;
typedef struct Node {
    NodeTag type;
} Node;
#define nodeTag(nodeptr) (((const Node*) (nodeptr))->type)
#define IsA(nodeptr, _type_) (nodeTag(nodeptr) == T_##_type_)
#define castNode(_type_, nodeptr) ((_type_*) (nodeptr))
#define makeNode(_type_) ((_type_*) pg_port_new_node(sizeof(_type_), T_##_type_))
inline Node* pg_port_new_node(size_t size, NodeTag tag)
{
    Node* n = (Node*) palloc0(size);
    n->type = tag;
    return n;
}
// equal(): nodes of the kinds above only (lists of pointers compare as pointers).
bool equal(const void* a, const void* b);
// copyObject(): no node of the port's is copied deeply (list_copy_deep: an error).
void* copyObjectImpl(const void* obj);
#define copyObject(obj) ((__typeof__(obj)) copyObjectImpl(obj))
// value.h's String and parsenodes.h's DefElem: a dictionary's or a
// headline's options (name = value), as ts_cache and deserialize_deflist make them.
typedef struct String {
    NodeTag type;
    char* sval;
} String;
#define strVal(v) (((String*) (v))->sval)
String* makeString(char* str);
typedef struct Integer {
    NodeTag type;
    int ival;
} Integer;
typedef struct Float {
    NodeTag type;
    char* fval;
} Float;
typedef struct Boolean {
    NodeTag type;
    bool boolval;
} Boolean;
#define intVal(v) (((Integer*) (v))->ival)
#define floatVal(v) atof(((Float*) (v))->fval)
#define boolVal(v) (((Boolean*) (v))->boolval)
Integer* makeInteger(int i);
Float* makeFloat(char* numericStr);
Boolean* makeBoolean(bool val);
typedef enum DefElemAction { DEFELEM_UNSPEC, DEFELEM_SET, DEFELEM_ADD, DEFELEM_DROP } DefElemAction;
typedef struct DefElem {
    NodeTag type;
    char* defnamespace;
    char* defname;
    Node* arg;
    DefElemAction defaction;
    int location;
} DefElem;
DefElem* makeDefElem(char* name, Node* arg, int location);
typedef double Cardinality;
typedef double Cost;
