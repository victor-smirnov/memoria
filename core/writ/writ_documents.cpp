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

#include <memoria/core/tools/writ_documents.hpp>

#include <logos/writ/clone.hpp>
#include <logos/writ/image_check.hpp>
#include <logos/writ/user_datatype.hpp>

#include <cstring>
#include <vector>

namespace memoria {

namespace {

// A user datatype's value in an image: registered, whole, and accepted by
// the type's own check.
const char* check_user_value(void*, uint64_t type_code, const uint8_t* obj, size_t avail)
{
    const logos::writ::UserDatatype* dt = logos::writ::find_user_datatype(type_code);
    if (!dt) {
        return "a datatype that is not registered";
    }
    if (avail < dt->size) {
        return "a datatype's value past the end of the image";
    }
    return dt->check ? dt->check(obj) : nullptr;
}

}

Expected<logos::writ::WritCtr> writ_image(const logos::writ::WritCtr& doc)
{
    if (doc.is_null()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "A null Writ document has no image");
    }
    // An image is whole words (check_image()): a document in one chunk
    // that ends inside a word is compactified too.
    if (doc.arena().chunk_count() == 1 && doc.blob_size() % sizeof(uint64_t) == 0) {
        return doc;
    }
    LOGOS_TRY(auto image, logos::writ::compactify(doc));
    if (image.arena().chunk_count() != 1 || image.blob_size() % sizeof(uint64_t) != 0) [[unlikely]] {
        return make_error(ErrorCode::INTERNAL, "A compactified Writ document is not an image: {} chunks, {} bytes",
                          image.arena().chunk_count(), image.blob_size());
    }
    return image;
}

Expected<void> writ_check_image(std::span<const uint8_t> image)
{
    logos::writ::ImageCheckOpts opts;
    opts.hook = check_user_value;

    // The image's objects are 8-aligned from its start.
    std::vector<uint64_t> aligned;
    if (reinterpret_cast<uintptr_t>(image.data()) % alignof(uint64_t) != 0) {
        aligned.resize((image.size() + sizeof(uint64_t) - 1) / sizeof(uint64_t));
        std::memcpy(aligned.data(), image.data(), image.size());
        image = {reinterpret_cast<const uint8_t*>(aligned.data()), image.size()};
    }

    if (auto fault = logos::writ::check_image(image, opts)) {
        return make_error(ErrorCode::CORRUPT_DATA, "Not a Writ document's image ({} bytes): {} at {}",
                          image.size(), fault->what, fault->path);
    }
    return {};
}

Expected<logos::writ::WritCtr> writ_load_image(std::span<const uint8_t> image)
{
    LOGOS_TRY_VOID(writ_check_image(image));
    return logos::writ::WritCtr::from_bytes(image.data(), image.size());
}

logos::writ::AnyVal writ_image_root(std::span<const uint64_t> image) noexcept
{
    if (image.empty()) {
        return logos::writ::AnyVal{};
    }
    // A copy of the root re-anchors its reference: the value stays in the image.
    return reinterpret_cast<const logos::writ::DocumentHeader*>(image.data())->root;
}

std::span<const uint64_t> writ_image_aligned(std::span<const uint64_t> image, std::vector<uint64_t>& buffer)
{
    if (reinterpret_cast<uintptr_t>(image.data()) % alignof(uint64_t) == 0) {
        return image;
    }
    buffer.resize(image.size());
    std::memcpy(buffer.data(), image.data(), image.size() * sizeof(uint64_t));
    return {buffer.data(), buffer.size()};
}

}
