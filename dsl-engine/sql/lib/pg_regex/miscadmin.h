// The port's stand-in for PostgreSQL's miscadmin.h (see postgres.h here).
#pragma once

// The running statement's interrupt polled (pg_regex.cpp); a request ends
// the regex's operation as stack_is_too_deep() does: REG_ETOOBIG, reported as
// the statement's 57014.
void pg_regex_check_interrupts() noexcept;
bool stack_is_too_deep() noexcept;
#define CHECK_FOR_INTERRUPTS() pg_regex_check_interrupts()
