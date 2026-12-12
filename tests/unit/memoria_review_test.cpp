// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// The adversarial review of the whole of Memoria (docs/memoria-review.md):
// the reproductions of its rounds' findings, M-R1 onwards.

#include <memoria/core/memory/object_pool.hpp>
#include <memoria/core/memory/cpu_owned_ptr.hpp>
#include <memoria/core/memory/malloc.hpp>
#include <memoria/core/strings/u8_string.hpp>
#include <memoria/core/strings/u16_string.hpp>
#include <memoria/core/strings/strings.hpp>
#include <memoria/core/regexp/icu_regexp.hpp>
#include <memoria/core/ssrle/ssrle.hpp>
#include <memoria/core/bignum/uint64_codec.hpp>
#include <memoria/core/tools/uid_64.hpp>
#include <memoria/core/integer/accumulator_common.hpp>
#include <memoria/core/integer/u64_accumulator.hpp>
#include <memoria/core/memory/ptr_cast.hpp>
#include <memoria/core/tools/seeded_hash.hpp>
#include <memoria/core/flat_map/flat_hash_map.hpp>
#include <memoria/core/tools/simple_2q_cache.hpp>
#include <memoria/core/tools/time.hpp>
#include <memoria/core/tools/uuid.hpp>
#include <memoria/core/tools/static_array.hpp>
#include <memoria/core/tools/i64_codec.hpp>
#include <memoria/core/bignum/bigint.hpp>
#include <memoria/core/bignum/int64_codec.hpp>
#include <memoria/core/strings/string_codec.hpp>

#include "expected_checks.hpp"

#include <unicode/utext.h>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace memoria;

namespace {

struct PoolBaseT {
    int tag{0};
    virtual ~PoolBaseT() = default;
};
struct PoolD1: PoolBaseT {};
struct PoolD2: PoolBaseT {};

int live_nodes = 0;

struct OwnedNode {
    int value;
    memory::CpuOwnedPtr<OwnedNode> next;

    explicit OwnedNode(int v): value(v) { ++live_nodes; }
    ~OwnedNode() { --live_nodes; }
};

}

// M-R1: a pooled object that outlives its ObjectPools. Its holder kept the
// pool alive, and the pool was destroyed inside the holder's own destroy():
// the pool's chunks freed, the holder destroyed twice, its chunk freed into
// the freed pool. Seen by ASan or valgrind; under neither the test checks the
// object and its pool die cleanly.
TEST_CASE("M-R1: a pooled object outlives its pools", "[memoria-review]")
{
    pool::SharedPtr<std::vector<int64_t>> p;
    pool::UniquePtr<std::vector<int64_t>> u;
    {
        ObjectPools pools;
        p = allocate_shared<std::vector<int64_t>>(pools, 100, 7);
        u = allocate_unique<std::vector<int64_t>>(pools, 10, 3);
    }
    REQUIRE(p->size() == 100);
    REQUIRE((*u)[9] == 3);
    p.reset();
    u.reset();
    REQUIRE(p.is_null());
}

TEST_CASE("M-R1: a pool's weak pointer assigned a null one", "[memoria-review]")
{
    pool::WeakPtr<int> a, b;
    a = b;
    REQUIRE(a.lock().is_null());

    ObjectPools pools;
    auto s = allocate_shared<int>(pools, 5);
    a = s;
    REQUIRE(*a.lock() == 5);
    a = b;
    REQUIRE(a.lock().is_null());
}

TEST_CASE("M-R1: a failed dynamic cast of a pool pointer is null", "[memoria-review]")
{
    ObjectPools pools;

    SECTION("unique") {
        pool::UniquePtr<PoolBaseT> b = allocate_unique<PoolD1>(pools);
        auto r = memoria_dynamic_pointer_cast<PoolD2>(std::move(b));
        REQUIRE(!r);
        REQUIRE(r.get() == nullptr);
    }

    SECTION("shared") {
        pool::SharedPtr<PoolBaseT> b = allocate_shared<PoolD1>(pools);
        b->tag = 11;
        auto r = memoria_dynamic_pointer_cast<PoolD2>(b);
        REQUIRE(!r);
        REQUIRE(r.is_null());
        // The source is kept, as std::dynamic_pointer_cast keeps it.
        REQUIRE(b);
        REQUIRE(b->tag == 11);

        auto d = memoria_dynamic_pointer_cast<PoolD1>(b);
        REQUIRE(d);
        REQUIRE(d->tag == 11);
    }
}

