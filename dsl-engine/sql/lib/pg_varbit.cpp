// bit and bit varying (docs/sql-pgboss-design.md, PB3): PostgreSQL 19.0's
// src/backend/utils/adt/varbit.c compiled as C++ in this translation unit with
// the port's stand-ins for the server (lib/pg_port, pg_port_rt.cpp), as pg_trgm's
// is. The source is PostgreSQL's but for its typmods' and planner support's
// functions, the engine's (marked MEMORIA in it). Its license:
// lib/pg_port/COPYRIGHT. Order, output and keys are the engine's (native: no
// call into the sources on a comparison).

// The engine's headers first: the port's macros (Max, Assert, ERROR) after them.
#include "pg_varbit.hpp"
#include "pg_port.hpp"

#include <cstring>

#define MEMORIA_PORT 1
#include "postgres.h"
#include "mb/pg_wchar.h"   // (the server's headers bring it to varbit.c)
#include "adt/varbit.c"

namespace memoria::sql::varbit {

namespace {

namespace pp = pg_port;

Unexpected error_of(const pp::Report& r)
{
    return sql_error_detail_hint(r.sqlstate, r.message, r.detail, r.hint);
}

// A value's bytes as a VarBit (in a call's arena) and back.
varlena* varlena_of(std::string_view image)
{
    auto* p = static_cast<varlena*>(palloc(image.size() + VARHDRSZ));
    SET_VARSIZE(p, image.size() + VARHDRSZ);
    std::memcpy(VARDATA(p), image.data(), image.size());
    return p;
}

std::string image_of(const void* v)
{
    const auto* p = static_cast<const varlena*>(v);
    return std::string(VARDATA_ANY(p), size_t(VARSIZE_ANY_EXHDR(p)));
}

Datum fcall(PGFunction f, std::initializer_list<Datum> args, bool& isnull)
{
    FunctionCallInfoBaseData fc{};
    fc.nargs = short(args.size());
    int i = 0;
    for (Datum a: args) fc.args[i++].value = a;
    const Datum r = f(&fc);
    isnull = fc.isnull;
    return r;
}

// f in the sources' world; its error (ereport ERROR) returned.
template <typename F>
Expected<void> run(F&& f)
{
    const pp::Env env;
    pp::Call call(env);
    if (!call.run(std::forward<F>(f))) return error_of(call.error());
    return {};
}

const uint8_t* bits_of(std::string_view image) noexcept
{
    return reinterpret_cast<const uint8_t*>(image.data()) + sizeof(int32_t);
}

}

int32_t bit_length(std::string_view image) noexcept
{
    int32_t n = 0;
    if (image.size() >= sizeof(n)) std::memcpy(&n, image.data(), sizeof(n));
    return n;
}

std::string output(std::string_view image)
{
    // bit_out (varbit_out): a digit a bit.
    const int32_t n = bit_length(image);
    const uint8_t* b = bits_of(image);
    std::string r(size_t(n), '0');
    for (int32_t i = 0; i < n; i++) {
        if ((b[i >> 3] >> (7 - (i & 7))) & 1) r[size_t(i)] = '1';
    }
    return r;
}

int compare(std::string_view a, std::string_view b) noexcept
{
    // bit_cmp: the common bytes, then the bit length.
    const size_t la = a.size() - sizeof(int32_t), lb = b.size() - sizeof(int32_t);
    const int c = std::memcmp(bits_of(a), bits_of(b), std::min(la, lb));
    if (c) return c < 0 ? -1 : 1;
    const int32_t na = bit_length(a), nb = bit_length(b);
    return na < nb ? -1 : na > nb ? 1 : 0;
}

void key(std::string_view image, std::string& out)
{
    // bit_cmp's order: a prefix of bytes first (0 escaped, then 0 0); equal
    // bytes by the length.
    const uint8_t* b = bits_of(image);
    const size_t n = image.size() - sizeof(int32_t);
    for (size_t i = 0; i < n; i++) {
        out.push_back(char(b[i]));
        if (b[i] == 0) out.push_back(char(0xFF));
    }
    out.push_back(0);
    out.push_back(0);
    const uint32_t len = uint32_t(bit_length(image));
    for (int i = 3; i >= 0; i--) out.push_back(char(uint8_t(len >> (8 * i))));
}

Expected<std::string> input(std::string_view text, bool varying, int32_t typmod)
{
    std::string out;
    LOGOS_TRY_VOID(run([&] {
        bool isnull = false;
        const Datum s = CStringGetDatum(pnstrdup(text.data(), text.size()));
        const Datum r = fcall(varying ? varbit_in : bit_in, {s, ObjectIdGetDatum(InvalidOid), Int32GetDatum(typmod)}, isnull);
        out = image_of(DatumGetPointer(r));
    }));
    return out;
}

Expected<std::string> coerce(std::string_view image, bool varying, int32_t typmod, bool explicit_)
{
    if (typmod < 0) return std::string(image);
    std::string out;
    LOGOS_TRY_VOID(run([&] {
        bool isnull = false;
        const Datum r = fcall(varying ? ::varbit : ::bit, {PointerGetDatum(varlena_of(image)), Int32GetDatum(typmod), BoolGetDatum(explicit_)},
                              isnull);
        out = image_of(DatumGetPointer(r));
    }));
    return out;
}

Expected<std::string> bitwise(char op, std::string_view a, std::string_view b)
{
    std::string out;
    LOGOS_TRY_VOID(run([&] {
        bool isnull = false;
        const Datum r = fcall(op == '&' ? bit_and : op == '|' ? bit_or : bitxor,
                              {PointerGetDatum(varlena_of(a)), PointerGetDatum(varlena_of(b))}, isnull);
        out = image_of(DatumGetPointer(r));
    }));
    return out;
}

Expected<std::string> from_int(int64_t v, bool int8, int32_t typmod)
{
    std::string out;
    LOGOS_TRY_VOID(run([&] {
        bool isnull = false;
        const Datum r = int8 ? fcall(bitfromint8, {Int64GetDatum(v), Int32GetDatum(typmod)}, isnull)
                             : fcall(bitfromint4, {Int32GetDatum(int32(v)), Int32GetDatum(typmod)}, isnull);
        out = image_of(DatumGetPointer(r));
    }));
    return out;
}

Expected<int64_t> to_int(std::string_view image, bool int8)
{
    int64_t out = 0;
    LOGOS_TRY_VOID(run([&] {
        bool isnull = false;
        const Datum r = fcall(int8 ? bittoint8 : bittoint4, {PointerGetDatum(varlena_of(image))}, isnull);
        out = int8 ? DatumGetInt64(r) : int64_t(DatumGetInt32(r));
    }));
    return out;
}

std::string send(std::string_view image)
{
    // bit_send: the length (int32, network order), then the bytes.
    std::string out;
    const uint32_t n = uint32_t(bit_length(image));
    for (int i = 3; i >= 0; i--) out.push_back(char(uint8_t(n >> (8 * i))));
    out.append(image.substr(sizeof(int32_t)));
    return out;
}

Expected<std::string> recv(std::string_view bytes, bool varying, int32_t typmod)
{
    std::string out;
    LOGOS_TRY_VOID(run([&] {
        auto* buf = static_cast<StringInfo>(palloc0(sizeof(StringInfoData)));
        // Binary: not pnstrdup (it stops at a 0 byte, the length's first).
        buf->data = static_cast<char*>(palloc(bytes.size() + 1));
        std::memcpy(buf->data, bytes.data(), bytes.size());
        buf->data[bytes.size()] = 0;
        buf->len = int(bytes.size());
        buf->maxlen = buf->len + 1;
        bool isnull = false;
        const Datum r = fcall(varying ? varbit_recv : bit_recv, {PointerGetDatum(buf), ObjectIdGetDatum(InvalidOid), Int32GetDatum(typmod)}, isnull);
        out = image_of(DatumGetPointer(r));
    }));
    return out;
}

SqlType result_type(Op op) noexcept
{
    switch (op) {
        case Op::cat: return SqlType{TypeId::varbit};
        case Op::bit_count: return SqlType{TypeId::int8};
        case Op::length: case Op::octet_length: case Op::position: case Op::get_bit: case Op::cmp: return SqlType{TypeId::int4};
        default: return SqlType{TypeId::bit};
    }
}

Expected<Value> call(Op op, std::span<const Value> args, Ctx& ctx)
{
    const SqlType rt = result_type(op);
    Value out;
    LOGOS_TRY_VOID(run([&] {
        // The arguments: bit strings as VarBits, the rest int4.
        Datum d[4]{};
        for (size_t i = 0; i < args.size() && i < 4; i++) {
            const TypeId t = args[i].type;
            d[i] = (t == TypeId::bit || t == TypeId::varbit) ? PointerGetDatum(varlena_of(args[i].s)) : Int32GetDatum(int32(args[i].i));
        }
        PGFunction f = nullptr;
        switch (op) {
            case Op::cat: f = bitcat; break;
            case Op::substr: f = bitsubstr; break;
            case Op::substr_no_len: f = bitsubstr_no_len; break;
            case Op::overlay: f = bitoverlay; break;
            case Op::overlay_no_len: f = bitoverlay_no_len; break;
            case Op::bit_count: f = bit_bit_count; break;
            case Op::length: f = bitlength; break;
            case Op::octet_length: f = bitoctetlength; break;
            case Op::and_: f = bit_and; break;
            case Op::or_: f = bit_or; break;
            case Op::xor_: f = bitxor; break;
            case Op::not_: f = bitnot; break;
            case Op::shl: f = bitshiftleft; break;
            case Op::shr: f = bitshiftright; break;
            case Op::position: f = bitposition; break;
            case Op::set_bit: f = bitsetbit; break;
            case Op::get_bit: f = bitgetbit; break;
            case Op::cmp: f = bitcmp; break;
        }
        bool isnull = false;
        FunctionCallInfoBaseData fc{};
        fc.nargs = short(args.size());
        for (size_t i = 0; i < args.size() && i < 4; i++) fc.args[i].value = d[i];
        const Datum r = f(&fc);
        isnull = fc.isnull;
        switch (rt.id) {
            case TypeId::int8: out = Value::of_int(TypeId::int8, DatumGetInt64(r)); break;
            case TypeId::int4: out = Value::of_int(TypeId::int4, DatumGetInt32(r)); break;
            default: out = Value::of_text(rt.id, ctx.pool.keep(image_of(DatumGetPointer(r)))); break;
        }
    }));
    return out;
}

}
