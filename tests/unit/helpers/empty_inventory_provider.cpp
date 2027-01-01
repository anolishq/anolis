// A provider in the shape of bread 0.8.1 on an unpowered bus (anolis#461): it
// answers Hello and WaitReady, lists no devices, and reports three expected
// devices UNREACHABLE in GetHealth. With `--exit-when <path>` it deletes the
// file and exits once the file appears, so a test can drive one supervised
// restart: the restarted helper finds no file and stays up. With `--mixed` it
// also lists rlht1, which describes but is reported UNREACHABLE, and reports
// dcmt2 OK without listing it: neither is a device its provider says is missing.
// With `--allowed-values` it also lists dcmt3, reported OK, whose CONFIG set_mode takes
// a `mode` limited to open_loop or closed_speed (anolis#467), and answers every
// call OK. With `--heater` it lists heater0, reported OK, whose ACTUATE set_pwm
// takes an int64 `pwm` in 0..100, and answers every call OK (#640).
// With `--stop-chain <dir>` it lists gpio0, whose bool signal chain_open reads
// <dir>/chain ("1" true, "0" false, "stale" with stale quality; missing reads
// as a FAULT-quality false), and motor0, an ACTUATE set_pwm. It answers every
// call OK and appends device/function_id to <dir>/calls (#483). With
// `--stop-chain-actuating`, gpio0 also has an ACTUATE function; with
// `--stop-chain-no-hint`, chain_open carries no poll hint, so it is never polled.
// With `--stop-chain-estop`, motor0 also publishes a polled bool `estop` that
// reads <dir>/estop like chain_open, and while <dir>/motor0_off exists its
// reads fail UNAVAILABLE, as a device behind a cut supply does (#484). If
// motor0_off holds "stale", motor0 is reported instead, with stale quality, and
// while it holds "internal" its read fails CODE_INTERNAL, as a reply that does
// not decode. While <dir>/hold_read exists, a read creates <dir>/reading and
// waits, up to 10 s, so a test can keep the session busy (#1004); while
// <dir>/hold_call exists, a call writes its device to <dir>/calling and waits
// the same way, so a test can keep a call running (#1165). While
// <dir>/silent exists, it answers no read, no call and no GetHealth (#986).
// With `--slow-ready-when <path>`, while that file exists it waits 6 s before
// answering WaitReady, so a test can hold a restart in flight (#557);
// `--ready-delay-ms <n>` makes that wait n ms instead, and without
// `--slow-ready-when` every WaitReady waits n ms. `--list-delay-ms <n>` waits
// n ms before answering ListDevices, under the same `--slow-ready-when` gate.
// `--hello-delay-ms <n>` waits n ms before answering Hello, and
// `--hint-to <path>` writes each WaitReady's max_wait_ms_hint there (#556), and
// `--hello-to <path>` writes the Hello's client_version there (#545).
// With `--pid-dir <dir>` it creates an
// empty file named for its process ID in <dir> when it starts, so a test can
// tell its launches apart and watch each one.
// On POSIX, with `--close-stdin-after-hello`, or `--close-stdin-when <path>` once
// that file exists, it closes its stdin before answering the request in hand
// and then stays alive for 10 s without reading: a provider whose read end is
// gone, so the runtime's next write to it finds no reader (#549). With
// `--sigpipe-to <path>` it writes "ignored" or "default" there, for the SIGPIPE
// disposition it started with. With `--sensor-unless <path>` it lists sensor0,
// whose polled bool `ok` reads true, unless that file exists when it starts, so
// a restart can drop a device the runtime was polling (#801). With
// `--fail-calls`, every Call fails FAILED_PRECONDITION "<device>/<function>
// refused" and every ReadSignals UNAVAILABLE "<device> did not answer" (#950);
// with `--bare-calls`, every Call gets an OK reply with no call field; with
// `--async-calls`, every Call gets an OK reply with operation_id "op-7", as a
// provider still running it would send (#1059). With `--log-requests <file>`
// it appends a line to <file> for every request it answers, in the order it
// answers them: "read <device>" or "call <device>/<function_id>" (#1117).
// With `--min-interval-ms <n>`, motor0's set_pwm declares that interval.
// With `--log-tag <tag>`, each line of that log starts with "<tag> ", so two
// launches writing one log can be told apart; with `--no-set-pwm-if <path>`,
// motor0 lists no set_pwm if that file exists when it starts, so a restart can
// drop a function; with `--renumber-set-pwm-if <path>`, set_pwm is function 7
// instead of 1 if that file exists when it starts (#1131). With
// `--slow-health-when <path>`, a GetHealth that finds that file creates
// <path>.waiting and answers once the file is gone, or after 10 s (#824). With
// `--count-health <path>` it appends a line to <path> for each GetHealth, and
// with `--undescribed` it lists broken0, whose DescribeDevice fails. With
// `--fail-health-when <path>`, every GetHealth fails while that file exists.
// `--no-hint-if <path>` is --stop-chain-no-hint if that file exists when it
// starts, so a restart can add a hint (#1173). With `--watchdog-from <path>`
// the health of sensor0 has what that file holds as watchdog_timeout_ms, and no
// such metric while it is empty or missing (#1234).

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#else
#include <unistd.h>

