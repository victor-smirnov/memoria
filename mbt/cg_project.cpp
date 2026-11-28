
// Copyright 2021 Victor Smirnov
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

#include <memoria/core/error_adapters.hpp>
#include <memoria/core/strings/format.hpp>

#include <memoria/core/tools/time.hpp>
#include <memoria/core/tools/generic_error.hpp>
#include <memoria/core/regexp/icu_regexp.hpp>
#include <memoria/core/memory/memory.hpp>

#include <codegen.hpp>
#include <codegen_ast_tools.hpp>
#include <logos/writ/text_parser.hpp>

#include <clang/AST/ASTConsumer.h>
#include <clang/AST/RecursiveASTVisitor.h>

#include <clang/Frontend/ASTUnit.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Tooling/Tooling.h>
#include <clang/Frontend/FrontendActions.h>

#include <llvm/Support/raw_ostream.h>

#include <vector>
#include <algorithm>
#include <unordered_set>
#include <cctype>
#include <filesystem>

namespace memoria {
namespace codegen {

using namespace clang;
using namespace llvm;

class ProjectImpl;

class ConfigVisitor: public RecursiveASTVisitor<ConfigVisitor> {
    using Base = RecursiveASTVisitor<ConfigVisitor>;

    ProjectImpl& project_;

public:
    ConfigVisitor(ProjectImpl& project) noexcept : project_(project) {}
    bool shouldVisitTemplateInstantiations() const {
        return true;
    }

    bool VisitCXXRecordDecl(CXXRecordDecl* RD);
};



class ProjectImpl: public Project, public std::enable_shared_from_this<ProjectImpl> {

    std::vector<U8String> cxx_options_;

    std::vector<U8String> config_file_names_;

    U8String project_output_folder_;
    U8String components_output_folder_;

    ShPtr<CodeModule> config_unit_;
    ShPtr<PreCompiledHeader> precompiled_config_;

    std::vector<ShPtr<TypeInstance>> type_instances_;
    std::vector<ShPtr<TypeFactory>> type_factories_;
    std::unordered_map<U8String, ShPtr<FileGenerator>> file_generators_;

    SdnDoc config_;

    friend class ConfigVisitor;

    U8String codegen_config_file_name_{"generated-codegen.hpp"};
    U8String codegen_config_file_name_pch_;

    std::unordered_set<U8String> profiles_;

    std::unordered_set<U8String> enabled_profiles_;
    std::unordered_set<U8String> disabled_profiles_;

public:
    ProjectImpl(std::vector<U8String> config_file_names, U8String project_output_folder, U8String components_output_folder) noexcept:
        config_file_names_(std::move(config_file_names)),
        project_output_folder_(std::move(project_output_folder)),
        components_output_folder_(std::move(components_output_folder))
    {
    }

    U8String config_string(const U8String& sdn_path) const override {
        return sdn_string(get_value(config_.root_object(), sdn_path), sdn_path);
    }

    void add_cxx_option(const U8String& opt) override {
        cxx_options_.push_back(opt);
    }

