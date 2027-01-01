// A provider that answers from a JSON file and logs every request, so a test can
// hold still what the runtime sends and what it makes of the answers.
//
//   scripted_provider --script <file> --log <file>
//
// The script is read again for each request, so a test changes the machine by
// replacing the file. Everything in it is ADPP in protobuf's JSON form:
//
//   devices   DescribeDeviceResponse, one per device, in order
//   reads     by device id: ReadSignalsResponse, or {"status": Status} to fail
//   calls     by "device/function": CallResponse, or {"status": Status} to fail;
//             a call with no entry succeeds with no results. {"fault": ...}
//             spoils the reply to a call the provider has had: "silent" sends
//             none, "unparsable" and "oversized" send a bad frame, "exit" ends
//             the provider
//   health    GetHealthResponse
//   waits     by "device/function" or "health": how many ms the provider takes
//             before it answers that; may be left out
//
// The log gets one line of JSON per request, without its request id.

#include <array>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#include <google/protobuf/util/json_util.h>

#include "anolis/deviceprovider/v1/envelope.pb.h"
#include "anolis/deviceprovider/v1/inventory.pb.h"
#include "anolis/deviceprovider/v1/status.pb.h"

namespace {

namespace adpp = anolis::deviceprovider::v1;
using nlohmann::json;

bool read_request(adpp::Request &request) {
    std::array<unsigned char, 4> head{};
    if (!std::cin.read(reinterpret_cast<char *>(head.data()), head.size())) {
        return false;
    }
    const uint32_t size =
        uint32_t{head[0]} | (uint32_t{head[1]} << 8U) | (uint32_t{head[2]} << 16U) | (uint32_t{head[3]} << 24U);
    std::string payload(size, '\0');
    return size <= 1024U * 1024U && std::cin.read(payload.data(), size) && request.ParseFromString(payload);
}

void write_frame(const std::string &payload) {
    const auto size = static_cast<uint32_t>(payload.size());
    for (const unsigned shift : {0U, 8U, 16U, 24U}) {
        std::cout.put(static_cast<char>((size >> shift) & 0xFFU));
    }
    std::cout.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    std::cout.flush();
}

template <class Message>
void fill(const json &from, Message *into) {
    const auto status = google::protobuf::util::JsonStringToMessage(from.dump(), into);
    if (!status.ok()) {
        throw std::runtime_error(std::string(status.message()) + " in " + from.dump());
    }
}

void log_request(const std::string &path, adpp::Request request) {
    request.clear_request_id();
    std::string line;
    if (!google::protobuf::util::MessageToJsonString(request, &line).ok()) {
        throw std::runtime_error("a request has no JSON form");
    }
    std::ofstream(path, std::ios::app) << line << "\n";
}

// How the script spoils the reply to this request, or empty.
std::string fault(const json &script, const adpp::Request &request) {
    if (!request.has_call()) {
        return "";
    }
    const auto key = request.call().device_id() + "/" + request.call().function_name();
    return script.at("calls").value(key, json::object()).value("fault", "");
}

// How long the provider takes before it answers this request.
std::chrono::milliseconds wait_before(const json &script, const adpp::Request &request) {
    const std::string key = request.has_call() ? request.call().device_id() + "/" + request.call().function_name()
                            : request.has_get_health() ? "health"
                                                       : "";
    return std::chrono::milliseconds(script.value("waits", json::object()).value(key, 0));
}

void answer(const json &script, const adpp::Request &request, adpp::Response &response) {
    // Either the message the script gives, or the failure it gives instead.
    const auto give = [&response](const json &entry, auto *message) {
        if (entry.contains("status")) {
            fill(entry.at("status"), response.mutable_status());
            return false;
        }
        fill(entry, message);
        return true;
    };

    response.mutable_status()->set_code(adpp::Status_Code_CODE_OK);
    if (request.has_hello()) {
        auto *hello = response.mutable_hello();
        hello->set_protocol_version("v1");
        hello->set_provider_name("scripted-provider");
        hello->set_provider_version("1.0.0");
        (*hello->mutable_metadata())["supports_wait_ready"] = "true";
    } else if (request.has_wait_ready()) {
        response.mutable_wait_ready();
    } else if (request.has_list_devices()) {
        auto *list = response.mutable_list_devices();
        for (const auto &device : script.at("devices")) {
            adpp::DescribeDeviceResponse described;
            fill(device, &described);
            *list->add_devices() = described.device();
        }
    } else if (request.has_describe_device()) {
        for (const auto &device : script.at("devices")) {
            if (device.at("device").at("deviceId") == request.describe_device().device_id()) {
                fill(device, response.mutable_describe_device());
                return;
            }
        }
        response.mutable_status()->set_code(adpp::Status_Code_CODE_NOT_FOUND);
    } else if (request.has_read_signals()) {
        if (!give(script.at("reads").at(request.read_signals().device_id()), response.mutable_read_signals())) {
            response.clear_read_signals();
        }
    } else if (request.has_call()) {
        response.mutable_call();
        const auto key = request.call().device_id() + "/" + request.call().function_name();
        if (script.at("calls").contains(key) && !give(script.at("calls").at(key), response.mutable_call())) {
            response.clear_call();
        }
    } else if (request.has_get_health()) {
        fill(script.at("health"), response.mutable_get_health());
    } else {
        response.mutable_status()->set_code(adpp::Status_Code_CODE_UNIMPLEMENTED);
    }
}

}  // namespace

int main(int argc, char **argv) {
#ifdef _WIN32
    // Protobuf framing is binary; text mode can corrupt bytes (e.g., 0x1A EOF).
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    const std::vector<std::string> args(argv + 1, argv + argc);
    if (args.size() != 4 || args[0] != "--script" || args[2] != "--log") {
        std::cerr << "usage: scripted_provider --script <file> --log <file>\n";
        return 2;
    }
    try {
        adpp::Request request;
        while (read_request(request)) {
            log_request(args[3], request);
            std::ifstream file(args[1]);
            const json script = json::parse(file);
            std::this_thread::sleep_for(wait_before(script, request));
            const std::string spoiled = fault(script, request);
            if (spoiled == "exit") {
                return 0;
            }
            if (spoiled == "unparsable") {
                write_frame("\xff");
            } else if (spoiled == "oversized") {
                write_frame(std::string((1024U * 1024U) + 1U, 'x'));
            } else if (spoiled.empty()) {
                adpp::Response response;
                response.set_request_id(request.request_id());
                answer(script, request, response);
                write_frame(response.SerializeAsString());
            } else if (spoiled != "silent") {
                throw std::runtime_error("unknown fault " + spoiled);
            }
        }
    } catch (const std::exception &error) {
        std::cerr << "scripted_provider: " << error.what() << "\n";
        return 1;
    }
    return 0;
}