// M-R1: move assignment from a pointer the old object owns. reset() deleted
// the old object, and the source with it, before the source was taken.
TEST_CASE("M-R1: an owned pointer assigned from its object's member", "[memoria-review]")
{
    live_nodes = 0;
    {
        auto a = memory::make_cpu_owned<OwnedNode>(1);
        a->next = memory::make_cpu_owned<OwnedNode>(2);
        a = std::move(a->next);
        REQUIRE(a);
        REQUIRE(a->value == 2);
        REQUIRE(live_nodes == 1);
    }
    REQUIRE(live_nodes == 0);
}

TEST_CASE("M-R1: a pool pointer assigned from its object's member", "[memoria-review]")
{
    static int live = 0;
    struct Chain {
        int value;
        pool::SharedPtr<Chain> next;
        explicit Chain(int v): value(v) { ++live; }
        ~Chain() { --live; }
    };

    ObjectPools pools;
    auto a = allocate_shared<Chain>(pools, 1);
    a->next = allocate_shared<Chain>(pools, 2);
    a = a->next;
    REQUIRE(a);
    REQUIRE(a->value == 2);
    REQUIRE(live == 1);

    auto b = allocate_shared<Chain>(pools, 3);
    b->next = allocate_shared<Chain>(pools, 4);
    b = std::move(b->next);
    REQUIRE(b);
    REQUIRE(b->value == 4);
    REQUIRE(live == 2);
}

TEST_CASE("M-R1: an allocation of elements whose size overflows", "[memoria-review]")
{
    auto p = allocate_system<uint64_t>((size_t{1} << 61) + 1);
    REQUIRE(p.get() == nullptr);

    auto z = allocate_system_zeroed<uint64_t>((size_t{1} << 61) + 1);
    REQUIRE(z.get() == nullptr);

    auto r = reallocate_system<uint64_t>(nullptr, (size_t{1} << 61) + 1);
    REQUIRE(r.get() == nullptr);
}

// M-R2: core codecs and value utilities.

TEST_CASE("M-R2: string prefixes and suffixes", "[memoria-review]")
{
    CHECK(U8String("hello").starts_with("he"));
    CHECK(U8String("hello").starts_with(U8String("hello")));
    CHECK(U8String("hello").ends_with(U8String("lo")));
    CHECK(U8String("hello").ends_with("lo"));
    CHECK_FALSE(U8String("he").starts_with("hello"));
    CHECK_FALSE(U8String("he").ends_with(U8String("hello")));
    CHECK_FALSE(U8String("he").ends_with("hello"));
    CHECK_FALSE(U8String("hello").starts_with("hx"));

    CHECK(U16String(u"hello").starts_with(U16String(u"he")));
    CHECK(U16String(u"hello").ends_with(U16String(u"lo")));
    CHECK_FALSE(U16String(u"he").ends_with(U16String(u"hello")));

    CHECK(U8String("abcabc").rfind(U8String("bc")) == 4);
    CHECK(U8String("abcabc").rfind("bc") == 4);
    CHECK(U8String("abcabc").rfind('a') == 3);
    CHECK(U16String(u"abcabc").rfind(U16String(u"bc")) == 4);
}

TEST_CASE("M-R2: a regular expression over a text provider longer than its buffer", "[memoria-review]")
{
    std::u16string text(2000, u'a');
    text += u"b";
    auto pattern = tests::require_ok(ICURegexPattern::compile(U16String(u"b")));
    auto m = pattern.matcher(as_cu16_provider(U16String(text)), 64);
    REQUIRE(m.find());
    CHECK(m.start() == 2000);
}