    void parse_configuration() override
    {
        std::error_code ec;
        if ((!std::filesystem::create_directories(project_output_folder_.to_std_string(), ec)) && ec) {
            MEMORIA_MAKE_GENERIC_ERROR("Can't create directory '{}': {}", project_output_folder_, ec.message()).do_throw();
        }

        U8String tgt_header = project_output_folder_ + "/" + codegen_config_file_name_;

        std::stringstream ss;

        for (const U8String& f_name: config_file_names_) {
            println(ss, "#include <{}>", f_name);
        }

        write_text_file(tgt_header, ss.str());

        precompiled_config_ = PreCompiledHeader::create(cxx_options_, project_output_folder_, codegen_config_file_name_);
        codegen_config_file_name_pch_ = precompiled_config_->file_path();

        config_unit_ = precompiled_config_->compile_with("");

        ConfigVisitor visitor(*this);
        visitor.TraverseAST(config_unit_->ast_unit().getASTContext());

        auto profiles = config_map().get("profiles");
        if (profiles && profiles->is_map())
        {
            auto map = *profiles->try_map();
            map.for_each([&](std::string_view key, logos::writ::AnyVal av){
                U8String profile_name(key);
                SdnObject value(av, map.holder());
                profiles_.insert(profile_name);

                if (value.is_map()) {
                    auto enabled = value.get("enabled");
                    if (enabled && enabled->is_bool())
                    {
                        if (*enabled->as_bool())
                        {
                            enabled_profiles_.insert(profile_name);
                        }
                        else {
                            disabled_profiles_.insert(profile_name);
                        }
                    }
                    else {
                        enabled_profiles_.insert(profile_name);
                    }
                }
            });
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("No profiles are defined for this configuration").do_throw();
        }

        for_each_value(config_.root_object(), [&](const std::vector<U8String>& path, const SdnObject& value) -> bool {
            if (auto tvv = value.try_typed_value())
            {
                if (tvv->type_name().as_str() == std::string_view("FileGenerator"))
                {
                    U8String full_path = join_sdn_path(path);
                    // A view into config_: this Project outlives its generators.
                    file_generators_[full_path] = FileGenerator::create(self(), full_path, value);
                    return false;
                }
            }

            return true;
        });

        std::vector<Inference> types;

        for (const auto& type: type_instances_)
        {
            types.push_back(Inference::as_value(format_u8("memoria::TypeFactory<{0}>::ID", type->type().getAsString())));
        }

        auto values = precompiled_config_->infer(types);

        std::unordered_map<U8String, ShPtr<TypeFactory>> factories;
        for (auto& tf: type_factories_) {
            factories[tf->factory_id()] = tf;
        }

        for (size_t c = 0; c < values.size(); c++)
        {
            auto ii = factories.find(values[c]);
            if (ii != factories.end()) {
                type_instances_[c]->set_type_factory(ii->second);
            }
            else {
                println("Warning: TypeInstance<{}> has no associated TypeFactory!", type_instances_[c]->type().getAsString());
            }
        }

        for (auto& pair: file_generators_) {
            pair.second->configure();
        }

        for (auto& ptr: type_factories_) {
            ptr->configure();
        }

        for (auto& ptr: type_instances_) {
            ptr->configure();
        }
    }

    std::vector<ShPtr<TypeInstance>> type_instances() const override {
        return type_instances_;
    }



    SdnDoc dry_run()  override
    {
        auto doc = logos::writ::make_doc(65536);
        if (!doc) MEMORIA_MAKE_GENERIC_ERROR("out of memory making the dry-run document").do_throw();
        auto map = doc->make_object_map();
        if (!map) MEMORIA_MAKE_GENERIC_ERROR("out of memory making the dry-run document").do_throw();
        doc->set_root(map->to_anyval());

        auto profiles = get_or_add_array(*map, "active_profiles");

        std::vector<U8String> enabled(enabled_profiles_.begin(), enabled_profiles_.end());
        std::sort(enabled.begin(), enabled.end());
        for (const auto& profile: enabled) {
            sdn_push(profiles, profile);
        }

        auto byproducts = get_or_add_array(*map, "byproducts");

        U8String file_path = project_output_folder_ + "/" + codegen_config_file_name_;

        sdn_push(byproducts, file_path);
        sdn_push(byproducts, file_path + ".pch");

        for (auto& tf: type_factories_)
        {
            tf->dry_run(*map);
        }

        for (auto& ti: type_instances_)
        {
            ti->dry_run(*map);
        }

        for (auto& tg: file_generators_)
        {
            tg.second->dry_run(*map);
        }

        return std::move(*doc);
    }


    std::vector<ShPtr<TypeFactory>> type_factories() const override {
        return type_factories_;
    }

    std::vector<ShPtr<FileGenerator>> file_generators() const override
    {
        std::vector<ShPtr<FileGenerator>> generators;

        for (const auto& pair: file_generators_) {
            generators.push_back(pair.second);
        }

        return generators;
    }

    U8String project_output_folder() const override {
        return project_output_folder_;
    }

    U8String components_output_folder() const override {
        return components_output_folder_;
    }

    void generate_artifacts() override
    {
        for (auto& ti: type_factories_) {
            ti->precompile_headers();
            ti->generate_artifacts();
        }

        for (auto& ti: type_instances_) {
            ti->precompile_headers();
            ti->generate_artifacts();
        }

        for (auto& pair: file_generators_) {
            pair.second->generate_artifacts();
        }
    }

    ShPtr<ProjectImpl> self() {
        return shared_from_this();
    }

    ShPtr<CodeModule> config_unit() const noexcept override {
        return config_unit_;
    }

    SdnObject config() const noexcept override {
        return config_.root_object();
    }

    SdnObject config_map() const override {
        return sdn_constructor(config_.root_object(), "CodegenConfig");
    }

    std::vector<U8String> profiles() const override
    {
        std::vector<U8String> pp;

        for (const auto& profile: profiles_) {
            pp.push_back(profile);
        }

        // Sorted: generated code iterates the profiles, and a hash set's order is
        // an artifact (it changed with the SDN map's own order, Hermes -> Writ).
        std::sort(pp.begin(), pp.end());
        return pp;
    }

