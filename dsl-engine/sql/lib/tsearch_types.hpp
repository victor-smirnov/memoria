// Full text search (docs/sql-fts-extensions-design.md, FTS1): tsvector's and
// tsquery's input, output and order (pg_tsearch.cpp), for value.cpp and the
// codecs. A value's bytes (Value::s) are PostgreSQL's image of it without the
// varlena header (TSVectorData, TSQueryData from `size` on).
#pragma once

#include <memoria/core/error.hpp>

#include <cstdint>
#include <string>
#include <string_view>

namespace memoria::sql::tsearch {

// Input and output (tsvectorin, tsvectorout, tsqueryin, tsqueryout): 22P02,
// 54000 and the parsers' errors as PostgreSQL's.
Expected<std::string> vector_in(std::string_view text);
Expected<std::string> vector_out(std::string_view image);
Expected<std::string> query_in(std::string_view text);
Expected<std::string> query_out(std::string_view image);
// Binary I/O (tsvectorsend, tsvectorrecv, tsquerysend, tsqueryrecv).
Expected<std::string> vector_send(std::string_view image);
Expected<std::string> vector_recv(std::string_view bytes);
Expected<std::string> query_send(std::string_view image);
Expected<std::string> query_recv(std::string_view bytes);

// A key of the value whose byte order is PostgreSQL's btree order
// (silly_cmp_tsvector, CompareTSQ) and whose equality is its equality: the
// engine's compare, hash and index keys are of it. Self-delimiting.
void vector_key(std::string_view image, std::string& out);
void query_key(std::string_view image, std::string& out);
int vector_compare(std::string_view a, std::string_view b) noexcept;
int query_compare(std::string_view a, std::string_view b) noexcept;
uint64_t vector_hash(std::string_view image) noexcept;
uint64_t query_hash(std::string_view image) noexcept;

}
