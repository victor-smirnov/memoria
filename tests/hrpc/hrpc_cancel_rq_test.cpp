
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

Expected<Response> cancel_rq_handler(ContextPtr context)
{
    bool cancelled = false;
    context->set_cancel_listener([&]{
        println("RQ Cancelled");
        cancelled = true;
    });

    auto ch = context->input_channel(0);
    Message msg;
    while (true) {
        LOGOS_TRY(bool got, ch->pop(msg));
        if (!got) {
            break;
        }
    }

    println("Input Stream closed");

    if (!context->is_cancelled()) {
        return make_error(ErrorCode::INTERNAL, "'cancelled' flag must be set here");
    }
    else {
        return Response::ok(cancelled);
    }
}

}

using namespace memoria;
using namespace memoria::hrpc;

TEST_CASE( "Cancel request" ) {
    auto rq = Request::make();

    rq.set_output_channels(1);

    auto call = require_value(session()->call(CANCEL_RQ_TEST, rq));

    require_value(call->cancel());
    require_value(call->output_channel(0)->close());

    hrpc::Response rs = require_value(call->wait());
    REQUIRE(rs.status_code() == hrpc::StatusCode::OK);

    bool result = rs.result().value().as_bool().value();
    CHECK(result == true);
}