TEST_CASE("M-R2: a code point accessor walks forward and back", "[memoria-review]")
{
    std::u16string text;
    for (int c = 0; c < 40; c++) {
        text += (c % 7 == 3) ? u"\U0001F600" : u"x";
    }
    const int64_t size = static_cast<int64_t>(text.size());

    UText ut = UTEXT_INITIALIZER;
    UErrorCode st = U_ZERO_ERROR;
    utext_open_codepoint_accessor(&ut, as_cu16_provider(U16String(text)), 16, &st);
    REQUIRE(U_SUCCESS(st));

    utext_setNativeIndex(&ut, 0);
    int n = 0;
    while (n < 1000 && utext_next32(&ut) != U_SENTINEL) {
        n++;
    }
    CHECK(n == 40);
    CHECK(utext_getNativeIndex(&ut) == size);

    int back = 0;
    while (back < 1000 && utext_previous32(&ut) != U_SENTINEL) {
        back++;
    }
    CHECK(back == 40);
    CHECK(utext_getNativeIndex(&ut) == 0);
    CHECK(utext_previous32(&ut) == U_SENTINEL);

    char16_t buf[16];
    st = U_ZERO_ERROR;
    // [5, 8) are three x's (3 is a pair at units 3, 4).
    int32_t len = utext_extract(&ut, 5, 8, ptr_cast<UChar>(buf), 3, &st);
    CHECK(len == 3);
    CHECK(st == U_STRING_NOT_TERMINATED_WARNING);

    st = U_ZERO_ERROR;
    buf[3] = u'?';
    len = utext_extract(&ut, 5, 8, ptr_cast<UChar>(buf), 10, &st);
    CHECK(len == 3);
    CHECK(U_SUCCESS(st));
    CHECK(buf[3] == 0);

    utext_close(&ut);
}

TEST_CASE("M-R2: a provider over a UText reads past its first units", "[memoria-review]")
{
    auto p = as_cu16_provider(make_utext(U16String(u"hello world")));
    char16_t buf[4]{};
    CHECK(p->read_to(6, buf, 4) == 4);
    CHECK(std::u16string(buf, 4) == u"worl");
}

TEST_CASE("M-R2: an SSRLE run of 7-bit symbols at the pattern's longest", "[memoria-review]")
{
    using R = SSRLERun<7>;
    using Tr = SSRLERunTraits<7>;

    R a = R::make_run({1, 2, 3, 4}, 1);
    R b = R::make_run({5, 6, 7, 8}, 1);
    if (a.merge(b)) {
        // A merged run is one the code word can hold.
        REQUIRE(a.pattern_length() <= 7);
    }
    else {
        REQUIRE(a.pattern_length() == 4);
    }

    for (size_t len = 1; len <= Tr::max_pattern_length(); len++) {
        R r;
        for (size_t c = 0; c < len; c++) {
            R s = R::make_run({static_cast<uint8_t>(c + 1)}, 1);
            if (c == 0) { r = s; } else { REQUIRE(r.merge(s)); }
        }
        uint16_t units[8]{};
        size_t size = Tr::estimate_size(r);
        Tr::encode_run(r, units, size);
        R d;
        Tr::decode_unit_to(units, d);
        CHECK(d == r);
    }
}

TEST_CASE("M-R2: select in an SSRLE run without the symbol", "[memoria-review]")
{
    auto r = SSRLERun<2>::make_run({0, 1}, 3);
    CHECK(r.select_fw_eq(0, 2) >= r.full_run_length());
}

TEST_CASE("M-R2: the uint64 codec at 8-byte values", "[memoria-review]")
{
    ValueCodec<uint64_t> c;
    for (uint64_t v: {uint64_t{246}, uint64_t{247}, (uint64_t{1} << 56) - 1, uint64_t{1} << 56, ~uint64_t{0}}) {
        uint8_t b[16]{};
        size_t n = c.encode(b, v, 0);
        uint64_t out{};
        CHECK(c.decode(b, out, 0) == n);
        CHECK(out == v);
        CHECK(c.length(b, 0) == n);
        CHECK(c.length(v) == n);
    }
}

TEST_CASE("M-R2: a UID64 from its raw atom", "[memoria-review]")
{
    auto u = UID64::from_raw(0x7f00);
    CHECK(u.atom() == 0x7f00);
    CHECK(u);
}

