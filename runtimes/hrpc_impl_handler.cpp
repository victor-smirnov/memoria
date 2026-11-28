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

// The one HRPC source built with exceptions (runtimes/CMakeLists.txt): the
// TEMPORARY catch around request handlers that still throw.

#include <memoria/hrpc/hrpc_impl_session_base.hpp>

#include <memoria/core/error_adapters.hpp>
#include <memoria/core/exceptions/exceptions.hpp>
#include <memoria/core/strings/format.hpp>

#include <boost/exception/diagnostic_information.hpp>
#include <boost/exception/exception.hpp>

#include <system_error>

namespace memoria::hrpc::st::detail {

Response run_request_handler(const RequestHandlerFn& handler, const PoolSharedPtr<Context>& ctx)
{
    // TEMPORARY: handlers of layers that still throw (and the tests of this
    // catch) get their exception turned into an error response, by its kind,
    // as before the error model. Goes away with the last throwing handler
    // (docs/error-model.md).
    try {
        auto rs = handler(ctx);
        if (rs) {
            return std::move(*rs);
        }
        return Response::error_of(rs.error());
    }
    catch (const std::bad_alloc&) {
        // Out of memory terminates (docs/error-model.md): it leaves through
        // the frames built without exceptions.
        throw;
    }
    catch (const ErrorException& err) {
        // value_or_throw() in a handler: the error it carries.
        return Response::error_of(err.error());
    }
    catch (const MemoriaThrowable& err)
    {
        Response rs = Response::error0();
        rs.set_error(ErrorType::MEMORIA, err.what());
        return rs;
    }
    catch (const boost::exception& err)
    {
        Response rs = Response::error0();
        ResponseError error = rs.set_error(ErrorType::BOOST);

        SBuf buf;
        buf << boost::diagnostic_information(err);
        error.set_description(buf.str());
        return rs;
    }
    catch (const std::system_error& err)
    {
        Response rs = Response::error0();
        rs.set_error(err);
        return rs;
    }
    catch (const std::exception& err)
    {
        Response rs = Response::error0();
        rs.set_error(hrpc::ErrorType::CXX_STD, err.what());
        return rs;
    }
    catch (...) {
        Response rs = Response::error0();
        ResponseError error = rs.set_error(ErrorType::UNKNOWN);
        error.set_description(boost::current_exception_diagnostic_information());
        return rs;
    }
}

}
