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

// PostgreSQL's wire protocol and SCRAM-SHA-256 (docs/msql-design.md, M-b) on
// bytes captured between psql 19 and PostgreSQL 19 (data/pgwire: *.c2s the
// client's, *.s2c the server's; a proxy wrote them): every message decodes,
// and encoding what was decoded gives the same bytes. SCRAM's sides, given the
// captured nonces, compute the captured messages.

#include <memoria/pgwire/messages.hpp>
#include <memoria/pgwire/scram.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fstream>
#include <sstream>

using namespace memoria::pgwire;

namespace {

std::string data(const std::string& name)
{
    std::ifstream f(std::string(MEMORIA_UNIT_DATA_DIR) + "/pgwire/" + name, std::ios::binary);
    REQUIRE(f);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

// The server's messages decoded and encoded again.
std::string reencode_backend(const std::string& bytes, std::vector<char>* types = nullptr)
{
    FrameBuffer fb;
    fb.feed(bytes);
    std::string out;
    while (auto f = fb.next()) {
        if (types) types->push_back(f->type);
        switch (f->type) {
            case 'R': {
                auto a = decode_auth(f->body);
                REQUIRE(a);
                switch (a->kind) {
                    case Auth::ok: auth_ok(out); break;
                    case Auth::sasl: auth_sasl(out, a->mechanisms); break;
                    case Auth::sasl_continue: auth_sasl_continue(out, a->data); break;
                    case Auth::sasl_final: auth_sasl_final(out, a->data); break;
                    default: FAIL("an unexpected authentication request");
                }
                break;
            }
            case 'S': {
                auto p = decode_parameter_status(f->body);
                REQUIRE(p);
                parameter_status(out, p->first, p->second);
                break;
            }
            case 'K': {
                Reader r(f->body);
                const auto pid = r.i32();
                const auto key = r.i32();
                REQUIRE(r.done());
                backend_key_data(out, pid, key);
                break;
            }
            case 'Z':
                REQUIRE(f->body.size() == 1);
                ready_for_query(out, f->body[0]);
                break;
            case 'T': {
                auto fs = decode_row_description(f->body);
                REQUIRE(fs);
                row_description(out, *fs);
                break;
            }
            case 'D': {
                auto vs = decode_data_row(f->body);
                REQUIRE(vs);
                data_row(out, *vs);
                break;
            }
            case 'C': {
                auto t = decode_command_complete(f->body);
                REQUIRE(t);
                command_complete(out, *t);
                break;
            }
            case 'E': {
                auto n = decode_notice(f->body);
                REQUIRE(n);
                error_response(out, *n);
                break;
            }
            case '1': REQUIRE(f->body.empty()); parse_complete(out); break;
            case '2': REQUIRE(f->body.empty()); bind_complete(out); break;
            default: FAIL(std::string("an unexpected message ") + f->type);
        }
    }
    REQUIRE(fb.error().empty());
    REQUIRE(fb.buffered() == 0);
    return out;
}

// The client's messages, the untyped startup first.
std::string reencode_frontend(const std::string& bytes, bool sasl = false)
{
    FrameBuffer fb;
    fb.feed(bytes);
    std::string out;
    auto s = fb.next_untyped();
    REQUIRE(s);
    auto st = decode_startup(s->body);
    REQUIRE(st);
    REQUIRE(st->code == ProtocolV3);
    startup(out, st->params);
    bool first_p = true;
    while (auto f = fb.next()) {
        switch (f->type) {
            case 'Q': {
                Reader r(f->body);
                auto q = r.str();
                REQUIRE(r.done());
                query(out, q);
                break;
            }
            case 'P':
                if (auto p = decode_parse(f->body)) parse(out, *p);
                else FAIL("Parse");
                break;
            case 'B':
                if (auto b = decode_bind(f->body)) bind(out, *b);
                else FAIL("Bind");
                break;
            case 'D':
                if (auto d = decode_describe(f->body)) describe(out, d->kind, d->name);
                else FAIL("Describe");
                break;
            case 'E':
                if (auto e = decode_execute(f->body)) execute(out, e->portal, e->max_rows);
                else FAIL("Execute");
                break;
            case 'S': REQUIRE(f->body.empty()); sync(out); break;
            case 'X': REQUIRE(f->body.empty()); terminate(out); break;
            case 'p': {
                REQUIRE(sasl);
                Reader r(f->body);
                if (first_p) {
                    auto mech = r.str();
                    const auto len = r.i32();
                    auto d = r.bytes(size_t(len));
                    REQUIRE(r.done());
                    sasl_initial_response(out, mech, d);
                    first_p = false;
                }
                else {
                    sasl_response(out, f->body);
                }
                break;
            }
            default: FAIL(std::string("an unexpected message ") + f->type);
        }
    }
    REQUIRE(fb.error().empty());
    REQUIRE(fb.buffered() == 0);
    return out;
}

}

TEST_CASE("pgwire: a simple query's exchange encodes as PostgreSQL's", "[pgwire]")
{
    const auto c2s = data("trust.c2s");
    const auto s2c = data("trust.s2c");
    CHECK(reencode_frontend(c2s) == c2s);
    std::vector<char> types;
    CHECK(reencode_backend(s2c, &types) == s2c);
    CHECK(std::string(types.begin(), types.end()) == "RSSSSSSSSSSSSSSSKZTDCZEZ");

    FrameBuffer fb;
    fb.feed(c2s);
    auto st = decode_startup(fb.next_untyped()->body);
    CHECK(st->param("user") == "postgres");
    CHECK(st->param("database") == "postgres");
    CHECK(st->param("application_name") == "cap");
    CHECK(st->param("nope").empty());
}

TEST_CASE("pgwire: rows, NULLs and an error decode", "[pgwire]")
{
    FrameBuffer fb;
    fb.feed(data("trust.s2c"));
    std::vector<Field> fields;
    std::vector<std::optional<std::string>> row;
    std::optional<Notice> err;
    while (auto f = fb.next()) {
        if (f->type == 'T') fields = *decode_row_description(f->body);
        if (f->type == 'D') row = *decode_data_row(f->body);
        if (f->type == 'E') err = decode_notice(f->body);
    }
    REQUIRE(fields.size() == 3);
    CHECK(fields[0].name == "a");
    CHECK(fields[0].type_oid == 23);
    CHECK(fields[0].type_len == 4);
    CHECK(fields[1].type_oid == 25);
    CHECK(fields[1].type_len == -1);
    CHECK(fields[2].type_mod == -1);
    REQUIRE(row.size() == 3);
    CHECK(row[0] == "1");
    CHECK(row[1] == "x");
    CHECK(!row[2]);
    REQUIRE(err);
    CHECK(err->get('S') == "ERROR");
    CHECK(err->get('C') == "42601");
    CHECK(err->get('M') == "syntax error at or near \"SELEC\"");
    CHECK(err->get('P') == "1");

    // As msqld builds one: PostgreSQL's first fields in its order.
    std::string out;
    error_response(out, error_fields("ERROR", "42601", "m", "d", "h"));
    CHECK(out == std::string("E\0\0\0#SERROR\0VERROR\0C42601\0Mm\0Dd\0Hh\0\0", 36));
}

TEST_CASE("pgwire: the extended protocol's exchange encodes as PostgreSQL's", "[pgwire]")
{
    const auto c2s = data("extended.c2s");
    const auto s2c = data("extended.s2c");
    CHECK(reencode_frontend(c2s) == c2s);
    CHECK(reencode_backend(s2c) == s2c);

    FrameBuffer fb;
    fb.feed(c2s);
    fb.next_untyped();
    std::vector<Bind> binds;
    std::vector<Parse> parses;
    while (auto f = fb.next()) {
        if (f->type == 'P') parses.push_back(*decode_parse(f->body));
        if (f->type == 'B') binds.push_back(*decode_bind(f->body));
    }
    REQUIRE(parses.size() == 2);
    CHECK(parses[0].name.empty());
    CHECK(parses[1].name == "s1");
    CHECK(parses[0].query == "SELECT $1::int AS n, $2::text AS t ");
    REQUIRE(binds.size() == 2);
    CHECK(binds[0].params.size() == 2);
    CHECK(binds[0].params[0] == "7");
    CHECK(binds[0].params[1] == "seven");
    CHECK(binds[0].result_formats == std::vector<int16_t>{0});
    CHECK(binds[1].statement == "s1");
}

TEST_CASE("pgwire: messages arrive in pieces", "[pgwire]")
{
    const auto s2c = data("extended.s2c");
    FrameBuffer whole, bytewise;
    whole.feed(s2c);
    std::vector<std::pair<char, std::string>> a, b;
    while (auto f = whole.next()) a.emplace_back(f->type, std::string(f->body));
    for (char c: s2c) {
        bytewise.feed(std::string_view(&c, 1));
        while (auto f = bytewise.next()) b.emplace_back(f->type, std::string(f->body));
    }
    CHECK(a == b);
    CHECK(a.size() > 10);
}

TEST_CASE("pgwire: malformed messages are refused", "[pgwire]")
{
    FrameBuffer fb;
    fb.feed(std::string("Q\0\0\0\x02", 5));   // a length below its own four bytes
    CHECK(!fb.next());
    CHECK(!fb.error().empty());

    FrameBuffer big;
    big.feed(std::string("Q\x7f\0\0\0", 5));
    CHECK(!big.next());
    CHECK(!big.error().empty());

    // X-R6: PostgreSQL's per-type limits. A Sync, Describe, Terminate, ... of
    // more than 10000 bytes and anything of 1 GiB are refused before their
    // body; a query of 10001 bytes waits for its body.
    for (char t: std::string("SHDCEXcf")) {
        FrameBuffer small;
        small.feed(std::string(1, t) + std::string("\0\0\x27\x11", 4));   // 10001
        CHECK(!small.next(MaxMessage, {}, true));
        CHECK(!small.error().empty());
        FrameBuffer backend;   // a backend's DataRow ('D'), CommandComplete, ... of any size
        backend.feed(std::string(1, t) + std::string("\0\0\x27\x11", 4));
        CHECK(!backend.next());
        CHECK(backend.error().empty());
        FrameBuffer ok;
        ok.feed(std::string(1, t) + std::string("\0\0\x27\x10", 4));      // 10000
        CHECK(!ok.next(MaxMessage, {}, true));
        CHECK(ok.error().empty());
    }
    for (char t: std::string("QPBFd")) {
        FrameBuffer large;
        large.feed(std::string(1, t) + std::string("\0\0\x27\x11", 4));
        CHECK(!large.next(MaxMessage, {}, true));
        CHECK(large.error().empty());
        FrameBuffer gib;
        gib.feed(std::string(1, t) + std::string("\x40\0\0\0", 4));
        CHECK(!gib.next());
        CHECK(!gib.error().empty());
    }
    FrameBuffer negative;
    negative.feed(std::string("Q\xff\xff\xff\xff", 5));
    CHECK(!negative.next());
    CHECK(negative.error() == "a message's length out of bounds: -1");

    CHECK(!decode_parse(std::string("s1\0SELECT 1", 11)));          // no zero after the query
    CHECK(!decode_bind(std::string("\0\0\0\0\0\x01\0\0\0\x09x\0\0", 14)));   // a value past the end
    CHECK(!decode_describe(std::string("X\0", 2)));
    CHECK(!decode_execute(std::string("\0\0\0", 3)));
    CHECK(!decode_startup(std::string("\0\x03\0\0user\0alice", 14)));
    CHECK(!decode_data_row(std::string("\0\x01\xff\xff\xff\xfe", 6)));       // a length of -2

    auto cancel = decode_startup(std::string("\x04\xd2\x16\x2e\0\0\0\x05\0\0\0\x07", 12));
    REQUIRE(cancel);
    CHECK(cancel->code == CancelRequestCode);
    CHECK(cancel->pid == 5);
    CHECK(cancel->key == 7);
}

TEST_CASE("pgwire: base64 as RFC 4648's", "[pgwire]")
{
    for (std::string s: {"", "f", "fo", "foo", "foob", "fooba", "foobar"}) {
        CHECK(base64_decode(base64_encode(s)) == s);
    }
    CHECK(base64_encode("foobar") == "Zm9vYmFy");
    CHECK(base64_encode("fooba") == "Zm9vYmE=");
    CHECK(base64_encode("foob") == "Zm9vYg==");
    CHECK(!base64_decode("Zm9"));
    CHECK(!base64_decode("Zm=v"));
    CHECK(!base64_decode("Zm9*"));
}

namespace {

// The SCRAM exchange's messages: the client's two, the server's two.
struct ScramCapture {
    std::string client_first, client_final, server_first, server_final;
};

ScramCapture scram_capture()
{
    ScramCapture c;
    FrameBuffer fb;
    fb.feed(data("scram.c2s"));
    fb.next_untyped();
    int p = 0;
    while (auto f = fb.next()) {
        if (f->type != 'p') continue;
        Reader r(f->body);
        if (p++ == 0) {
            r.str();
            const auto len = r.i32();
            c.client_first = r.bytes(size_t(len));
        }
        else {
            c.client_final = f->body;
        }
    }
    FrameBuffer sb;
    sb.feed(data("scram.s2c"));
    while (auto f = sb.next()) {
        if (f->type != 'R') continue;
        auto a = decode_auth(f->body);
        if (a->kind == Auth::sasl) CHECK(a->mechanisms == std::vector<std::string>{"SCRAM-SHA-256"});
        if (a->kind == Auth::sasl_continue) c.server_first = a->data;
        if (a->kind == Auth::sasl_final) c.server_final = a->data;
    }
    return c;
}

// alice's pg_authid.rolpassword in the cluster the bytes came from (password "pencil").
constexpr const char* AliceVerifier =
    "SCRAM-SHA-256$4096:2Tb3JjkcoupCeq4Nb9/1Vg==$hgCKWH3oh7/gksNvIV0Ku0NH1EMhAGBlGI7dS13HgNI=:"
    "6D2nEVuaacSSyasXMiFi383DjgYBjt+kxhJgqMv5K+U=";

}

TEST_CASE("pgwire: SCRAM's verifier is PostgreSQL's", "[pgwire]")
{
    auto v = ScramVerifier::parse(AliceVerifier);
    REQUIRE(v);
    CHECK(v->iterations == 4096);
    CHECK(v->text() == AliceVerifier);
    CHECK(scram_verifier("pencil", 4096, v->salt).text() == AliceVerifier);
    CHECK(scram_verifier("pencil").text() != scram_verifier("pencil").text());   // a random salt each
    CHECK(!ScramVerifier::parse("md5abc"));
    CHECK(!ScramVerifier::parse("SCRAM-SHA-256$4096:2Tb3$x:y"));
}

TEST_CASE("pgwire: SCRAM's server answers as PostgreSQL did", "[pgwire]")
{
    const auto c = scram_capture();
    const auto client_nonce = c.client_first.substr(c.client_first.find("r=") + 2);
    REQUIRE(c.server_first.starts_with("r=" + client_nonce));
    const auto server_nonce = c.server_first.substr(2 + client_nonce.size(), c.server_first.find(',') - 2 - client_nonce.size());

    ScramServer s(*ScramVerifier::parse(AliceVerifier), server_nonce);
    CHECK(s.first(c.client_first) == c.server_first);
    CHECK(s.final(c.client_final) == c.server_final);

    // A wrong password: the proof fails.
    ScramServer s2(*ScramVerifier::parse(AliceVerifier), server_nonce);
    ScramClient wrong("pen", client_nonce);
    wrong.first();
    REQUIRE(s2.first(c.client_first));
    auto final_msg = wrong.final(c.server_first);
    REQUIRE(final_msg);
    CHECK(!s2.final(*final_msg));

    // Another nonce in the final message: refused.
    ScramServer s3(*ScramVerifier::parse(AliceVerifier), server_nonce);
    REQUIRE(s3.first(c.client_first));
    auto tampered = c.client_final;
    tampered[12] = tampered[12] == 'A' ? 'B' : 'A';
    CHECK(!s3.final(tampered));
    CHECK(!ScramServer(*ScramVerifier::parse(AliceVerifier)).first("p=tls-server-end-point,,n=,r=x"));
}

TEST_CASE("pgwire: SCRAM's client speaks as psql did", "[pgwire]")
{
    const auto c = scram_capture();
    ScramClient client("pencil", c.client_first.substr(c.client_first.find("r=") + 2));
    CHECK(client.first() == c.client_first);
    CHECK(client.final(c.server_first) == c.client_final);
    CHECK(client.verify(c.server_final));
    CHECK(!client.verify("v=AAAA"));

    // A server's nonce that does not extend the client's: refused.
    ScramClient other("pencil", "abc");
    other.first();
    CHECK(!other.final(c.server_first));
}

TEST_CASE("pgwire: SCRAM's client refuses an iteration count above its limit", "[pgwire]")
{
    // M-R20 (M-R18's open item): the server's count was run as given.
    ScramClient c("pencil", "abc");
    c.first();
    const std::string salt = base64_encode("salt");
    CHECK(c.final("r=abcdef,s=" + salt + ",i=" + std::to_string(ScramClient::MAX_ITERATIONS + 1)) == std::nullopt);
    CHECK(c.final("r=abcdef,s=" + salt + ",i=2147483647") == std::nullopt);
    CHECK(c.final("r=abcdef,s=" + salt + ",i=4096"));
}

TEST_CASE("pgwire: SCRAM's two sides agree", "[pgwire]")
{
    ScramServer s(scram_verifier("correct horse", 4096));
    ScramClient c("correct horse");
    auto sf = s.first(c.first());
    REQUIRE(sf);
    auto cf = c.final(*sf);
    REQUIRE(cf);
    auto fin = s.final(*cf);
    REQUIRE(fin);
    CHECK(c.verify(*fin));
}
