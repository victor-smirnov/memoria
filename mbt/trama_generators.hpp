
// Copyright 2022 Victor Smirnov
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

#include <generators.hpp>
#include <code_module.hpp>

#include <logos/writ/trama.hpp>

#include <string_view>
#include <vector>

namespace memoria::codegen {

// A template's data: a Writ map of strings and string lists (what inja's
// nlohmann::json held). Written exception-free; render_or_throw is the one
// place MBT's throwing generator interface meets it (migration debt).
class TramaData {
    logos::writ::WritCtr doc_;
    logos::writ::MapView root_;
    TramaData(logos::writ::WritCtr doc, logos::writ::MapView root): doc_(std::move(doc)), root_(root) {}
public:
    static logos::expected<TramaData> make();
    logos::expected<void> set(std::string_view key, std::string_view value);
    logos::expected<void> set(std::string_view key, const std::vector<U8String>& values);
    std::expected<std::string, logos::writ::trama::Error> render(std::string_view tpl) const;
};

U8String render_or_throw(std::string_view tpl, const std::vector<std::pair<std::string_view, std::vector<U8String>>>& lists,
                         const std::vector<std::pair<std::string_view, U8String>>& strings);

void register_trama_generator_factories();

ShPtr<FileGeneratorInstance> create_trama_ctr_init_file_generator_instance(
    ShPtr<FileGenerator> gen
);


ShPtr<FileGeneratorInstance> create_trama_datatype_file_generator_instance(
    ShPtr<FileGenerator> gen
);

ShPtr<TypeFactoryGeneratorInstance> create_trama_type_factory_generator_instance(
    ShPtr<TypeInstance> ins,
    ShPtr<TypeFactory> tf,
    Optional<U8String> profile
);

}