#include <csignal>
#endif

#include "anolis/deviceprovider/v1/envelope.pb.h"
#include "anolis/deviceprovider/v1/health.pb.h"
#include "anolis/deviceprovider/v1/status.pb.h"
#include "anolis/deviceprovider/v1/telemetry.pb.h"
#include "anolis/deviceprovider/v1/types.pb.h"
#include "anolis/deviceprovider/v1/value.pb.h"

namespace {

namespace adpp = anolis::deviceprovider::v1;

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

bool read_request(adpp::Request &request) {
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

void write_response(const adpp::Response &response) {
    std::string bytes;
    response.SerializeToString(&bytes);
    const auto len = encode_le32(static_cast<uint32_t>(bytes.size()));
    std::cout.write(reinterpret_cast<const char *>(len.data()), static_cast<std::streamsize>(len.size()));
    std::cout.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    std::cout.flush();
}

const std::array<const char *, 3> kMissing = {"rlht0", "dcmt0", "dcmt1"};

// The test replaces these files by rename, and on Windows an open that lands
// mid-rename fails. Retrying for up to 50 ms hides the swap; a file removed for
// good still reads empty.
std::string read_word(const std::filesystem::path &path) {
    std::string word;
    for (int attempt = 0; attempt < 10 && word.empty(); ++attempt) {
        if (attempt > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::ifstream(path) >> word;
    }
    return word;
}

// Whether the test has created `path`. On Windows the check fails while the
// test renames the file into place, so it is retried for up to 50 ms like
// read_word, and a check that keeps failing counts as present: the test only
// ever creates these files (#605). Never throws, so it cannot end the helper.
bool marker_present(const std::filesystem::path &path) {
    std::error_code ec;
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (attempt > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ec.clear();
        const bool present = std::filesystem::exists(path, ec);
        if (!ec) {
            return present;
        }
    }
    return true;
}

// "1" true, "0" false, "stale" with stale quality; "0u" false with quality left
// unset (UNSPECIFIED), "0x" false with a quality no enum value names (#526);
// anything else a FAULT false.
void set_bool_reading(adpp::SignalValue *value, const std::string &signal_id, const std::string &word) {
    value->set_signal_id(signal_id);
    value->mutable_value()->set_type(adpp::VALUE_TYPE_BOOL);
    value->mutable_value()->set_bool_value(word == "1");
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(now);
    value->mutable_timestamp()->set_seconds(seconds.count());
    value->mutable_timestamp()->set_nanos(
        static_cast<int32_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - seconds).count()));
    if (word == "0u") {
        return;
    }
    if (word == "0x") {
        // A quality no enum value names is the point of this word.
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
        value->set_quality(static_cast<adpp::SignalValue_Quality>(99));
        return;
    }
    value->set_quality(word == "1" || word == "0" ? adpp::SignalValue_Quality_QUALITY_OK
                       : word == "stale"          ? adpp::SignalValue_Quality_QUALITY_STALE
                                                  : adpp::SignalValue_Quality_QUALITY_FAULT);
}

}  // namespace

