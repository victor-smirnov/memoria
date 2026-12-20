// bit and bit varying (docs/sql-pgboss-design.md, PB3): their input, output,
// coercions and order (pg_varbit.cpp), for value.cpp and the codecs. A value's
// bytes (Value::s) are PostgreSQL's VarBit without its varlena header: the bit
// length (int32, native order), then the bits, the last byte's unused bits 0.
#pragma once

#include <memoria/core/error.hpp>

#include <cstdint>
#include <string>
#include <string_view>

namespace memoria::sql::varbit {

// The input (bit_in, varbit_in: '0101', 'b0101', 'x1F') of a type of the
// length `typmod` (-1: any): the value's bytes.
Expected<std::string> input(std::string_view text, bool varying, int32_t typmod);
// bit_out: the digits.
std::string output(std::string_view image);
// The coercion to a type's length (bit(), varbit(): `explicit_` a cast's,
// padding or truncating; else 22026 on another length).
Expected<std::string> coerce(std::string_view image, bool varying, int32_t typmod, bool explicit_);
// bitfromint4, bitfromint8 (typmod -1: bit(1)); bittoint4, bittoint8.
Expected<std::string> from_int(int64_t v, bool int8, int32_t typmod);
Expected<int64_t> to_int(std::string_view image, bool int8);
// bit_send / varbit_send and bit_recv / varbit_recv.
std::string send(std::string_view image);
Expected<std::string> recv(std::string_view bytes, bool varying, int32_t typmod);

// bitcmp (native): the bytes as unsigned, then the length.
int compare(std::string_view a, std::string_view b) noexcept;
// A btree key of bitcmp's order: the bytes (0 escaped as 0 0xFF), 0 0, the length.
void key(std::string_view image, std::string& out);
// bit_and, bit_or, bitxor ('&', '|', '#'): 22026 on strings of other lengths.
Expected<std::string> bitwise(char op, std::string_view a, std::string_view b);
// The value's bit length.
int32_t bit_length(std::string_view image) noexcept;

}
