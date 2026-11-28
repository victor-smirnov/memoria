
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


namespace memoria::codegen {


constexpr const char* CtrInitTemplate = R"(
{% for line in global_includes -%}
#include <{{line}}>
{% endfor %}

{% for line in ctr_includes -%}
#include <{{line}}>
{% endfor %}


{% for incl in profile_includes -%}
#include <{{incl}}>
{% endfor %}


namespace memoria {

{% for dt_init in ctr_datatype_init_decl -%}
    {{dt_init}}
{% endfor %}


void {{function_name}}() {
{% for dt_init in ctr_datatype_init_def -%}
    {{dt_init}}
{% endfor %}

{% for meta_init in ctr_metadata_init -%}
    {{meta_init}}
{% endfor %}
}

})";


class TramaCtrInitGeneratorInstance: public FileGeneratorInstance {
  ShPtr<FileGenerator> gen_;

public:
  TramaCtrInitGeneratorInstance(ShPtr<FileGenerator> gen):
    gen_(gen)
  {}

  void generate_files()
  {
    std::vector<U8String> profile_includes;

    for (auto profile: gen_->project()->profiles()) {
      auto incs = gen_->project()->profile_includes(profile);
      profile_includes.insert(profile_includes.end(), incs.begin(), incs.end());
    }

    U8String text = render_or_throw(CtrInitTemplate, {
        {"profile_includes", profile_includes},
        {"global_includes", gen_->includes()},
        {"ctr_metadata_init", gen_->snippets("ctr_metadata_init")},
        {"ctr_datatype_init_def", gen_->snippets("ctr_datatype_init_def")},
        {"ctr_datatype_init_decl", gen_->snippets("ctr_datatype_init_decl")},
        {"ctr_includes", gen_->snippets("ctr_includes")},
      }, {
        {"function_name", gen_->config_string("$/function")},
      });

    write_text_file_if_different(
          gen_->target_file(), text);
  }
};

ShPtr<FileGeneratorInstance> create_trama_ctr_init_file_generator_instance(
    ShPtr<FileGenerator> gen
) {
  return std::make_shared<TramaCtrInitGeneratorInstance>(gen);
}


}
