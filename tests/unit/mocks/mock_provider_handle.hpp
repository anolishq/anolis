#pragma once
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "protocol.pb.h"
#include "provider/i_provider_handle.hpp"

namespace anolis::tests {

using namespace anolis;
using namespace testing;
using ProtoValue = anolis::deviceprovider::v1::Value;
using Device = anolis::deviceprovider::v1::Device;
using DescribeDeviceResponse = anolis::deviceprovider::v1::DescribeDeviceResponse;
using ReadSignalsResponse = anolis::deviceprovider::v1::ReadSignalsResponse;
using CallResponse = anolis::deviceprovider::v1::CallResponse;
using GetHealthResponse = anolis::deviceprovider::v1::GetHealthResponse;
using ValueMap = std::map<std::string, ProtoValue>;

class MockProviderHandle : public provider::IProviderHandle {
public:
    MOCK_METHOD(bool, start, (), (override));
    MOCK_METHOD(bool, is_available, (), (const, override));
    MOCK_METHOD(bool, stop, (), (override));

    MOCK_METHOD(bool, hello, (anolis::deviceprovider::v1::HelloResponse &), (override));
    MOCK_METHOD(bool, list_devices, (std::vector<Device> &), (override));
    MOCK_METHOD(bool, describe_device, (const std::string &, DescribeDeviceResponse &), (override));
    MOCK_METHOD(bool, read_signals,
                (const std::string &, const std::vector<std::string> &, ReadSignalsResponse &,
                 anolis::deviceprovider::v1::Status_Code &),
                (override));
    MOCK_METHOD(bool, call, (const std::string &, uint32_t, const std::string &, const ValueMap &, CallResponse &),
                (override));
    MOCK_METHOD(bool, get_health, (GetHealthResponse &), (override));

    // Not a mock method, so strict mocks need no expectation for it: records
    // the wait, gives up while `session_busy` is set, and otherwise calls the
    // mocked get_health, so a test that stubs get_health covers both (#411).
    bool try_get_health(GetHealthResponse &response, std::chrono::milliseconds max_wait) override {
        last_try_wait = max_wait;
        return !session_busy && get_health(response);
    }
    bool session_busy = false;
    std::optional<std::chrono::milliseconds> last_try_wait;

    // Not mock methods either: each calls the mocked overload and, when it
    // fails, reports `own_failure` if a test set one, or else the shared
    // last_status_code()/last_error(), as the interface's default does. A test
    // that sets the shared fields to another exchange's failure and
    // `own_failure` to this one's sees which the caller reports (#950).
    std::optional<provider::ExchangeError> own_failure;
    bool read_signals(const std::string &device_id, const std::vector<std::string> &signal_ids,
                      ReadSignalsResponse &response, provider::ExchangeError &error) override {
        const bool ok = read_signals(device_id, signal_ids, response, error.code);
        if (!ok) {
            if (own_failure) {
                error = *own_failure;
            } else {
                error.message = last_error();
            }
        }
        return ok;
    }
    bool call(const std::string &device_id, uint32_t function_id, const std::string &function_name,
              const ValueMap &args, CallResponse &response, provider::ExchangeError &error,
              const provider::DispatchCheck &may_dispatch) override {
        if (while_waiting_for_session) {
            while_waiting_for_session();
        }
        if (!may_dispatch()) {
            return false;
        }
        const bool ok = call(device_id, function_id, function_name, args, response);
        if (!ok) {
            if (own_failure) {
                error = *own_failure;
            } else {
                error.code = last_status_code();
                error.message = last_error();
            }
        }
        return ok;
    }

    // Run while a call waits its turn behind another exchange, before its last
    // check, so a test can change what allowed it (#1004).
    std::function<void()> while_waiting_for_session;

    MOCK_METHOD(std::string, last_error, (), (const, override));
    MOCK_METHOD(anolis::deviceprovider::v1::Status_Code, last_status_code, (), (const, override));
    MOCK_METHOD(const std::string &, provider_id, (), (const, override));

    // Helper to store/return ID reference
    std::string _id = "sim0";
    std::string _err = "";
};

}  // namespace anolis::tests
