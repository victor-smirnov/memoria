// bit and bit varying (docs/sql-pgboss-design.md, PB3): PostgreSQL 19.0's
// varbit.c ported (pg_varbit.cpp), on the engine's values. A value's bytes
// (Value::s) are PostgreSQL's VarBit without its varlena header: the bit
// length (int32, native order), then the bits, the last byte's unused bits 0.
#pragma once

#include "engine.hpp"
#include "varbit_types.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace memoria::sql::varbit {

// The functions of Fn::bit_fn (its first argument the Op): varbit.c's.
enum class Op: uint8_t {
    cat,              // bitcat: varbit || varbit -> varbit
    substr,           // bitsubstr(b, from, for) -> bit
    substr_no_len,    // bitsubstr_no_len(b, from) -> bit
    overlay,          // bitoverlay(b, placing, from, for) -> bit
    overlay_no_len,   // bitoverlay_no_len(b, placing, from) -> bit
    bit_count,        // bit_bit_count -> int8
    length,           // bitlength -> int4
    octet_length,     // bitoctetlength -> int4
    and_,             // bit_and -> bit
    or_,              // bit_or -> bit
    xor_,             // bitxor -> bit
    not_,             // bitnot -> bit
    cmp,              // bitcmp -> int4 (memcmp's value)
    shl,              // bitshiftleft(b, int4) -> bit
    shr,              // bitshiftright(b, int4) -> bit
    position,         // bitposition(b, sub) -> int4
    set_bit,          // bitsetbit(b, n, v) -> bit
    get_bit,          // bitgetbit(b, n) -> int4
};
// Its result's type.
SqlType result_type(Op op) noexcept;
// Fn::bit_fn: the function of its arguments (none NULL).
Expected<Value> call(Op op, std::span<const Value> args, Ctx& ctx);

}
