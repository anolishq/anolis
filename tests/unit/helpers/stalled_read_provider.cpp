// Answers Hello, GetHealth and every call but one to "stuck", never
// DescribeDevice, and never ReadSignals: a provider whose read is stuck, so a
// test can hold the session the way a hung bus call does (#411). What a read's
// first signal id says makes it answer otherwise (#986):
// "answer" at once, "late:<ms>" after that long, "error:<ms>" with an error
// after that long, "wrong-id" with a request id it was never sent, "half" with
// the first half of a frame, and "garbage" with a frame that is no reply.
// With `--will` it says it supports controller loss (#987), accepts SetWill and
// answers heartbeats, the first with a loss report; `--refuse-will` refuses
// SetWill, `--stuck-heartbeats` never answers a heartbeat, `--slow-heartbeats`
// answers each after 600 ms, `--slow-first-heartbeat` only the first, and
// `--refuse-first-heartbeat` answers only the first with an error. With `--no-will` it says
// that it does not support it.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#include "anolis/deviceprovider/v1/envelope.pb.h"
#include "anolis/deviceprovider/v1/status.pb.h"

namespace {

uint32_t decode_le32(const std::array<uint8_t, 4> &bytes) {
    return static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8u) |
           (static_cast<uint32_t>(bytes[2]) << 16u) | (static_cast<uint32_t>(bytes[3]) << 24u);
}

std::array<uint8_t, 4> encode_le32(uint32_t value) {
    return {
        static_cast<uint8_t>(value & 0xFFu),
        static_cast<uint8_t>((value >> 8u) & 0xFFu),
        static_cast<uint8_t>((value >> 16u) & 0xFFu),
        static_cast<uint8_t>((value >> 24u) & 0xFFu),
    };
}

bool read_request(anolis::deviceprovider::v1::Request &request) {
    std::array<uint8_t, 4> len_bytes{};
    if (!std::cin.read(reinterpret_cast<char *>(len_bytes.data()), static_cast<std::streamsize>(len_bytes.size()))) {
        return false;
    }
    const uint32_t payload_len = decode_le32(len_bytes);
    if (payload_len == 0 || payload_len > (1024u * 1024u)) {
        return false;
    }
    std::vector<uint8_t> payload(payload_len);
    if (!std::cin.read(reinterpret_cast<char *>(payload.data()), static_cast<std::streamsize>(payload.size()))) {
        return false;
    }
    return request.ParseFromArray(payload.data(), static_cast<int>(payload.size()));
}

void write_response(const anolis::deviceprovider::v1::Response &response) {
    std::string bytes;
    response.SerializeToString(&bytes);
    const auto len = encode_le32(static_cast<uint32_t>(bytes.size()));
    std::cout.write(reinterpret_cast<const char *>(len.data()), static_cast<std::streamsize>(len.size()));
    std::cout.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    std::cout.flush();
}

}  // namespace

int main(int argc, char **argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    const auto given = [&args](const char *name) { return std::find(args.begin(), args.end(), name) != args.end(); };
#ifdef _WIN32
    // Protobuf framing is binary; text mode can corrupt bytes (e.g., 0x1A EOF).
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    bool first_heartbeat = true;
    anolis::deviceprovider::v1::Request request;
    while (read_request(request)) {
        const std::string how = request.has_read_signals() && request.read_signals().signal_ids_size() > 0
                                    ? request.read_signals().signal_ids(0)
                                    : "";
        if (request.has_read_signals() && how.empty()) {
            continue;  // stuck: never answers
        }
        if (request.has_describe_device() || (request.has_call() && request.call().function_name() == "stuck")) {
            continue;
        }
        if (request.has_call()) {
            anolis::deviceprovider::v1::Response done;
            done.set_request_id(request.request_id());
            done.mutable_status()->set_code(anolis::deviceprovider::v1::Status_Code_CODE_OK);
            done.mutable_call()->set_device_id(request.call().device_id());
            write_response(done);
            continue;
        }
        if (const auto colon = how.find(':'); colon != std::string::npos) {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::stoi(how.substr(colon + 1))));
        }
        if (how == "half") {
            const auto len = encode_le32(20);
            std::cout.write(reinterpret_cast<const char *>(len.data()), static_cast<std::streamsize>(len.size()));
            std::cout << "0123456789" << std::flush;
            continue;
        }
        if (how == "garbage") {
            const auto len = encode_le32(4);
            std::cout.write(reinterpret_cast<const char *>(len.data()), static_cast<std::streamsize>(len.size()));
            std::cout << "\xff\xff\xff\xff" << std::flush;
            continue;
        }
        anolis::deviceprovider::v1::Response response;
        response.set_request_id(request.request_id());
        response.mutable_status()->set_code(anolis::deviceprovider::v1::Status_Code_CODE_OK);
        if (request.has_hello()) {
            auto *hello = response.mutable_hello();
            hello->set_protocol_version("v1");
            hello->set_provider_name("stalled-read-helper");
            hello->set_provider_version("0.0.1");
            if (given("--will")) {
                (*hello->mutable_metadata())["supports_will"] = "true";
            } else if (given("--no-will")) {
                (*hello->mutable_metadata())["supports_will"] = "false";
            }
        } else if (request.has_set_will() && given("--will")) {
            if (given("--refuse-will") || request.set_will().generation() != 1 ||
                request.set_will().regime() != anolis::deviceprovider::v1::REGIME_OBSERVE ||
                request.set_will().calls_size() != 0) {
                response.mutable_status()->set_code(anolis::deviceprovider::v1::Status_Code_CODE_INVALID_ARGUMENT);
                response.mutable_status()->set_message("no");
            } else {
                response.mutable_set_will();
            }
        } else if (request.has_heartbeat() && given("--will")) {
            if (given("--stuck-heartbeats")) {
                continue;
            }
            const bool first = std::exchange(first_heartbeat, false);
            if (given("--slow-heartbeats") || (first && given("--slow-first-heartbeat"))) {
                std::this_thread::sleep_for(std::chrono::milliseconds(600));
            }
            if (first && given("--refuse-first-heartbeat")) {
                response.mutable_status()->set_code(anolis::deviceprovider::v1::Status_Code_CODE_INVALID_ARGUMENT);
                response.mutable_status()->set_message("no beats");
                write_response(response);
                continue;
            }
            auto *beat = response.mutable_heartbeat();
            beat->set_regime(anolis::deviceprovider::v1::REGIME_OBSERVE);
            if (first) {
                beat->mutable_report()->set_episode(4);
                beat->mutable_report()->mutable_started_at()->set_seconds(1000);
                beat->mutable_report()->mutable_started_at()->set_nanos(500000000);
            }
        } else if (request.has_read_signals()) {
            response.mutable_read_signals()->set_device_id(request.read_signals().device_id());
            if (how == "wrong-id") {
                response.set_request_id(request.request_id() + 1000);
            } else if (how.rfind("error", 0) == 0) {
                response.mutable_status()->set_code(anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL);
                response.mutable_status()->set_message("the device refused");
            }
        } else if (request.has_get_health()) {
            response.mutable_get_health();
        } else {
            response.mutable_status()->set_code(anolis::deviceprovider::v1::Status_Code_CODE_INVALID_ARGUMENT);
        }
        write_response(response);
    }
    return 0;
}