TEST_CASE("M-R2: numbers with a multiplier, strictly", "[memoria-review]")
{
    CHECK_ERROR(ConvertToLongInt("12Kx"), ErrorCode::PARSE_ERROR);
    CHECK_ERROR(ConvertToLongInt(""), ErrorCode::PARSE_ERROR);
    CHECK_ERROR(ConvertToLongInt("K"), ErrorCode::PARSE_ERROR);
    CHECK_ERROR(ConvertToULongInt("-1"), ErrorCode::PARSE_ERROR);
    CHECK_ERROR(ConvertToLongLong("99999999999999999999"), ErrorCode::PARSE_ERROR);
    CHECK_ERROR(ConvertToLongLong("9000000000000000000K"), ErrorCode::PARSE_ERROR);
    CHECK_ERROR(ConvertToDouble(""), ErrorCode::PARSE_ERROR);
    CHECK(tests::require_ok(ConvertToLongLong("-12K")) == -12 * 1024);
    CHECK(tests::require_ok(ConvertToULongLong("0x10")) == 16);
    CHECK(tests::require_ok(ConvertToLongDouble("0.1")) == 0.1L);
}

TEST_CASE("M-R2: increments of a 64-bit accumulator", "[memoria-review]")
{
    UAcc64T a{5};
    UAcc64T b = ++a;
    CHECK(static_cast<uint64_t>(b) == 6);
    UAcc64T c = a++;
    CHECK(static_cast<uint64_t>(c) == 6);
    CHECK(static_cast<uint64_t>(a) == 7);
    UAcc64T d = --a;
    CHECK(static_cast<uint64_t>(d) == 6);
    UAcc64T e = a--;
    CHECK(static_cast<uint64_t>(e) == 6);
    CHECK(static_cast<uint64_t>(a) == 5);
}


// ---------------------------------------------------------------- M-R15 (docs/memoria-review.md)

TEST_CASE("M-R15: SimpleTwoQueueCache keeps entries used twice bounded", "[memoria-review]")
{
    struct Base {
        uint64_t id_;
        explicit Base(uint64_t id): id_(id) {}
        uint64_t id() const noexcept {return id_;}
    };
    using Cache = SimpleTwoQueueCache<uint64_t, Base>;
    // Before the cache: entries still queued are unlinked when it goes.
    std::vector<std::unique_ptr<Cache::EntryT>> entries;
    Cache cache(4, 1);
    std::size_t evicted = 0;
    for (uint64_t id = 0; id < 100; id++) {
        entries.push_back(std::make_unique<Cache::EntryT>(id));
        Cache::EntryT* e = entries.back().get();
        cache.insert(e);
        cache.attach(e, [&](Cache::EntryT*) { evicted++; });
        // The second use: the entry moves to the Am queue.
        auto got = cache.get(id);
        REQUIRE(got.has_value());
        cache.attach(*got, [&](Cache::EntryT*) { evicted++; });
    }
    CHECK(cache.map_size() <= 6);
    CHECK(evicted >= 94);
}

TEST_CASE("M-R15: FormatTime pads milliseconds to three digits", "[memoria-review]")
{
    CHECK(FormatTime(5) == "0.005");
    CHECK(FormatTime(61005) == "1:01.005");
    CHECK(FormatTime(1250) == "1.250");
}

TEST_CASE("M-R15: find_last_of searches the whole string by default", "[memoria-review]")
{
    CHECK(U8String("abc").find_last_of('c') == 2);
    CHECK(U8String("abc").find_last_of("bc") == 2);
    CHECK(U8String("abc").find_last_not_of('c') == 1);
    CHECK(U8String("abc").find_last_not_of("c") == 1);
    CHECK(U16String(u"abc").find_last_of(u'c') == 2);
    CHECK(U16String(u"abc").find_last_of(u"bc") == 2);
    CHECK(U16String(u"abc").find_last_not_of(u'c') == 1);
    CHECK(U16String(u"abc").find_last_not_of(u"c") == 1);
}

TEST_CASE("M-R15: trim_end of an all-whitespace string empties it", "[memoria-review]")
{
    U8String s("   ");
    s.trim_end();
    CHECK(s.size() == 0);
    U16String w(u"   ");
    w.trim_end();
    CHECK(w.size() == 0);
}

TEST_CASE("M-R15: toString(value, true) prints hex", "[memoria-review]")
{
    CHECK(toString(255, true) == "ff");
    CHECK(toString(uint8_t(255), true) == "ff");
    CHECK(toString(255) == "255");
}