    ShPtr<FileGenerator> generator(const U8String& sdn_path) const override
    {
        auto ii = file_generators_.find(sdn_path);
        if (ii != file_generators_.end()) {
            return ii->second;
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("FileGenerator for '{}' is not found", sdn_path).do_throw();
        }
    }

    std::vector<U8String> profile_includes(const U8String& profile) const override
    {
        U8String path = U8String("$/profiles/") + profile + "/includes";
        auto ii = get_value(config_.root_object(), path);
        if (!ii.is_array()) MEMORIA_MAKE_GENERIC_ERROR("'{}' is not an SDN array", path).do_throw();

        std::vector<U8String> incs;

        for (uint64_t c = 0; c < ii.size(); c++) {
            incs.push_back(sdn_string(*ii.at(c), path));
        }

        return incs;
    }

    void add_enabled_profile(const U8String& profile_name) override
    {
        U8String name = profile_name;
        if (profiles_.count(name)) {
            enabled_profiles_.insert(name);
            disabled_profiles_.erase(name);
        }
    }

    void add_disabled_profile(const U8String& profile_name) override
    {
        U8String name = profile_name;
        if (profiles_.count(name)) {
            disabled_profiles_.insert(name);
            enabled_profiles_.erase(name);
        }
    }

    bool is_profile_enabled(const U8String& profile) const override {
        return enabled_profiles_.count(profile) > 0;
    }
};


ShPtr<Project> Project::create(std::vector<U8String> config_file_names, U8String project_output_folder, U8String components_output_folder) {
    return std::make_shared<ProjectImpl>(config_file_names, project_output_folder, components_output_folder);
}



bool ConfigVisitor::VisitCXXRecordDecl(CXXRecordDecl* RD)
{
    using CTSD = ClassTemplateSpecializationDecl;

    if (RD->getNameAsString() == "CodegenConfig") {
        for (const auto& ann: get_annotations(RD)) {
            project_.config_ = parse_sdn(ann);
        }
    }
    else if (RD->getNameAsString() == "TypeInstance") {
        if (isa<CTSD>(RD)){
            project_.type_instances_.emplace_back(
                TypeInstance::create(
                    project_.self(),
                    cast<CTSD>(RD)
                )
            );
        }
    }
    else if (RD->getNameAsString() == "TypeFactory") {
        if (isa<CTSD>(RD))
        {
            CTSD* SD = cast<CTSD>(RD);

            project_.type_factories_.emplace_back(
                TypeFactory::create(
                    project_.self(),
                    SD
                )
            );
        }
    }

    return true;
}


std::pair<U8String, U8String> split_path(U8String class_path)
{
    size_t pos = class_path.find_last_of('.', class_path.size() - 1);
    if (pos != U8String::NPOS) {
        size_t next_pos = pos + 1;
        return std::make_pair(class_path.substring(0, pos), class_path.substring(next_pos, class_path.size() - next_pos));
    }
    return std::make_pair(U8String(), class_path);
}

U8String get_profile_id(U8String profile_name)
{
    U8String str;

    auto pattern = value_or_throw(ICURegexPattern::compile(u"[^a-zA-Z0-9]+"));
    auto tokens = pattern.split(profile_name);

    for (auto& token: tokens) {
        if (!(token == "class" || token == "struct" || token == "union" || token == "memoria")) {
            str += token;
        }
    }

    return str;
}

U8String join_sdn_path(Span<const U8String> tokens)
{
    U8String tmp;
    for (size_t c = 0; c < tokens.size(); c++) {
        tmp += tokens[c];
        if (c < tokens.size() - 1) {
            tmp += "/";
        }
    }

    return tmp;
}

U8String get_same_level_path(U8String path, U8String step)
{
    auto tokens = parse_path_expression1(path);
    if (tokens.size() > 0)
    {
        tokens.erase(tokens.end() - 1);
        tokens.push_back(step);

        return join_sdn_path(tokens);
    }
    else {
        MEMORIA_MAKE_GENERIC_ERROR("Invalid path expression: '{}'", path).do_throw();
    }
}

SdnDoc parse_sdn(U8StringView text)
{
    logos::writ::TextParseError err;
    auto doc = logos::writ::text_parse(std::string_view(text.data(), text.size()), &err);
    if (!doc) {
        MEMORIA_MAKE_GENERIC_ERROR("SDN parse error at byte {}: {}", err.pos, err.msg).do_throw();
    }
    return std::move(*doc);
}

U8String sdn_string(const SdnObject& obj, U8StringView what)
{
    auto s = obj.as_str();
    if (!s) {
        MEMORIA_MAKE_GENERIC_ERROR("SDN value for '{}' is not a string", what).do_throw();
    }
    return U8String(*s);
}

SdnObject sdn_constructor(const SdnObject& obj, U8StringView what)
{
    auto tv = obj.try_typed_value();
    if (!tv) {
        MEMORIA_MAKE_GENERIC_ERROR("SDN value for '{}' is not a typed value (@Type = ...)", what).do_throw();
    }
    return tv->constructor();
}

void sdn_push(SdnArray& arr, U8StringView value)
{
    if (!arr.push_str(std::string_view(value.data(), value.size()))) {
        MEMORIA_MAKE_GENERIC_ERROR("out of memory adding '{}' to an SDN array", value).do_throw();
    }
}

void for_each_value(
        std::vector<U8String>& path,
        const SdnObject& elem,
        const std::function<bool (const std::vector<U8String>&, const SdnObject&)>& consumer)
{
    if (consumer(path, elem))
    {
        if (auto tv = elem.try_typed_value()) {
            path.push_back("$");
            for_each_value(path, tv->constructor(), consumer);
            path.pop_back();
        }
        else if (auto map = elem.try_map()) {
            map->for_each([&](std::string_view key, logos::writ::AnyVal value) {
                path.push_back(U8String(key));
                for_each_value(path, SdnObject(value, map->holder()), consumer);
                path.pop_back();
            });
        }
    }
}

void for_each_value(
        const SdnObject& elem,
        const std::function<bool(const std::vector<U8String>&, const SdnObject&)>& consumer
)
{
    std::vector<U8String> path;
    for_each_value(path, elem, consumer);
}


SdnArray get_or_add_array(SdnMap map, const U8String& name)
{
    SdnObject res(map.get(name.to_std_string()), map.holder());

    if (!res.is_null()) {
        if (auto arr = res.try_array()) return *arr;
        MEMORIA_MAKE_GENERIC_ERROR("'{}' is not an SDN array", name).do_throw();
    }

    auto arr = map.put_array(name.to_std_string(), 500);
    if (!arr) {
        MEMORIA_MAKE_GENERIC_ERROR("out of memory adding '{}' to an SDN map", name).do_throw();
    }

    return *arr;
}


static void output_list(const SdnObject& root, std::string_view key, std::string_view prefix, std::vector<U8String>& files)
{
    auto list = root.get(key);
    if (!list) return;
    if (!list->is_array()) {
        MEMORIA_MAKE_GENERIC_ERROR("{} list is not an SDN array", key).do_throw();
    }
    for (uint64_t c = 0; c < list->size(); c++) {
        files.push_back(U8String(prefix) + sdn_string(*list->at(c), key));
    }
}

std::string build_output_list(const SdnObject& root)
{
    std::stringstream ss;
    std::vector<U8String> files;

    if (root.is_map())
    {
        output_list(root, "byproducts", "BYPRODUCT:", files);
        output_list(root, "sources", "SOURCE:", files);
        output_list(root, "active_profiles", "PROFILE:", files);
    }

    for (size_t c = 0; c < files.size(); c++)
    {
        U8String name = files[c];
        ss << name;
        if (c < files.size() - 1) {
            ss << ";";
        }
    }

    return ss.str();
}

std::vector<U8String> parse_path_expression1(U8StringView path) {
    auto pattern = value_or_throw(ICURegexPattern::compile(u"(/)+"));
    return pattern.split(path);
}

bool find_value(SdnObject& res, U8StringView path_str)
{
    auto path = parse_path_expression1(path_str);

    for (size_t c = 0; c < path.size(); c++)
    {
        const U8String& step = path[c];
        if (!step.is_empty())
        {
            if (step == "$") {
                if (auto tv = res.try_typed_value()) {
                    res = tv->constructor();
                }
                else {
                    MEMORIA_MAKE_GENERIC_ERROR("Value has invalid type for step {} in path expression '{}'", c, step).do_throw();
                }
            }
            else if (res.is_map())
            {
                auto res2 = res.get(step.to_std_string());
                if (!res2) {
                    return false;
                }
                else {
                    res = *res2;
                }
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Value has invalid type for step {} in path expression '{}'", c, step).do_throw();
            }
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Empty step {} in the path expression '{}'", c, step).do_throw();
        }
    }

    return true;
}

SdnObject get_value(SdnObject src, U8StringView path) {
    if (find_value(src, path)) {
        return src;
    }
    else {
        MEMORIA_MAKE_GENERIC_ERROR("Value for path '{}' is not found", path).do_throw();
    }
}


}}
