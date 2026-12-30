#include <cstdint>

#include "../../control/call_router.hpp"
#include "../../logging/logger.hpp"
#include "../json.hpp"
#include "../server.hpp"
#include "utils.hpp"

namespace anolis {
namespace http {

//=============================================================================
// POST /v0/call
//=============================================================================
void HttpServer::handle_post_call(const httplib::Request &req, httplib::Response &res) {
    // What an error reply says of the call (#1170). True from the hand-over to
    // the router, so that an exception never reads as a call that was not sent.
    bool may_have_run = false;
    const auto send_error = [&](StatusCode status, const std::string &message) {
        auto body = make_error_response(status, message);
        body["may_have_run"] = may_have_run;
        send_json(res, status, body);
    };
    try {
        // Parse request body
        nlohmann::json request_json;
        try {
            request_json = nlohmann::json::parse(req.body);
        } catch (const std::exception &e) {
            send_error(StatusCode::INVALID_ARGUMENT, std::string("Invalid JSON: ") + e.what());
            return;
        }

        // Decode transport payload only; entity/function/arg semantics are validated in CallRouter.
        std::string provider_id, device_id;
        uint32_t function_id;
        std::map<std::string, values::Value> args;
        std::string error;

        if (!decode_call_request(request_json, provider_id, device_id, function_id, args, error)) {
            send_error(StatusCode::INVALID_ARGUMENT, error);
            return;
        }

        // Build CallRequest
        control::CallRequest call_request;
        call_request.device_handle = provider_id + "/" + device_id;
        call_request.function_id = function_id;
        call_request.args = args;
        if (const auto *stops = res.user_data.get<std::uint64_t>(kStopsAtArrival)) {
            call_request.stops_at_decision = *stops;
        }

        // Execute call
        may_have_run = true;
        auto result = call_router_.execute_call(call_request, provider_registry_);
        may_have_run = result.may_have_been_written;

        if (!result.success) {
            // Map ADPP status code to internal StatusCode
            StatusCode status = StatusCode::INTERNAL;

            switch (result.status_code) {
                case values::Status::InvalidArgument:
                case values::Status::OutOfRange:
                    status = StatusCode::INVALID_ARGUMENT;
                    break;
                case values::Status::NotFound:
                    status = StatusCode::NOT_FOUND;
                    break;
                case values::Status::FailedPrecondition:
                    status = StatusCode::FAILED_PRECONDITION;
                    break;
                case values::Status::Unavailable:
                case values::Status::ResourceExhausted:
                    status = StatusCode::UNAVAILABLE;
                    break;
                case values::Status::DeadlineExceeded:
                    status = StatusCode::DEADLINE_EXCEEDED;
                    break;
                default:
                    status = StatusCode::INTERNAL;
                    break;
            }

            LOG_ERROR("[HTTP] Call failed: " << result.error_message
                                             << " (Code: " << static_cast<int>(result.status_code) << "), returning "
                                             << static_cast<int>(status));
            // std::flush is implied by logging
            send_error(status, result.error_message);
            return;
        }

        nlohmann::json results = nlohmann::json::object();
        for (const auto &[name, value] : result.results) {
            results[name] = encode_value(value);
        }

        nlohmann::json response = {{"status", make_status(StatusCode::OK)},
                                   {"provider_id", provider_id},
                                   {"device_id", device_id},
                                   {"function_id", function_id},
                                   {"post_call_poll_triggered", true},
                                   {"results", results}};

        send_json(res, StatusCode::OK, response);
    } catch (const std::exception &e) {
        LOG_ERROR("[HTTP] Exception in handle_post_call: " << e.what());
        send_error(StatusCode::INTERNAL, std::string("Exception: ") + e.what());
    }
}

}  // namespace http
}  // namespace anolis
