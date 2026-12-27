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
#include "provider/device_codec.hpp"
#include "provider/health_codec.hpp"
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
    MOCK_METHOD(bool, is_available, (), (const, override));
    MOCK_METHOD(bool, stop, (), (override));

    // Started: the runtime builds its own ProviderHandle to start; a mock is
    // put in the registry already running.
    provider::Result<provider::Handshake> start(std::optional<std::chrono::milliseconds>) override {
        return provider::Handshake{};
    }

    // Discovery is mocked in the provider's own terms, as a provider answers
    // it, and converted by the codec ProviderHandle uses (#1101). A failure
    // reports last_error() and no code, as discovery read only that field.
    MOCK_METHOD(bool, list_devices, (std::vector<Device> &));
    MOCK_METHOD(bool, describe_device, (const std::string &, DescribeDeviceResponse &));
    provider::Result<std::vector<std::string>> list_devices() override {
        std::vector<Device> devices;
        if (!list_devices(devices)) {
            return provider::ExchangeError{values::Status::Unspecified, last_error()};
        }
        std::vector<std::string> ids;
        for (const auto &device : devices) {
            ids.push_back(device.device_id());
        }
        return ids;
    }
    provider::Result<provider::DescribedDevice> describe_device(const std::string &device_id) override {
        DescribeDeviceResponse response;
        if (!describe_device(device_id, response)) {
            return provider::ExchangeError{values::Status::Unspecified, last_error()};
        }
        return provider::to_described_device(response);
    }
    MOCK_METHOD(bool, read_signals,
                (const std::string &, const std::vector<std::string> &, ReadSignalsResponse &,
                 anolis::deviceprovider::v1::Status_Code &),
                (override));
    MOCK_METHOD(bool, call, (const std::string &, uint32_t, const std::string &, const ValueMap &, CallResponse &),
                (override));
    // Health is mocked in the provider's own terms too, and converted by the
    // codec ProviderHandle uses (#1101).
    MOCK_METHOD(bool, get_health, (GetHealthResponse &));

    // Not a mock method, so strict mocks need no expectation for it: with a
    // wait, records it and gives up while `session_busy` is set; otherwise
    // calls the mocked get_health, so a test that stubs get_health covers both
    // (#411).
    provider::Result<provider::ProviderReport> health(std::optional<std::chrono::milliseconds> max_wait) override {
        if (max_wait) {
            last_try_wait = *max_wait;
            if (session_busy) {
                return provider::ExchangeError{values::Status::DeadlineExceeded, {}};
            }
        }
        GetHealthResponse response;
        if (!get_health(response)) {
            return provider::ExchangeError{values::Status::Unspecified, {}};
        }
        return provider::to_provider_report(response);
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
        anolis::deviceprovider::v1::Status_Code code = anolis::deviceprovider::v1::Status_Code_CODE_OK;
        const bool ok = read_signals(device_id, signal_ids, response, code);
        error.code = provider::to_status(code);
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
                error.code = provider::to_status(last_status_code());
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
