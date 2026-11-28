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

#include <memoria/introspect/relation.hpp>

#include <span>
#include <string_view>
#include <vector>

namespace memoria::introspect {

// A registry of relations, in the order they were added. Relations are shared, so one
// relation can be in several catalogs, and a catalog can be copied cheaply.
class Catalog {
public:
    Catalog() = default;

    // Throws std::invalid_argument when a relation of that name is already here.
    Catalog& add(RelationPtr r);

    // Adds every relation of `other` (same duplicate rule).
    Catalog& add_all(const Catalog& other);

    const Relation* find(std::string_view name) const noexcept;
    RelationPtr get(std::string_view name) const noexcept;

    std::span<const RelationPtr> relations() const noexcept { return relations_; }
    std::size_t size() const noexcept { return relations_.size(); }
    bool empty() const noexcept { return relations_.empty(); }

private:
    std::vector<RelationPtr> relations_;
};

}
