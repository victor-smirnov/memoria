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

#pragma once

// The batch-input column of Writ keys (writ_key_dt.hpp). The container sets
// its declared key type before the producer runs; a value appended is
// converted to the type, a key image appended is checked against it. A
// value that is not of the type throws (INVALID_ARGUMENT): the batch fails.

#include <memoria/api/common/ctr_batch_input.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/tools/writ_keys.hpp>

#include <logos/writ/any_val.hpp>

#include <cstdint>
#include <tuple>
#include <vector>

namespace memoria {

template <>
class BatchDTBuffer<WritKey, EmptyType> {
    std::vector<uint64_t> data_;
    std::vector<size_t> offsets_{0};
    const DatatypeDescr* key_type_{};

    using DataLengths = std::tuple<size_t>;

    const DatatypeDescr& checked_type() const
    {
        if (!key_type_) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT, "WritKey batch input: no key type").error());
        }
        return *key_type_;
    }

public:
    BatchDTBuffer() {}

    // The declared key type of the container the batch goes to.
    void set_key_type(const DatatypeDescr* type) noexcept { key_type_ = type; }
    const DatatypeDescr* key_type() const noexcept { return key_type_; }

    WritKeyView get(size_t c) const {
        return WritKeyView(data_.data() + offsets_[c], offsets_[c + 1] - offsets_[c]);
    }

    uint64_t size() const {
        return offsets_.size() - 1;
    }

    void clear() {
        data_.clear();
        offsets_.resize(1);
    }

    void reindex() {}

    DataLengths data_lengths(size_t start, size_t size) const {
        return offsets_[start + size] - offsets_[start];
    }

    // A value, converted to the key type.
    void append(logos::writ::AnyVal value)
    {
        value_or_throw(writ_key_append(checked_type(), value, data_));
        offsets_.push_back(data_.size());
    }

    // A key image, checked.
    void append(const WritKeyView& key)
    {
        value_or_throw(writ_key_check(checked_type(), key));
        data_.insert(data_.end(), key.data(), key.data() + key.size());
        offsets_.push_back(data_.size());
    }

    template <typename T>
    void append(Span<const T> values) {
        for (auto& vv: values) {
            append(vv);
        }
    }

    template <typename T>
    void append(const std::vector<T>& values) {
        for (auto& vv: values) {
            append(vv);
        }
    }

    template <typename DT2>
    void append(const DTSpan<DT2>& values) {
        for (const auto& vv: values.storage()) {
            append(WritKeyView(vv));
        }
    }

    // A frame's column: key by key, each checked.
    void append(const DTColumn<WritKey>& values) {
        values.visit([&](const auto& col) {
            for (const auto& vv: col) {
                append(WritKeyView(vv));
            }
        });
    }

    // The key type stays: the container sets it for every batch.
    void reset_state() {
        clear();
    }
};

}
