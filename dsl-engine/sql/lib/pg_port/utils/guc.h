// The port: the settings an extension defines are the engine's (the session's
// settings; pg_port::Call sets the variables from them). Not PostgreSQL's file.
#pragma once
#include "postgres.h"
typedef enum { PGC_INTERNAL, PGC_POSTMASTER, PGC_SIGHUP, PGC_SU_BACKEND, PGC_BACKEND, PGC_SUSET, PGC_USERSET } GucContext;
typedef enum { PGC_S_DEFAULT, PGC_S_DYNAMIC_DEFAULT, PGC_S_ENV_VAR, PGC_S_FILE, PGC_S_ARGV, PGC_S_GLOBAL, PGC_S_DATABASE,
               PGC_S_USER, PGC_S_DATABASE_USER, PGC_S_CLIENT, PGC_S_OVERRIDE, PGC_S_INTERACTIVE, PGC_S_TEST, PGC_S_SESSION } GucSource;
typedef bool (*GucRealCheckHook)(double* newval, void** extra, GucSource source);
typedef void (*GucRealAssignHook)(double newval, void* extra);
typedef const char* (*GucShowHook)(void);
#define GUC_LIST_INPUT 0x000001
#define GUC_LIST_QUOTE 0x000002
inline void DefineCustomRealVariable(const char*, const char*, const char*, double*, double, double, double, GucContext, int,
                                     GucRealCheckHook, GucRealAssignHook, GucShowHook) {}
inline void MarkGUCPrefixReserved(const char*) {}
void SetConfigOption(const char* name, const char* value, GucContext context, GucSource source);
char* GetConfigOptionByName(const char* name, const char** varname, bool missing_ok);