TEST_CASE("M-R15: ConvertToULongInt refuses a negative number after any whitespace", "[memoria-review]")
{
    CHECK(!ConvertToULongInt("\n-1").has_value());
    CHECK(!ConvertToULongInt("\r-1").has_value());
    CHECK(!ConvertToULongInt(" -1").has_value());
    CHECK(tests::require_ok(ConvertToULongInt("42")) == 42ul);
}

TEST_CASE("M-R15: isEmpty of a one-character range", "[memoria-review]")
{
    CHECK_FALSE(isEmpty("a", 0, 1, ""));
    CHECK(isEmpty(" ", 0, 1, " "));
}

TEST_CASE("M-R15: UUID::variant() reads what set_variant() writes", "[memoria-review]")
{
    UUID u{};
    for (uint64_t v = 0; v < 8; v++) {
        u.set_variant(v);
        CHECK(u.variant() == v);
    }
}

TEST_CASE("M-R15: StaticArray::remove() of a full array stays in bounds", "[memoria-review]")
{
    core::StaticArray<std::string, 4> a;
    for (int i = 0; i < 4; i++) {
        a.append(std::string(40, char('a' + i)));
    }
    a.remove(0);
    REQUIRE(a.getSize() == 3);
    CHECK(a[0] == std::string(40, 'b'));
    CHECK(a[2] == std::string(40, 'd'));
}

TEST_CASE("M-R15: EncodeI64 round-trips values of 2^63 and more", "[memoria-review]")
{
    for (uint64_t value: {uint64_t(1) << 63, ~uint64_t(0), uint64_t(1) << 62, uint64_t(64), uint64_t(63), uint64_t(0)}) {
        uint64_t buffer[4]{};
        std::size_t len = EncodeI64(buffer, value, 3);
        CHECK(GetI64ValueLength(value) == len);
        CHECK(GetI64ValueLength(buffer, 3) == len);
        uint64_t decoded = 1;
        CHECK(DecodeI64(buffer, decoded, 3) == len);
        CHECK(decoded == value);
    }
}

TEST_CASE("M-R15: a map keyed by a peer's IDs stays small under colliding keys", "[memoria-review]")
{
    // Keys whose Fibonacci hashes are 0, 1, 2, ...: with an identity hash
    // they all land in slot 0 of every table size, and each probe past
    // log2(slots) doubled the table.
    constexpr uint64_t K = 11400714819323198485ull;
    uint64_t inv = K;
    for (int i = 0; i < 6; i++) {
        inv *= 2 - K * inv;
    }
    REQUIRE(K * inv == 1);

    ska::flat_hash_map<uint64_t, int, SeededHash<uint64_t>> map;
    for (uint64_t i = 0; i < 64; i++) {
        map[i * inv] = int(i);
    }
    CHECK(map.size() == 64);
    CHECK(map.bucket_count() <= 1024);
}


// ---------------------------------------------------------------- M-R17 (docs/memoria-review.md)

// A pool pointer emptied by reset(), a move or a cast kept its raw pointer:
// get() and -> reached the object (back in its pool, or freed) through a
// handle that tested false.
TEST_CASE("M-R17: an emptied pool pointer holds null", "[memoria-review]")
{
    ObjectPools pools;
    auto a = allocate_shared<int>(pools, 5);
    auto b = std::move(a);
    CHECK(a.get() == nullptr);
    pool::SharedPtr<int> c;
    c = std::move(b);
    CHECK(b.get() == nullptr);
    auto d = c;
    d.reset();
    CHECK(d.get() == nullptr);
    auto e = std::move(c).static_cast_to<int>();
    CHECK(c.get() == nullptr);
    CHECK(*e == 5);
    auto f = std::move(e).const_cast_to<const int>();
    CHECK(e.get() == nullptr);
    CHECK(*f == 5);
}

// ------------------------------------------------ M-R20 (docs/memoria-review.md)

