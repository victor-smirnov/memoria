
// Copyright 2018 Victor Smirnov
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



#include <memoria/core/types.hpp>
#include <memoria/core/tools/uid_256.hpp>
#include <memoria/core/tools/uid_64.hpp>

#include <filesystem>
#include <iostream>

#include <memoria/api/store/memory_store_api.hpp>

#include <memoria/tests/tests.hpp>

#include <yaml-cpp/yaml.h>

namespace memoria {
namespace tests {

template <typename T> struct IndirectStateFiledSerializer;


template <typename T>
struct IndirectStateFiledSerializer<AllocSharedPtr<IMemoryStore<T>>> {
    static void externalize(IMemoryStorePtr<T>& alloc, std::filesystem::path path, ConfigurationContext* context)
    {
        auto path_str = path.string();
        path_str += ".mma1";

        // The dump is the store the failed test was working on, in the
        // load_memory_store() format that replay and datascope open. A store
        // left broken by the failure may not dump completely; the rest of the
        // state is still worth saving, so the error is reported, not thrown.
        try {
            alloc->store(path_str);
        }
        catch (const std::exception& ex) {
            std::cerr << "Can't dump the memory store to " << path_str << ": " << ex.what() << std::endl;
        }
        catch (...) {
            std::cerr << "Can't dump the memory store to " << path_str << std::endl;
        }
    }

    static void internalize(IMemoryStorePtr<T>& alloc, std::filesystem::path path, ConfigurationContext* context)
    {
        auto path_str = path.string();
        path_str += ".mma1";
        alloc = load_memory_store(path_str);
    }
};

}}

namespace YAML {

template <typename T>
struct convert;

template <>
struct convert<memoria::UUID> {
    static Node encode(const memoria::UUID& rhs) {
        return Node(rhs.to_u8().data());
    }

    static bool decode(const Node& node, memoria::UUID& rhs)
    {
        if (!node.IsScalar())
            return false;

        rhs = value_or_throw(memoria::UUID::parse(node.Scalar().c_str()));

        return true;
    }
};

template <>
struct convert<memoria::UID256> {
    static Node encode(const memoria::UID256& rhs) {
        return Node(rhs.to_u8().data());
    }

    static bool decode(const Node& node, memoria::UID256& rhs)
    {
        if (!node.IsScalar())
            return false;

        auto uid = memoria::UID256::parse(node.Scalar().c_str());
        if (!uid) {
            return false;
        }
        rhs = *uid;
        return true;
    }
};

template <>
struct convert<memoria::U8String> {
    static Node encode(const memoria::U8String& rhs) {
        return Node(rhs.to_std_string());
    }

    static bool decode(const Node& node, memoria::U8String& rhs)
    {
        if (!node.IsScalar())
            return false;

        rhs = memoria::U8String(node.Scalar());

        return true;
    }
};

}


