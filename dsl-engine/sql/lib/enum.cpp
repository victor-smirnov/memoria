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

#include <memoria/sql/enum.hpp>

#include <deque>
#include <format>
#include <mutex>
#include <unordered_map>

namespace memoria::sql {

const EnumLabel* EnumDesc::find(std::string_view label) const noexcept
{
    for (const auto& l: labels) {
        if (l.label == label) return &l;
    }
    return nullptr;
}

std::string enum_value(int64_t key, std::string_view label)
{
    std::string r(8, '\0');
    const uint64_t k = uint64_t(key) ^ (uint64_t(1) << 63);
    for (int i = 0; i < 8; i++) r[size_t(i)] = char(uint8_t(k >> (56 - 8 * i)));
    r.append(label);
    return r;
}

std::string_view enum_label(std::string_view value) noexcept
{
    return value.size() >= 8 ? value.substr(8) : std::string_view{};
}

int64_t enum_key(std::string_view value) noexcept
{
    if (value.size() < 8) return 0;
    uint64_t k = 0;
    for (int i = 0; i < 8; i++) k = (k << 8) | uint8_t(value[size_t(i)]);
    return int64_t(k ^ (uint64_t(1) << 63));
}

namespace {

std::mutex& descs_mutex()
{
    static std::mutex m;
    return m;
}

std::deque<EnumDesc>& descs()
{
    static std::deque<EnumDesc> d;
    return d;
}

}

int32_t enum_type(EnumDesc d)
{
    static std::unordered_map<std::string, int32_t> ids;
    std::string key = std::format("{}:{}:{}:{};", d.oid, d.array_oid, d.name.size(), d.name);
    for (auto& l: d.labels) {
        key += std::format("{}:{}:{}{};", l.key, l.label.size(), l.label, l.pending ? "!" : "");
        l.value = enum_value(l.key, l.label);
    }
    std::lock_guard lock(descs_mutex());
    auto& all = descs();
    auto [it, made] = ids.try_emplace(std::move(key), int32_t(all.size()));
    if (made) all.push_back(std::move(d));
    return it->second;
}

const EnumDesc& enum_desc(int32_t id)
{
    static const EnumDesc none{};
    std::lock_guard lock(descs_mutex());
    auto& all = descs();
    if (id < 0 || size_t(id) >= all.size()) return none;
    return all[size_t(id)];   // a deque's elements do not move
}

std::optional<int64_t> enum_key_between(std::optional<int64_t> before, std::optional<int64_t> after) noexcept
{
    if (!before && !after) return 0;
    if (!before) {
        if (*after < INT64_MIN + EnumKeyStep) return std::nullopt;
        return *after - EnumKeyStep;
    }
    if (!after) {
        if (*before > INT64_MAX - EnumKeyStep) return std::nullopt;
        return *before + EnumKeyStep;
    }
    const int64_t mid = *before + (*after - *before) / 2;
    if (mid == *before || mid == *after) return std::nullopt;
    return mid;
}

}
