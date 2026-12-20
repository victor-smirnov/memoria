// The port: index strategies' numbers (access/stratnum.h). Not PostgreSQL's file.
#pragma once
#include "postgres.h"
typedef uint16 StrategyNumber;
#define InvalidStrategy ((StrategyNumber) 0)
#define BTLessStrategyNumber 1
#define BTLessEqualStrategyNumber 2
#define BTEqualStrategyNumber 3
#define BTGreaterEqualStrategyNumber 4
#define BTGreaterStrategyNumber 5
#define BTMaxStrategyNumber 5
#define RTOverlapStrategyNumber 3
#define RTContainsStrategyNumber 7
#define RTContainedByStrategyNumber 8
