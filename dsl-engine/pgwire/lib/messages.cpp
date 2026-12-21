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

#include <format>
#include <memoria/pgwire/messages.hpp>

namespace memoria::pgwire {

// ---- Writer, Reader

Writer& Writer::begin(char type)
{
    out_.push_back(type);
    at_ = out_.size();
    out_.append(4, '\0');
    return *this;
}

Writer& Writer::begin_untyped()
{
    at_ = out_.size();
    out_.append(4, '\0');
    return *this;
}

Writer& Writer::i8(uint8_t v)
{
    out_.push_back(char(v));
    return *this;
}

Writer& Writer::i16(int16_t v)
{
    out_.push_back(char(uint16_t(v) >> 8));
    out_.push_back(char(uint16_t(v) & 0xFF));
    return *this;
}

Writer& Writer::i32(int32_t v)
{
    const auto u = uint32_t(v);
    for (int s = 24; s >= 0; s -= 8) out_.push_back(char((u >> s) & 0xFF));
    return *this;
}

Writer& Writer::str(std::string_view s)
{
    out_.append(s);
    out_.push_back('\0');
    return *this;
}

Writer& Writer::bytes(std::string_view b)
{
    out_.append(b);
    return *this;
}

void Writer::end()
{
    const auto len = uint32_t(out_.size() - at_);
    for (int i = 0; i < 4; i++) out_[at_ + size_t(i)] = char((len >> (24 - 8 * i)) & 0xFF);
}

uint8_t Reader::i8()
{
    if (!ok_ || left() < 1) {
        ok_ = false;
        return 0;
    }
    return uint8_t(b_[at_++]);
}

int16_t Reader::i16()
{
    if (!ok_ || left() < 2) {
        ok_ = false;
        return 0;
    }
    const auto v = uint16_t(uint8_t(b_[at_]) << 8 | uint8_t(b_[at_ + 1]));
    at_ += 2;
    return int16_t(v);
}

int32_t Reader::i32()
{
    if (!ok_ || left() < 4) {
        ok_ = false;
        return 0;
    }
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v = v << 8 | uint8_t(b_[at_ + size_t(i)]);
    at_ += 4;
    return int32_t(v);
}

std::string_view Reader::str()
{
    if (!ok_) return {};
    const auto z = b_.find('\0', at_);
    if (z == std::string_view::npos) {
        ok_ = false;
        return {};
    }
    auto s = b_.substr(at_, z - at_);
    at_ = z + 1;
    return s;
}

std::string_view Reader::bytes(size_t n)
{
    if (!ok_ || left() < n) {
        ok_ = false;
        return {};
    }
    auto s = b_.substr(at_, n);
    at_ += n;
    return s;
}

// ---- FrameBuffer

void FrameBuffer::feed(std::string_view bytes)
{
    if (at_ == buf_.size()) {
        at_ = 0;
        if (buf_.capacity() > (size_t(1) << 20)) std::string().swap(buf_);
        else buf_.clear();
    }
    buf_.append(bytes);
}

void FrameBuffer::compact()
{
    if (at_ > 65536 && at_ * 2 > buf_.size()) {
        buf_.erase(0, at_);
        at_ = 0;
    }
}

std::optional<Frame> FrameBuffer::next(size_t max_len, std::string_view types, bool frontend)
{
    if (!error_.empty() || buffered() < 1) return std::nullopt;
    // A type not expected now: refused before its body is read (Q-R9: an
    // unknown type's 1 GB body was buffered whole).
    if (!types.empty() && types.find(buf_[at_]) == std::string_view::npos) {
        error_ = std::format("an unexpected message type '{}'", buf_[at_] >= 32 && buf_[at_] < 127 ? buf_[at_] : '?');
        return std::nullopt;
    }
    if (buffered() < 5) return std::nullopt;
    Reader r(std::string_view(buf_).substr(at_ + 1, 4));
    const auto len = uint32_t(r.i32());
    if (frontend && !is_large_message(buf_[at_])) max_len = std::min(max_len, MaxSmallMessage);
    if (len < 4 || len > max_len) {
        error_ = "a message's length out of bounds: " + std::to_string(int32_t(len));
        return std::nullopt;
    }
    if (buffered() < 1 + size_t(len)) return std::nullopt;
    compact();
    Frame f{buf_[at_], std::string_view(buf_).substr(at_ + 5, len - 4)};
    at_ += 1 + len;
    return f;
}

std::optional<Frame> FrameBuffer::next_untyped()
{
    if (!error_.empty() || buffered() < 4) return std::nullopt;
    Reader r(std::string_view(buf_).substr(at_, 4));
    const auto len = uint32_t(r.i32());
    if (len < 8 || len > 10000) {
        error_ = "a startup message's length out of bounds: " + std::to_string(int32_t(len));
        return std::nullopt;
    }
    if (buffered() < len) return std::nullopt;
    Frame f{0, std::string_view(buf_).substr(at_ + 4, len - 4)};
    at_ += len;
    return f;
}

// ---- frontend

std::string Startup::param(std::string_view name) const
{
    // The last one given (PostgreSQL's ProcessStartupPacket: a later value
    // replaces an earlier; A-R5: was the first).
    for (auto i = params.rbegin(); i != params.rend(); ++i) {
        if (i->first == name) return i->second;
    }
    return {};
}

std::optional<Startup> decode_startup(std::string_view body)
{
    Reader r(body);
    Startup s;
    s.code = r.i32();
    if (s.code == CancelRequestCode) {
        s.pid = r.i32();
        s.key = r.i32();
        return r.done() ? std::optional(s) : std::nullopt;
    }
    if (s.code == SslRequestCode || s.code == GssEncRequestCode) {
        return r.done() ? std::optional(s) : std::nullopt;
    }
    while (r.ok() && r.left() > 1) {
        auto k = r.str();
        auto v = r.str();
        if (!r.ok()) return std::nullopt;
        s.params.emplace_back(std::string(k), std::string(v));
    }
    if (r.i8() != 0 || !r.done()) return std::nullopt;
    return s;
}

std::optional<Parse> decode_parse(std::string_view body)
{
    Reader r(body);
    Parse p;
    p.name = r.str();
    p.query = r.str();
    // Counts are unsigned 16-bit: up to 65535 (PostgreSQL's; Q-R9).
    const int n = uint16_t(r.i16());
    for (int i = 0; i < n && r.ok(); i++) p.param_types.push_back(uint32_t(r.i32()));
    return r.done() ? std::optional(p) : std::nullopt;
}

std::optional<Bind> decode_bind(std::string_view body)
{
    Reader r(body);
    Bind b;
    b.portal = r.str();
    b.statement = r.str();
    const int nf = uint16_t(r.i16());
    for (int i = 0; i < nf && r.ok(); i++) b.param_formats.push_back(r.i16());
    const int np = uint16_t(r.i16());
    for (int i = 0; i < np && r.ok(); i++) {
        const int32_t len = r.i32();
        if (len == -1) b.params.emplace_back();
        else if (len < 0) return std::nullopt;
        else b.params.emplace_back(std::string(r.bytes(size_t(len))));
    }
    const int nr = uint16_t(r.i16());
    for (int i = 0; i < nr && r.ok(); i++) b.result_formats.push_back(r.i16());
    return r.done() ? std::optional(b) : std::nullopt;
}

std::optional<Describe> decode_describe(std::string_view body)
{
    Reader r(body);
    Describe d;
    d.kind = char(r.i8());
    d.name = r.str();
    if (d.kind != 'S' && d.kind != 'P') return std::nullopt;
    return r.done() ? std::optional(d) : std::nullopt;
}

std::optional<Execute> decode_execute(std::string_view body)
{
    Reader r(body);
    Execute e;
    e.portal = r.str();
    e.max_rows = r.i32();
    return r.done() ? std::optional(e) : std::nullopt;
}

std::optional<Close> decode_close(std::string_view body)
{
    Reader r(body);
    Close c;
    c.kind = char(r.i8());
    c.name = r.str();
    if (c.kind != 'S' && c.kind != 'P') return std::nullopt;
    return r.done() ? std::optional(c) : std::nullopt;
}

void startup(std::string& out, const std::vector<std::pair<std::string, std::string>>& params)
{
    Writer w(out);
    w.begin_untyped().i32(ProtocolV3);
    for (const auto& [k, v]: params) w.str(k).str(v);
    w.i8(0).end();
}

void ssl_request(std::string& out)
{
    Writer(out).begin_untyped().i32(SslRequestCode).end();
}

void cancel_request(std::string& out, int32_t pid, int32_t key)
{
    Writer(out).begin_untyped().i32(CancelRequestCode).i32(pid).i32(key).end();
}

void query(std::string& out, std::string_view sql)
{
    Writer(out).begin('Q').str(sql).end();
}

void parse(std::string& out, const Parse& p)
{
    Writer w(out);
    w.begin('P').str(p.name).str(p.query).i16(int16_t(p.param_types.size()));
    for (uint32_t t: p.param_types) w.i32(int32_t(t));
    w.end();
}

void bind(std::string& out, const Bind& b)
{
    Writer w(out);
    w.begin('B').str(b.portal).str(b.statement).i16(int16_t(b.param_formats.size()));
    for (auto f: b.param_formats) w.i16(f);
    w.i16(int16_t(b.params.size()));
    for (const auto& p: b.params) {
        if (!p) {
            w.i32(-1);
        }
        else {
            w.i32(int32_t(p->size())).bytes(*p);
        }
    }
    w.i16(int16_t(b.result_formats.size()));
    for (auto f: b.result_formats) w.i16(f);
    w.end();
}

void describe(std::string& out, char kind, std::string_view name)
{
    Writer(out).begin('D').i8(uint8_t(kind)).str(name).end();
}

void execute(std::string& out, std::string_view portal, int32_t max_rows)
{
    Writer(out).begin('E').str(portal).i32(max_rows).end();
}

void close(std::string& out, char kind, std::string_view name)
{
    Writer(out).begin('C').i8(uint8_t(kind)).str(name).end();
}

void sync(std::string& out) { Writer(out).begin('S').end(); }
void flush(std::string& out) { Writer(out).begin('H').end(); }
void terminate(std::string& out) { Writer(out).begin('X').end(); }

void password(std::string& out, std::string_view pw)
{
    Writer(out).begin('p').str(pw).end();
}

void sasl_initial_response(std::string& out, std::string_view mechanism, std::string_view data)
{
    Writer(out).begin('p').str(mechanism).i32(int32_t(data.size())).bytes(data).end();
}

void sasl_response(std::string& out, std::string_view data)
{
    Writer(out).begin('p').bytes(data).end();
}

// ---- backend

std::string Notice::get(char code) const
{
    for (const auto& [c, v]: fields) {
        if (c == code) return v;
    }
    return {};
}

void Notice::set(char code, std::string_view value)
{
    for (auto& [c, v]: fields) {
        if (c == code) {
            v = value;
            return;
        }
    }
    fields.emplace_back(code, std::string(value));
}

void auth_ok(std::string& out) { Writer(out).begin('R').i32(0).end(); }
void auth_cleartext(std::string& out) { Writer(out).begin('R').i32(3).end(); }

void auth_sasl(std::string& out, const std::vector<std::string>& mechanisms)
{
    Writer w(out);
    w.begin('R').i32(10);
    for (const auto& m: mechanisms) w.str(m);
    w.i8(0).end();
}

void auth_sasl_continue(std::string& out, std::string_view data)
{
    Writer(out).begin('R').i32(11).bytes(data).end();
}

void auth_sasl_final(std::string& out, std::string_view data)
{
    Writer(out).begin('R').i32(12).bytes(data).end();
}

void parameter_status(std::string& out, std::string_view name, std::string_view value)
{
    Writer(out).begin('S').str(name).str(value).end();
}

void backend_key_data(std::string& out, int32_t pid, int32_t key)
{
    Writer(out).begin('K').i32(pid).i32(key).end();
}

void notification_response(std::string& out, int32_t pid, std::string_view channel, std::string_view payload)
{
    Writer(out).begin('A').i32(pid).str(channel).str(payload).end();
}

void ready_for_query(std::string& out, char status)
{
    Writer(out).begin('Z').i8(uint8_t(status)).end();
}

void row_description(std::string& out, const std::vector<Field>& fields)
{
    Writer w(out);
    w.begin('T').i16(int16_t(fields.size()));
    for (const auto& f: fields) {
        w.str(f.name).i32(int32_t(f.table_oid)).i16(f.column).i32(int32_t(f.type_oid)).i16(f.type_len).i32(f.type_mod).i16(f.format);
    }
    w.end();
}

void data_row(std::string& out, const std::vector<std::optional<std::string>>& values)
{
    Writer w(out);
    w.begin('D').i16(int16_t(values.size()));
    for (const auto& v: values) {
        if (!v) w.i32(-1);
        else w.i32(int32_t(v->size())).bytes(*v);
    }
    w.end();
}

void command_complete(std::string& out, std::string_view tag)
{
    Writer(out).begin('C').str(tag).end();
}

void empty_query_response(std::string& out) { Writer(out).begin('I').end(); }

namespace {
void copy_response(std::string& out, char type, bool binary, size_t columns)
{
    Writer w(out);
    w.begin(type).i8(binary ? 1 : 0).i16(int16_t(columns));
    for (size_t i = 0; i < columns; i++) w.i16(binary ? 1 : 0);
    w.end();
}
}

void copy_in_response(std::string& out, bool binary, size_t columns) { copy_response(out, 'G', binary, columns); }
void copy_out_response(std::string& out, bool binary, size_t columns) { copy_response(out, 'H', binary, columns); }
void copy_data(std::string& out, std::string_view bytes) { Writer(out).begin('d').bytes(bytes).end(); }
void copy_done(std::string& out) { Writer(out).begin('c').end(); }
void copy_fail(std::string& out, std::string_view message) { Writer(out).begin('f').str(message).end(); }

namespace {

void notice_like(std::string& out, char type, const Notice& n)
{
    Writer w(out);
    w.begin(type);
    for (const auto& [c, v]: n.fields) w.i8(uint8_t(c)).str(v);
    w.i8(0).end();
}

}

void error_response(std::string& out, const Notice& n) { notice_like(out, 'E', n); }
void notice_response(std::string& out, const Notice& n) { notice_like(out, 'N', n); }
void parse_complete(std::string& out) { Writer(out).begin('1').end(); }
void bind_complete(std::string& out) { Writer(out).begin('2').end(); }
void close_complete(std::string& out) { Writer(out).begin('3').end(); }
void no_data(std::string& out) { Writer(out).begin('n').end(); }
void portal_suspended(std::string& out) { Writer(out).begin('s').end(); }

void parameter_description(std::string& out, const std::vector<uint32_t>& oids)
{
    Writer w(out);
    w.begin('t').i16(int16_t(oids.size()));
    for (auto o: oids) w.i32(int32_t(o));
    w.end();
}

void negotiate_protocol_version(std::string& out, int32_t version, const std::vector<std::string>& unknown_options)
{
    Writer w(out);
    w.begin('v').i32(version).i32(int32_t(unknown_options.size()));
    for (const auto& o: unknown_options) w.str(o);
    w.end();
}

Notice error_fields(std::string_view severity, std::string_view sqlstate, std::string_view message, std::string_view detail,
                    std::string_view hint)
{
    Notice n;
    n.set('S', severity);
    n.set('V', severity);
    n.set('C', sqlstate);
    n.set('M', message);
    if (!detail.empty()) n.set('D', detail);
    if (!hint.empty()) n.set('H', hint);
    return n;
}

std::optional<AuthRequest> decode_auth(std::string_view body)
{
    Reader r(body);
    AuthRequest a;
    a.kind = Auth(r.i32());
    switch (a.kind) {
        case Auth::ok: case Auth::cleartext: break;
        case Auth::md5: a.data = r.bytes(4); break;
        case Auth::sasl:
            while (r.ok() && r.left() > 1) a.mechanisms.emplace_back(r.str());
            if (r.i8() != 0) return std::nullopt;
            break;
        case Auth::sasl_continue: case Auth::sasl_final: a.data = r.bytes(r.left()); break;
        default: return std::nullopt;
    }
    return r.done() ? std::optional(a) : std::nullopt;
}

std::optional<std::vector<Field>> decode_row_description(std::string_view body)
{
    Reader r(body);
    const int16_t n = r.i16();
    if (n < 0) return std::nullopt;
    std::vector<Field> fs;
    for (int i = 0; i < n && r.ok(); i++) {
        Field f;
        f.name = r.str();
        f.table_oid = uint32_t(r.i32());
        f.column = r.i16();
        f.type_oid = uint32_t(r.i32());
        f.type_len = r.i16();
        f.type_mod = r.i32();
        f.format = r.i16();
        fs.push_back(std::move(f));
    }
    return r.done() ? std::optional(fs) : std::nullopt;
}

std::optional<std::vector<std::optional<std::string>>> decode_data_row(std::string_view body)
{
    Reader r(body);
    const int16_t n = r.i16();
    if (n < 0) return std::nullopt;
    std::vector<std::optional<std::string>> vs;
    vs.reserve(size_t(n));
    for (int i = 0; i < n && r.ok(); i++) {
        const int32_t len = r.i32();
        if (len == -1) vs.emplace_back();
        else if (len < 0) return std::nullopt;
        else vs.emplace_back(std::string(r.bytes(size_t(len))));
    }
    return r.done() ? std::optional(vs) : std::nullopt;
}

std::optional<Notice> decode_notice(std::string_view body)
{
    Reader r(body);
    Notice n;
    while (r.ok()) {
        const char c = char(r.i8());
        if (c == 0) break;
        n.fields.emplace_back(c, std::string(r.str()));
    }
    return r.done() ? std::optional(n) : std::nullopt;
}

std::optional<std::pair<std::string, std::string>> decode_parameter_status(std::string_view body)
{
    Reader r(body);
    auto k = r.str();
    auto v = r.str();
    if (!r.done()) return std::nullopt;
    return std::pair(std::string(k), std::string(v));
}

std::optional<std::vector<uint32_t>> decode_parameter_description(std::string_view body)
{
    Reader r(body);
    const int16_t n = r.i16();
    if (n < 0) return std::nullopt;
    std::vector<uint32_t> v;
    for (int i = 0; i < n; i++) v.push_back(uint32_t(r.i32()));
    return r.done() ? std::optional(v) : std::nullopt;
}

std::optional<std::string> decode_command_complete(std::string_view body)
{
    Reader r(body);
    auto t = r.str();
    if (!r.done()) return std::nullopt;
    return std::string(t);
}

}
