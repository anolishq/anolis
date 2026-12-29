#include <algorithm>
#include <charconv>
#include <format>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "anolis_build_config.hpp"
#if ANOLIS_ENABLE_AUTOMATION
#include "../../automation/bt_runtime.hpp"
#endif
#include "../../runs/run_journal.hpp"
#include "../errors.hpp"
#include "../json.hpp"
#include "../server.hpp"
#include "utils.hpp"

namespace anolis {
namespace http {

namespace {

std::vector<std::string> parse_str_array(const nlohmann::json &j, const char *key) {
    std::vector<std::string> out;
    if (j.contains(key) && j[key].is_array()) {
        for (const auto &e : j[key]) {
            if (e.is_string()) out.push_back(e.get<std::string>());
        }
    }
    return out;
}

runs::TagScope parse_tag_scope(const nlohmann::json &j) {
    runs::TagScope scope;
    scope.provider_ids = parse_str_array(j, "provider_ids");
    scope.device_ids = parse_str_array(j, "device_ids");
    scope.signal_ids = parse_str_array(j, "signal_ids");
    return scope;
}

// "Run registry not enabled" stays the message when there is no reason.
std::string run_registry_unavailable(const std::string &why) {
    return why.empty() ? std::string("Run registry not enabled") : "Run registry unavailable: " + why;
}

// Before the value is copied, which recurses once for each level (#1182).
bool refuse_deep_nesting(const nlohmann::json &body, const char *key, httplib::Response &res) {
    if (!body.contains(key) || !runs::nested_deeper_than(body[key], runs::kMaxNesting)) {
        return false;
    }
    send_json(res, StatusCode::INVALID_ARGUMENT,
              make_error_response(StatusCode::INVALID_ARGUMENT,
                                  std::format("'{}' is nested deeper than {} levels", key, runs::kMaxNesting)));
    return true;
}

nlohmann::json run_envelope(const runs::Run &run) {
    return {{"status", make_status(StatusCode::OK)}, {"run", runs::to_json(run)}};
}

}  // namespace

void HttpServer::handle_post_runs(const httplib::Request &req, httplib::Response &res) {
    if (run_journal_ == nullptr) {
        send_json(res, StatusCode::UNAVAILABLE,
                  make_error_response(StatusCode::UNAVAILABLE, run_registry_unavailable(run_journal_unavailable_)));
        return;
    }

    nlohmann::json body = nlohmann::json::object();
    if (!req.body.empty()) {
        try {
            body = nlohmann::json::parse(req.body);
        } catch (const std::exception &e) {
            send_json(res, StatusCode::INVALID_ARGUMENT,
                      make_error_response(StatusCode::INVALID_ARGUMENT, std::string("Invalid JSON: ") + e.what()));
            return;
        }
    }

    runs::RunOpenSpec spec;
    std::string label_error;
    if (!runs::label_from_open_request(body, spec.label, label_error)) {
        send_json(res, StatusCode::INVALID_ARGUMENT, make_error_response(StatusCode::INVALID_ARGUMENT, label_error));
        return;
    }
    if (refuse_deep_nesting(body, "params", res)) {
        return;
    }
    if (body.contains("params") && body["params"].is_object()) {
        spec.params = body["params"];
    }
    if (body.contains("tag_scope") && body["tag_scope"].is_object()) {
        spec.tag_scope = parse_tag_scope(body["tag_scope"]);
    }

    // Capture the automation version at open (nullopt => a manual-only run).
    std::optional<runs::AutomationVersionRecord> version;
#if ANOLIS_ENABLE_AUTOMATION
    if (bt_runtime_ != nullptr) {
        const auto v = bt_runtime_->status().version;
        if (!v.engine_kind.empty()) {
            version = runs::AutomationVersionRecord{v.engine_kind, v.id, v.digest, v.digest_scope};
        }
    }
#endif

    auto result = run_journal_->open(spec, std::move(version));
    if (!result.ok) {
        // One open run per runtime: a second is a conflict. A run that could
        // not be written is the runtime's failure, not the client's.
        const auto code = result.already_open ? StatusCode::FAILED_PRECONDITION : StatusCode::INTERNAL;
        send_json(res, code, make_error_response(code, result.error));
        return;
    }
    send_json(res, StatusCode::OK, run_envelope(result.run));
}

void HttpServer::handle_post_run_close(const httplib::Request &req, httplib::Response &res) {
    if (run_journal_ == nullptr) {
        send_json(res, StatusCode::UNAVAILABLE,
                  make_error_response(StatusCode::UNAVAILABLE, run_registry_unavailable(run_journal_unavailable_)));
        return;
    }
    const std::string run_id = req.matches.size() > 1 ? req.matches[1].str() : "";

    runs::CloseReason reason = runs::CloseReason::OperatorStop;
    if (!req.body.empty()) {
        nlohmann::json body;
        try {
            body = nlohmann::json::parse(req.body);
        } catch (const std::exception &e) {
            send_json(res, StatusCode::INVALID_ARGUMENT,
                      make_error_response(StatusCode::INVALID_ARGUMENT, std::string("Invalid JSON: ") + e.what()));
            return;
        }
        if (body.contains("close_reason") && body["close_reason"].is_string()) {
            auto parsed = runs::close_reason_from_string(body["close_reason"].get<std::string>());
            // abandoned is the runtime's own restart-recovery reason, never a
            // client's; the parser keeps it for loading persisted runs (#555).
            if (!parsed || *parsed == runs::CloseReason::Abandoned) {
                send_json(
                    res, StatusCode::INVALID_ARGUMENT,
                    make_error_response(StatusCode::INVALID_ARGUMENT,
                                        "Invalid close_reason (expected operator_stop|completed|failed|superseded)"));
                return;
            }
            reason = *parsed;
        }
    }

    auto result = run_journal_->close(run_id, reason);
    if (!result.ok || !result.run.has_value()) {
        // An unknown run is 404. A known run whose close could not be written
        // stays open, and that is the runtime's failure, not the client's (#554).
        const StatusCode code = result.not_found ? StatusCode::NOT_FOUND : StatusCode::INTERNAL;
        send_json(res, code, make_error_response(code, result.error));
        return;
    }
    send_json(res, StatusCode::OK, run_envelope(*result.run));
}

void HttpServer::handle_get_runs(const httplib::Request &req, httplib::Response &res) {
    if (run_journal_ == nullptr) {
        send_json(res, StatusCode::UNAVAILABLE,
                  make_error_response(StatusCode::UNAVAILABLE, run_registry_unavailable(run_journal_unavailable_)));
        return;
    }
    // Parse query params without exceptions (invalid input keeps the default).
    auto parse_size = [](const std::string &s, size_t fallback) -> size_t {
        size_t value = 0;
        const char *begin = s.data();
        const char *end = begin + s.size();
        auto [ptr, errc] = std::from_chars(begin, end, value);
        return (errc == std::errc() && ptr == end) ? value : fallback;
    };
    size_t limit = 50;
    size_t offset = 0;
    if (req.has_param("limit")) {
        limit = std::min<size_t>(parse_size(req.get_param_value("limit"), 50), 200);
    }
    if (req.has_param("offset")) {
        offset = parse_size(req.get_param_value("offset"), 0);
    }

    auto runs_page = run_journal_->list(limit, offset);
    nlohmann::json arr = nlohmann::json::array();
    for (const auto &run : runs_page) {
        arr.push_back(runs::to_json(run));
    }
    nlohmann::json response = {{"status", make_status(StatusCode::OK)}, {"runs", arr}, {"count", arr.size()}};
    send_json(res, StatusCode::OK, response);
}

void HttpServer::handle_get_run(const httplib::Request &req, httplib::Response &res) {
    if (run_journal_ == nullptr) {
        send_json(res, StatusCode::UNAVAILABLE,
                  make_error_response(StatusCode::UNAVAILABLE, run_registry_unavailable(run_journal_unavailable_)));
        return;
    }
    const std::string run_id = req.matches.size() > 1 ? req.matches[1].str() : "";
    auto run = run_journal_->get(run_id);
    if (!run) {
        send_json(res, StatusCode::NOT_FOUND, make_error_response(StatusCode::NOT_FOUND, "Unknown run: " + run_id));
        return;
    }
    send_json(res, StatusCode::OK, run_envelope(*run));
}

void HttpServer::handle_post_run_events(const httplib::Request &req, httplib::Response &res) {
    if (run_journal_ == nullptr) {
        send_json(res, StatusCode::UNAVAILABLE,
                  make_error_response(StatusCode::UNAVAILABLE, run_registry_unavailable(run_journal_unavailable_)));
        return;
    }
    const std::string run_id = req.matches.size() > 1 ? req.matches[1].str() : "";

    nlohmann::json body;
    try {
        body = req.body.empty() ? nlohmann::json::object() : nlohmann::json::parse(req.body);
    } catch (const std::exception &e) {
        send_json(res, StatusCode::INVALID_ARGUMENT,
                  make_error_response(StatusCode::INVALID_ARGUMENT, std::string("Invalid JSON: ") + e.what()));
        return;
    }

    // Operators may only append open `annotation` markers — the closed lifecycle
    // categories (run_opened/closed, mode/parameter changes, faults) are owned by
    // the runtime, so they can never be forged through this endpoint.
    if (!body.contains("type") || !body["type"].is_string() || body["type"].get<std::string>().empty()) {
        send_json(res, StatusCode::INVALID_ARGUMENT,
                  make_error_response(StatusCode::INVALID_ARGUMENT, "marker requires a non-empty string 'type'"));
        return;
    }
    const std::string type = body["type"].get<std::string>();
    if (refuse_deep_nesting(body, "payload", res)) {
        return;
    }
    nlohmann::json payload =
        (body.contains("payload") && body["payload"].is_object()) ? body["payload"] : nlohmann::json::object();
    uint64_t occurred_at = 0;
    if (body.contains("occurred_at_epoch_ms") && body["occurred_at_epoch_ms"].is_number_unsigned()) {
        occurred_at = body["occurred_at_epoch_ms"].get<uint64_t>();
    }

    auto result = run_journal_->append_event(run_id, runs::RunEventCategory::Annotation, type, payload, occurred_at);
    if (!result.ok) {
        // Unknown run => 404; closed run (immutable) => 409.
        auto run = run_journal_->get(run_id);
        const StatusCode code = run.has_value() ? StatusCode::FAILED_PRECONDITION : StatusCode::NOT_FOUND;
        send_json(res, code, make_error_response(code, result.error));
        return;
    }
    nlohmann::json response = {{"status", make_status(StatusCode::OK)}, {"event", runs::to_json(result.event)}};
    send_json(res, StatusCode::OK, response);
}

void HttpServer::handle_get_run_events(const httplib::Request &req, httplib::Response &res) {
    if (run_journal_ == nullptr) {
        send_json(res, StatusCode::UNAVAILABLE,
                  make_error_response(StatusCode::UNAVAILABLE, run_registry_unavailable(run_journal_unavailable_)));
        return;
    }
    const std::string run_id = req.matches.size() > 1 ? req.matches[1].str() : "";
    if (!run_journal_->get(run_id).has_value()) {
        send_json(res, StatusCode::NOT_FOUND, make_error_response(StatusCode::NOT_FOUND, "Unknown run: " + run_id));
        return;
    }

    auto parse_size = [](const std::string &s, size_t fallback) -> size_t {
        size_t value = 0;
        const char *begin = s.data();
        const char *end = begin + s.size();
        auto [ptr, errc] = std::from_chars(begin, end, value);
        return (errc == std::errc() && ptr == end) ? value : fallback;
    };
    size_t limit = 200;
    size_t offset = 0;
    if (req.has_param("limit")) limit = std::min<size_t>(parse_size(req.get_param_value("limit"), 200), 1000);
    if (req.has_param("offset")) offset = parse_size(req.get_param_value("offset"), 0);

    auto events = run_journal_->list_events(run_id, limit, offset);
    nlohmann::json arr = nlohmann::json::array();
    for (const auto &event : events) arr.push_back(runs::to_json(event));
    nlohmann::json response = {{"status", make_status(StatusCode::OK)}, {"events", arr}, {"count", arr.size()}};
    send_json(res, StatusCode::OK, response);
}

}  // namespace http
}  // namespace anolis