int main(int argc, char **argv) {
#ifdef _WIN32
    // Protobuf framing is binary; text mode can corrupt bytes (e.g., 0x1A EOF).
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    std::string exit_when;
    std::string slow_ready_when;
    int ready_delay_ms = 6000;
    bool ready_delay_given = false;
    int hello_delay_ms = 0;
    int list_delay_ms = 0;
    std::string hint_to;
    std::string hello_to;
    std::string pid_dir;
    bool mixed = false;
    bool allowed_values = false;
    bool heater = false;
    bool duty = false;  // --duty: heater0 also has set_duty, a uint64 argument
    std::string stop_chain_dir;
    bool stop_chain_actuating = false;
    bool stop_chain_no_hint = false;
    bool stop_chain_estop = false;
    bool close_stdin_after_hello = false;
    std::string close_stdin_when;
    std::string sigpipe_to;
    bool sensor = false;
    bool fail_calls = false;
    bool bare_calls = false;
    bool async_calls = false;
    std::string log_requests;
    std::string log_tag;
    std::string no_set_pwm_if;
    std::string renumber_set_pwm_if;
    std::uint32_t min_interval_ms = 0;
    bool fail_health = false;
    std::string slow_health_when;
    std::string count_health;
    bool undescribed = false;
    std::string fail_health_when;
    std::string watchdog_from;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--exit-when" && i + 1 < argc) {
            exit_when = argv[i + 1];
        } else if (std::string(argv[i]) == "--slow-ready-when" && i + 1 < argc) {
            slow_ready_when = argv[i + 1];
        } else if (std::string(argv[i]) == "--ready-delay-ms" && i + 1 < argc) {
            ready_delay_ms = std::stoi(argv[i + 1]);
            ready_delay_given = true;
        } else if (std::string(argv[i]) == "--hello-delay-ms" && i + 1 < argc) {
            hello_delay_ms = std::stoi(argv[i + 1]);
        } else if (std::string(argv[i]) == "--list-delay-ms" && i + 1 < argc) {
            list_delay_ms = std::stoi(argv[i + 1]);
        } else if (std::string(argv[i]) == "--hint-to" && i + 1 < argc) {
            hint_to = argv[i + 1];
        } else if (std::string(argv[i]) == "--hello-to" && i + 1 < argc) {
            hello_to = argv[i + 1];
        } else if (std::string(argv[i]) == "--pid-dir" && i + 1 < argc) {
            pid_dir = argv[i + 1];
        } else if (std::string(argv[i]) == "--mixed") {
            mixed = true;
        } else if (std::string(argv[i]) == "--allowed-values") {
            allowed_values = true;
        } else if (std::string(argv[i]) == "--heater") {
            heater = true;
        } else if (std::string(argv[i]) == "--duty") {
            duty = true;
        } else if (std::string(argv[i]) == "--stop-chain" && i + 1 < argc) {
            stop_chain_dir = argv[i + 1];
        } else if (std::string(argv[i]) == "--stop-chain-actuating") {
            stop_chain_actuating = true;
        } else if (std::string(argv[i]) == "--stop-chain-no-hint") {
            stop_chain_no_hint = true;
        } else if (std::string(argv[i]) == "--no-hint-if" && i + 1 < argc) {
            stop_chain_no_hint = marker_present(argv[i + 1]);
        } else if (std::string(argv[i]) == "--stop-chain-estop") {
            stop_chain_estop = true;
        } else if (std::string(argv[i]) == "--close-stdin-after-hello") {
            close_stdin_after_hello = true;
        } else if (std::string(argv[i]) == "--close-stdin-when" && i + 1 < argc) {
            close_stdin_when = argv[i + 1];
        } else if (std::string(argv[i]) == "--sigpipe-to" && i + 1 < argc) {
            sigpipe_to = argv[i + 1];
        } else if (std::string(argv[i]) == "--fail-calls") {
            fail_calls = true;
        } else if (std::string(argv[i]) == "--bare-calls") {
            bare_calls = true;
        } else if (std::string(argv[i]) == "--log-requests" && i + 1 < argc) {
            log_requests = argv[i + 1];
        } else if (std::string(argv[i]) == "--log-tag" && i + 1 < argc) {
            log_tag = argv[i + 1];
        } else if (std::string(argv[i]) == "--renumber-set-pwm-if" && i + 1 < argc) {
            renumber_set_pwm_if = argv[i + 1];
        } else if (std::string(argv[i]) == "--no-set-pwm-if" && i + 1 < argc) {
            no_set_pwm_if = argv[i + 1];
        } else if (std::string(argv[i]) == "--min-interval-ms" && i + 1 < argc) {
            min_interval_ms = static_cast<std::uint32_t>(std::stoul(argv[i + 1]));
        } else if (std::string(argv[i]) == "--async-calls") {
            async_calls = true;
        } else if (std::string(argv[i]) == "--fail-health") {
            fail_health = true;
        } else if (std::string(argv[i]) == "--count-health" && i + 1 < argc) {
            count_health = argv[i + 1];
        } else if (std::string(argv[i]) == "--fail-health-when" && i + 1 < argc) {
            fail_health_when = argv[i + 1];
        } else if (std::string(argv[i]) == "--watchdog-from" && i + 1 < argc) {
            watchdog_from = argv[i + 1];
        } else if (std::string(argv[i]) == "--undescribed") {
            undescribed = true;
        } else if (std::string(argv[i]) == "--slow-health-when" && i + 1 < argc) {
            slow_health_when = argv[i + 1];
        } else if (std::string(argv[i]) == "--sensor-unless" && i + 1 < argc) {
            sensor = !marker_present(argv[i + 1]);
        }
    }
    const bool without_set_pwm = !no_set_pwm_if.empty() && marker_present(no_set_pwm_if);
    const int set_pwm_id = !renumber_set_pwm_if.empty() && marker_present(renumber_set_pwm_if) ? 7 : 1;
