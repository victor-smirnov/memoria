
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

#include <generators.hpp>

#include "trama_generators.hpp"


#include <unordered_map>

namespace memoria::codegen {

logos::expected<TramaData> TramaData::make() {
    LOGOS_TRY(auto doc, logos::writ::make_doc(4096));
    LOGOS_TRY(auto root, doc.make_object_map());
    doc.set_root(root.to_anyval());
    return TramaData(std::move(doc), root);
}

logos::expected<void> TramaData::set(std::string_view key, std::string_view value) {
    LOGOS_TRY(auto s, doc_.make_string(value));
    return root_.put(key, s.to_anyval());
}

logos::expected<void> TramaData::set(std::string_view key, const std::vector<U8String>& values) {
    LOGOS_TRY(auto a, doc_.make_array(values.size() ? values.size() : 1));
    for (const auto& v: values) {
        LOGOS_TRY(auto s, doc_.make_string(v.to_std_string()));
        LOGOS_TRY_VOID(a.push_back(s.to_anyval()));
    }
    return root_.put(key, a.to_anyval());
}

std::expected<std::string, logos::writ::trama::Error> TramaData::render(std::string_view tpl) const {
    return logos::writ::trama::render(tpl, doc_.root_object());
}

U8String render_or_throw(std::string_view tpl, const std::vector<std::pair<std::string_view, std::vector<U8String>>>& lists,
                         const std::vector<std::pair<std::string_view, U8String>>& strings)
{
    auto data = TramaData::make();
    if (!data) {
        MEMORIA_MAKE_GENERIC_ERROR("Trama: out of memory building template data").do_throw();
    }
    for (const auto& [k, v]: lists) {
        if (!data->set(k, v)) MEMORIA_MAKE_GENERIC_ERROR("Trama: out of memory building template data").do_throw();
    }
    for (const auto& [k, v]: strings) {
        if (!data->set(k, v.to_std_string())) MEMORIA_MAKE_GENERIC_ERROR("Trama: out of memory building template data").do_throw();
    }
    auto text = data->render(tpl);
    if (!text) {
        MEMORIA_MAKE_GENERIC_ERROR("Trama: {} at template offset {}", text.error().what, text.error().at).do_throw();
    }
    return U8String(std::move(*text));
}

class TramaGeneratorsFactory: public GeneratorInstanceFactory {

  using FileGeneratorInstanceFn = std::function<ShPtr<FileGeneratorInstance>(
    ShPtr<FileGenerator>
  )>;

  using TypeFactoryGeneratorInstanceFn = std::function<ShPtr<TypeFactoryGeneratorInstance>(
    ShPtr<TypeInstance>,
    ShPtr<TypeFactory>,
    Optional<U8String>
  )>;

  std::unordered_map<U8String, FileGeneratorInstanceFn> file_generators_;
  std::unordered_map<U8String, TypeFactoryGeneratorInstanceFn> tf_generators_;

public:

  virtual ShPtr<FileGeneratorInstance> create_file_generator(
          U8StringView name,
          ShPtr<FileGenerator> gen
  ) const {
    auto ii = file_generators_.find(name);
    if (ii != file_generators_.end())
    {
      return ii->second(gen);
    }
    else {
      MEMORIA_MAKE_GENERIC_ERROR("File generator '{}' is not found.", name).do_throw();
    }
  }


  virtual ShPtr<TypeFactoryGeneratorInstance> create_type_factory_generator(
          U8StringView name,
          ShPtr<TypeInstance> ins,
          ShPtr<TypeFactory> tf,
          Optional<U8String> profile
  ) const {
    auto ii = tf_generators_.find(name);
    if (ii != tf_generators_.end())
    {
      return ii->second(ins, tf, profile);
    }
    else {
      MEMORIA_MAKE_GENERIC_ERROR("Type factory '{}' is not found.", name).do_throw();
    }
  }

  void add_file_generator(U8StringView name, FileGeneratorInstanceFn fn) {
    file_generators_[name] = fn;
  }

  void add_tf_generator(U8StringView name, TypeFactoryGeneratorInstanceFn fn) {
    tf_generators_[name] = fn;
  }
};


void register_trama_generator_factories() {
  auto factory = std::make_shared<TramaGeneratorsFactory>();

  factory->add_file_generator("CtrInitGenerator", [](auto file_gen){
    return create_trama_ctr_init_file_generator_instance(file_gen);
  });

  factory->add_file_generator("DatatypeInitGenerator", [](auto file_gen){
    return create_trama_datatype_file_generator_instance(file_gen);
  });

  factory->add_tf_generator("CtrTypeFactory", [](auto type_instance, auto type_factory, auto profile){
    return create_trama_type_factory_generator_instance(type_instance, type_factory, profile);
  });

  register_generator_factory("codegen.ctr_init", factory);
  register_generator_factory("codegen.ctr_typefactory", factory);
  register_generator_factory("codegen.datatype_init", factory);


}

}