TEST_CASE("M-R20: UUID::parse of bad text is an error, not Boost's exception", "[memoria-review]")
{
    auto ok = UUID::parse("cc2cd24f-6518-4977-81d3-dad21d4f45cc");
    REQUIRE(ok);
    CHECK(format_u8("{}", *ok) == "cc2cd24f-6518-4977-81d3-dad21d4f45cc");
    for (const char* bad: {"", "not a uuid", "cc2cd24f-6518-4977-81d3", "{cc2cd24f-6518-4977-81d3-dad21d4f45cc"}) {
        auto r = UUID::parse(bad);
        INFO(bad);
        REQUIRE_FALSE(r);
        CHECK(error_code(r.error()) == ErrorCode::INVALID_ARGUMENT);
    }
}

TEST_CASE("M-R20: ValueCodec<BigInteger> round-trips magnitudes of every length class", "[memoria-review]")
{
    ValueCodec<BigInteger> codec;
    std::vector<BigInteger> values{0, 1, 125, 126, 255, -1, -126, -127, -128};
    for (unsigned bits: {63u, 64u, 65u, 2039u, 2040u, 2047u, 2048u, 2049u, 4000u, 20000u}) {
        BigInteger v = BigInteger(1) << bits;
        values.push_back(v);
        values.push_back(v - 1);
        values.push_back(-v);
    }
    std::vector<uint8_t> buffer(8192);
    for (const auto& v: values) {
        INFO(v.str());
        const size_t len = codec.length(v);
        REQUIRE(len <= buffer.size());
        REQUIRE(codec.encode(buffer.data(), v, 0) == len);
        CHECK(codec.length(buffer.data(), 0, len) == len);
        BigInteger back;
        CHECK(codec.decode(buffer.data(), back, 0, len) == len);
        CHECK(back == v);
        // Cut short: no length, nothing decoded.
        if (len > 1) {
            CHECK(codec.length(buffer.data(), 0, len - 1) == 0);
            CHECK(codec.decode(buffer.data(), back, 0, len - 1) == 0);
        }
    }
}

TEST_CASE("M-R20: the codecs' limited decode() stops at the limit", "[memoria-review]")
{
    uint8_t buffer[64]{};
    ValueCodec<int64_t> i64;
    const size_t n = i64.encode(buffer, int64_t{1} << 40, 0);
    int64_t v = 7;
    CHECK(i64.decode(buffer, v, 0, n - 1) == 0);
    CHECK(v == 7);
    CHECK(i64.decode(buffer, v, 0, n) == n);
    CHECK(v == int64_t{1} << 40);

    ValueCodec<uint64_t> u64;
    const size_t m = u64.encode(buffer, uint64_t{1} << 50, 0);
    uint64_t u = 7;
    CHECK(u64.decode(buffer, u, 0, m - 1) == 0);
    CHECK(u64.decode(buffer, u, 0, m) == m);

    ValueCodec<U8String> str;
    const size_t k = str.encode(buffer, U8String("a string of 25 characters"), 0);
    U8String s;
    CHECK(str.length(buffer, 0, k - 1) == 0);
    CHECK(str.decode(buffer, s, 0, k - 1) == 0);
    CHECK(str.decode(buffer, s, 0, k) == k);
    CHECK(s == "a string of 25 characters");
}

TEST_CASE("M-R20: string conversions keep embedded NULs and replace ill-formed input", "[memoria-review]")
{
    const std::string with_nul("ab\0cd", 5);
    U8String u8(with_nul);
    U16String u16 = u8.to_u16();
    CHECK(u16.size() == 5);
    CHECK(U8String(u16).to_std_string() == with_nul);
    CHECK(U32String(u16).size() == 5);
    CHECK(UWString(u16).size() == 5);
    CHECK(U16String(U32String(u16)).size() == 5);
    CHECK(U16String(with_nul.data(), with_nul.size()).size() == 5);

    // An ill-formed UTF-8 sequence and a lone surrogate read as U+FFFD.
    const std::string bad("a\xff\xfe" "b");
    U16String r = U8String(bad).to_u16();
    CHECK(r.size() == 4);
    CHECK(U8String(r).to_std_string() == std::string("a\xef\xbf\xbd\xef\xbf\xbd" "b"));
    const char16_t lone[] = {u'x', char16_t(0xD800), u'y'};
    CHECK(U8String(U16String(lone, 3)).to_std_string() == std::string("x\xef\xbf\xbd" "y"));
}