#ifndef _WIN32
    if (!sigpipe_to.empty()) {
        struct sigaction current {};
        sigaction(SIGPIPE, nullptr, &current);
        std::ofstream(sigpipe_to) << (current.sa_handler == SIG_IGN ? "ignored" : "default");
    }
#endif
    // An exception that ends the helper says what it was on stderr, which
    // MSVC's runtime does not do by itself (#605).
    std::set_terminate([] {
        if (const std::exception_ptr error = std::current_exception()) {
            try {
                std::rethrow_exception(error);
            } catch (const std::exception &e) {
                std::cerr << "empty_inventory_provider: terminated by " << e.what() << std::endl;
            } catch (...) {
                std::cerr << "empty_inventory_provider: terminated by a non-standard exception" << std::endl;
            }
        }
        std::abort();
    });
    if (!pid_dir.empty()) {
#ifdef _WIN32
        const int pid = _getpid();
#else
        const int pid = static_cast<int>(getpid());
#endif
        std::ofstream(std::filesystem::path(pid_dir) / std::to_string(pid)).flush();
    }
    if (!exit_when.empty()) {
        // A provider with no devices gets no requests between health checks,
        // so the trigger is watched on its own thread rather than per request.
        std::thread([exit_when] {
            while (true) {
                std::error_code ec;
                if (std::filesystem::remove(exit_when, ec)) {
                    std::_Exit(0);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }).detach();
    }

    adpp::Request request;
    while (read_request(request)) {
        if (!log_requests.empty() && (request.has_read_signals() || request.has_call())) {
            std::ofstream log(log_requests, std::ios::app);
            if (!log_tag.empty()) {
                log << log_tag << " ";
            }
            if (request.has_read_signals()) {
                log << "read " << request.read_signals().device_id() << "\n";
            } else {
                log << "call " << request.call().device_id() << "/" << request.call().function_id() << "\n";
            }
        }
        if (!stop_chain_dir.empty() && std::filesystem::exists(std::filesystem::path(stop_chain_dir) / "silent") &&
            (request.has_read_signals() || request.has_call() || request.has_get_health())) {
            continue;
        }
        adpp::Response response;
        response.set_request_id(request.request_id());
        response.mutable_status()->set_code(adpp::Status_Code_CODE_OK);
        if (request.has_get_health() && !count_health.empty()) {
            std::ofstream(count_health, std::ios::app) << "health\n";
        }
        if (request.has_get_health() && !slow_health_when.empty() && marker_present(slow_health_when)) {
            const std::filesystem::path waiting(slow_health_when + ".waiting");
            std::ofstream(waiting) << "1";
            for (int i = 0; i < 1000 && marker_present(slow_health_when); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            std::error_code ec;
            std::filesystem::remove(waiting, ec);
        }
        if (request.has_get_health() &&
            (fail_health || (!fail_health_when.empty() && marker_present(fail_health_when)))) {
            // Every health read fails, as one that times out does (#995).
            response.mutable_status()->set_code(adpp::Status_Code_CODE_UNAVAILABLE);
            response.mutable_status()->set_message("health is not available");
        } else if (bare_calls && request.has_call()) {
            // An OK envelope with no call in it.
        } else if (async_calls && request.has_call()) {
            // Accepted and still running.
            response.mutable_call()->set_device_id(request.call().device_id());
            response.mutable_call()->set_operation_id("op-7");
        } else if (fail_calls && (request.has_call() || request.has_read_signals())) {
            // Each failure names its own request, so a test can tell whose
            // error a caller reports (#950).
            if (request.has_call()) {
                response.mutable_status()->set_code(adpp::Status_Code_CODE_FAILED_PRECONDITION);
                response.mutable_status()->set_message(request.call().device_id() + "/" +
                                                       request.call().function_name() + " refused");
            } else {
                response.mutable_status()->set_code(adpp::Status_Code_CODE_UNAVAILABLE);
                response.mutable_status()->set_message(request.read_signals().device_id() + " did not answer");
            }
        } else if (request.has_hello()) {
            if (!hello_to.empty()) {
                std::ofstream(hello_to) << request.hello().client_version();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(hello_delay_ms));
            auto *hello = response.mutable_hello();
            hello->set_protocol_version("v1");
            hello->set_provider_name("empty-inventory-helper");
            hello->set_provider_version("0.0.1");
            (*hello->mutable_metadata())["supports_wait_ready"] = "true";
        } else if (request.has_wait_ready()) {
            if (!hint_to.empty()) {
                std::ofstream(hint_to) << request.wait_ready().max_wait_ms_hint();
            }
            std::error_code ec;
            if (slow_ready_when.empty() ? ready_delay_given : std::filesystem::exists(slow_ready_when, ec)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(ready_delay_ms));
            }
            (*response.mutable_wait_ready()->mutable_diagnostics())["device_count"] = "0";
        } else if (request.has_list_devices()) {
            std::error_code ec;
            if (slow_ready_when.empty() || std::filesystem::exists(slow_ready_when, ec)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(list_delay_ms));
            }
            auto *list = response.mutable_list_devices();
            if (mixed) {
                list->add_devices()->set_device_id("rlht1");
            }
            if (undescribed) {
                list->add_devices()->set_device_id("broken0");
            }
            if (allowed_values) {
                list->add_devices()->set_device_id("dcmt3");
            }
            if (heater) {
                list->add_devices()->set_device_id("heater0");
            }
            if (sensor) {
                list->add_devices()->set_device_id("sensor0");
            }
            if (!stop_chain_dir.empty()) {
                list->add_devices()->set_device_id("gpio0");
                list->add_devices()->set_device_id("motor0");
            }
        } else if (mixed && request.has_describe_device() && request.describe_device().device_id() == "rlht1") {
            auto *describe = response.mutable_describe_device();
            describe->mutable_device()->set_device_id("rlht1");
            auto *fn = describe->mutable_capabilities()->add_functions();
            fn->set_name("set_power");
            fn->set_function_id(1);
        } else if (allowed_values && request.has_describe_device() &&
                   request.describe_device().device_id() == "dcmt3") {
            auto *describe = response.mutable_describe_device();
            describe->mutable_device()->set_device_id("dcmt3");
            auto *fn = describe->mutable_capabilities()->add_functions();
            fn->set_name("set_mode");
            fn->set_function_id(3);
            fn->mutable_policy()->set_category(adpp::FunctionPolicy_Category_CATEGORY_CONFIG);
            auto *mode = fn->add_args();
            mode->set_name("mode");
            mode->set_type(adpp::VALUE_TYPE_STRING);
            mode->set_required(true);
            mode->add_allowed_values("open_loop");
            mode->add_allowed_values("closed_speed");
        } else if (heater && request.has_describe_device() && request.describe_device().device_id() == "heater0") {
            auto *describe = response.mutable_describe_device();
            describe->mutable_device()->set_device_id("heater0");
            auto *fn = describe->mutable_capabilities()->add_functions();
            fn->set_name("set_pwm");
            fn->set_function_id(1);
            fn->mutable_policy()->set_category(adpp::FunctionPolicy_Category_CATEGORY_ACTUATE);
            auto *pwm = fn->add_args();
            pwm->set_name("pwm");
            pwm->set_type(adpp::VALUE_TYPE_INT64);
            pwm->set_required(true);
            pwm->set_min_int64(0);
            pwm->set_max_int64(100);
            // A uint64 argument, which a config integer reaches by coercion.
            if (duty) {
                auto *duty_fn = describe->mutable_capabilities()->add_functions();
                duty_fn->set_name("set_duty");
                duty_fn->set_function_id(2);
                duty_fn->mutable_policy()->set_category(adpp::FunctionPolicy_Category_CATEGORY_ACTUATE);
                auto *duty_arg = duty_fn->add_args();
                duty_arg->set_name("duty");
                duty_arg->set_type(adpp::VALUE_TYPE_UINT64);
                duty_arg->set_required(true);
            }
        } else if (!stop_chain_dir.empty() && request.has_describe_device() &&
                   (request.describe_device().device_id() == "gpio0" ||
                    request.describe_device().device_id() == "motor0")) {
            const std::string id = request.describe_device().device_id();
            auto *describe = response.mutable_describe_device();
            describe->mutable_device()->set_device_id(id);
            auto *caps = describe->mutable_capabilities();
            if (id == "gpio0") {
                auto *signal = caps->add_signals();
                signal->set_signal_id("chain_open");
                signal->set_value_type(adpp::VALUE_TYPE_BOOL);
                if (!stop_chain_no_hint) {
                    signal->set_poll_hint_hz(10.0);  // only hinted signals are polled
                }
            }
            if (id == "motor0" && stop_chain_estop) {
                auto *signal = caps->add_signals();
                signal->set_signal_id("estop");
                signal->set_value_type(adpp::VALUE_TYPE_BOOL);
                signal->set_poll_hint_hz(10.0);
            }
            if ((id == "motor0" || stop_chain_actuating) && !without_set_pwm) {
                auto *fn = caps->add_functions();
                fn->set_name("set_pwm");
                fn->set_function_id(set_pwm_id);
                fn->mutable_policy()->set_category(adpp::FunctionPolicy_Category_CATEGORY_ACTUATE);
                fn->mutable_policy()->set_min_interval_ms(min_interval_ms);
                auto *pwm = fn->add_args();  // numeric, so the zero rung can drive it
                pwm->set_name("pwm");
                pwm->set_type(adpp::VALUE_TYPE_INT64);
                pwm->set_required(true);
            }
        } else if (sensor && request.has_describe_device() && request.describe_device().device_id() == "sensor0") {
            auto *describe = response.mutable_describe_device();
            describe->mutable_device()->set_device_id("sensor0");
            auto *signal = describe->mutable_capabilities()->add_signals();
            signal->set_signal_id("ok");
            signal->set_value_type(adpp::VALUE_TYPE_BOOL);
            signal->set_poll_hint_hz(10.0);  // only hinted signals are polled
        } else if (sensor && request.has_read_signals() && request.read_signals().device_id() == "sensor0") {
            auto *read = response.mutable_read_signals();
            read->set_device_id("sensor0");
            set_bool_reading(read->add_values(), "ok", "1");
        } else if (!stop_chain_dir.empty() && request.has_read_signals()) {
            auto *read = response.mutable_read_signals();
            read->set_device_id(request.read_signals().device_id());
            const std::filesystem::path dir(stop_chain_dir);
            if (marker_present(dir / "hold_read")) {
                std::ofstream(dir / "reading") << "1";
                for (int i = 0; i < 1000 && marker_present(dir / "hold_read"); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }
            if (request.read_signals().device_id() == "gpio0") {
                set_bool_reading(read->add_values(), "chain_open", read_word(dir / "chain"));
            } else if (request.read_signals().device_id() == "motor0" && stop_chain_estop) {
                const bool off = marker_present(dir / "motor0_off");
                if (off && read_word(dir / "motor0_off") == "stale") {
                    set_bool_reading(read->add_values(), "estop", "stale");
                } else if (off && read_word(dir / "motor0_off") == "internal") {
                    // Answered, but with a reply that does not decode (#679).
                    response.mutable_status()->set_code(adpp::Status_Code_CODE_INTERNAL);
                    response.mutable_status()->set_message("motor0 frame decode error");
                    response.clear_read_signals();
                } else if (off) {
                    response.mutable_status()->set_code(adpp::Status_Code_CODE_UNAVAILABLE);
                    response.mutable_status()->set_message("motor0 did not answer");
                    response.clear_read_signals();
                } else {
                    set_bool_reading(read->add_values(), "estop", read_word(dir / "estop"));
                }
            }
        } else if (!stop_chain_dir.empty() && request.has_call()) {
            const std::filesystem::path dir(stop_chain_dir);
            if (marker_present(dir / "hold_call")) {
                std::ofstream(dir / "calling") << request.call().device_id();
                for (int i = 0; i < 1000 && marker_present(dir / "hold_call"); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }
            std::ofstream(dir / "calls", std::ios::app)
                << request.call().device_id() << "/" << request.call().function_id() << "\n";
            response.mutable_call();
        } else if ((allowed_values || heater) && request.has_call()) {
            response.mutable_call();
        } else if (request.has_get_health()) {
            auto *health = response.mutable_get_health();
            health->mutable_provider()->set_state(adpp::ProviderHealth::STATE_OK);
            for (const char *id : kMissing) {
                auto *device = health->add_devices();
                device->set_device_id(id);
                device->set_state(adpp::DeviceHealth::STATE_UNREACHABLE);
                device->set_message(std::string("probe failed (version_read_failed): ") + id + " did not answer");
            }
            if (mixed) {
                auto *listed = health->add_devices();
                listed->set_device_id("rlht1");
                listed->set_state(adpp::DeviceHealth::STATE_UNREACHABLE);
                auto *ok = health->add_devices();
                ok->set_device_id("dcmt2");
                ok->set_state(adpp::DeviceHealth::STATE_OK);
            }
            if (!stop_chain_dir.empty()) {
                for (const char *id : {"gpio0", "motor0"}) {
                    auto *device = health->add_devices();
                    device->set_device_id(id);
                    device->set_state(adpp::DeviceHealth::STATE_OK);
                }
            }
            if (const std::string watchdog_ms = sensor && !watchdog_from.empty() ? read_word(watchdog_from) : "";
                !watchdog_ms.empty()) {
                auto *sensor_device = health->add_devices();
                sensor_device->set_device_id("sensor0");
                sensor_device->set_state(adpp::DeviceHealth::STATE_OK);
                (*sensor_device->mutable_metrics())["watchdog_timeout_ms"] = watchdog_ms;
            }
            if (allowed_values) {
                auto *enum_device = health->add_devices();
                enum_device->set_device_id("dcmt3");
                enum_device->set_state(adpp::DeviceHealth::STATE_OK);
            }
            if (heater) {
                auto *heater_device = health->add_devices();
                heater_device->set_device_id("heater0");
                heater_device->set_state(adpp::DeviceHealth::STATE_OK);
            }
        } else {
            response.mutable_status()->set_code(adpp::Status_Code_CODE_NOT_FOUND);
            response.mutable_status()->set_message("no such device");
        }
        bool stdin_closed = false;
#ifndef _WIN32
        if ((close_stdin_after_hello && request.has_hello()) ||
            (!close_stdin_when.empty() && marker_present(close_stdin_when))) {
            // Before answering, so the runtime's next write is sure to find it closed.
            close(STDIN_FILENO);
            stdin_closed = true;
        }
#endif
        write_response(response);
        if (stdin_closed) {
            std::this_thread::sleep_for(std::chrono::seconds(10));
            return 0;
        }
    }
    return 0;
}
