
// Copyright 2023 Victor Smirnov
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

#include "hrpc_tests_common.hpp"

namespace memoria {

using namespace hrpc;

Expected<Response> normal_rq_handler(ContextPtr context)
{
    LOGOS_TRY(auto params, context->request().parameters());
    LOGOS_TRY(int64_t arg1, params.expect_i64(ARG1));
    LOGOS_TRY(int64_t arg2, params.expect_i64(ARG2));

    return Response::ok(arg1 + arg2);
}

}

using namespace memoria;
using namespace memoria::hrpc;

TEST_CASE( "Normal HRPC request" ) {
    auto rq = Request::make();

    rq.set_parameter(ARG1, 1);
    rq.set_parameter(ARG2, 2);

    hrpc::Response rs = call_and_wait(NORMAL_RQ_TEST, rq);
    REQUIRE(rs.status_code() == hrpc::StatusCode::OK);

    int32_t result = (int32_t)rs.result().value().as_i64().value();
    REQUIRE(result == 3);
}


