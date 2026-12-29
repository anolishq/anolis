#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "mocks/mock_provider_handle.hpp"
#include "registry/device_registry.hpp"
#include "registry/provider_registry.hpp"

using namespace anolis;
using namespace testing;
using namespace anolis::tests;

namespace {

// Waits until `done` holds or thirty seconds pass.
template <typename Pred>
bool wait_for(Pred done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!done() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
}

}  // namespace

class DeviceRegistryConcurrencyTest : public Test {
protected:
    void SetUp() override { registry = std::make_unique<registry::DeviceRegistry>(); }

    // Helper: Create a mock provider that returns 3 test devices
    std::shared_ptr<MockProviderHandle> create_mock_provider_with_devices(const std::string &provider_id) {
        auto mock = std::make_shared<StrictMock<MockProviderHandle>>();
        mock->_id = provider_id;

        // Setup ListDevices response
        EXPECT_CALL(*mock, list_devices(_)).WillRepeatedly(Invoke([](std::vector<Device> &devices) {
            Device dev0, dev1, dev2;
            dev0.set_device_id("device0");
            dev0.set_label("Test Device 0");
            dev1.set_device_id("device1");
            dev1.set_label("Test Device 1");
            dev2.set_device_id("device2");
            dev2.set_label("Test Device 2");
            devices.push_back(dev0);
            devices.push_back(dev1);
            devices.push_back(dev2);
            return true;
        }));

        // Setup DescribeDevice responses for each device
        EXPECT_CALL(*mock, describe_device(_, _))
            .WillRepeatedly([](const std::string &device_id, DescribeDeviceResponse &response) {
                auto *device = response.mutable_device();
                device->set_device_id(device_id);
                device->set_label("Test Device " + device_id);

                // Add capabilities
                auto *caps = response.mutable_capabilities();

                // Add one signal
                auto *signal = caps->add_signals();
                signal->set_signal_id("temp");
                signal->set_value_type(deviceprovider::v1::VALUE_TYPE_DOUBLE);
                signal->set_poll_hint_hz(1.0);

                // Add one function
                auto *function = caps->add_functions();
                function->set_function_id(1);
                function->set_name("reset");

                return true;
            });

        return mock;
    }

    // Helper: Populate registry with test devices
    void populate_registry(const std::string &provider_id) {
        auto mock = create_mock_provider_with_devices(provider_id);
        size_t count_before = registry->device_count();
        ASSERT_TRUE(registry->discover_provider(provider_id, *mock));
        EXPECT_EQ(registry->device_count(), count_before + 3);  // Verify 3 devices added
    }

    std::unique_ptr<registry::DeviceRegistry> registry;
};

// ============================================================================
// Replacement Semantics Tests (used by two-phase restart flow)
// ============================================================================

TEST_F(DeviceRegistryConcurrencyTest, DiscoverProviderWithReplaceExistingReplacesProviderInventory) {
    populate_registry("sim0");
    ASSERT_EQ(registry->device_count(), 3u);

    auto mock = std::make_shared<StrictMock<MockProviderHandle>>();
    EXPECT_CALL(*mock, list_devices(_)).WillOnce(Invoke([](std::vector<Device> &devices) {
        Device dev;
        dev.set_device_id("replacement0");
        dev.set_label("Replacement Device");
        devices.push_back(dev);
        return true;
    }));
    EXPECT_CALL(*mock, describe_device("replacement0", _))
        .WillOnce(Invoke([](const std::string &, DescribeDeviceResponse &response) {
            auto *device = response.mutable_device();
            device->set_device_id("replacement0");
            device->set_label("Replacement Device");

            auto *caps = response.mutable_capabilities();
            auto *signal = caps->add_signals();
            signal->set_signal_id("temp");
            signal->set_value_type(deviceprovider::v1::VALUE_TYPE_DOUBLE);
            signal->set_poll_hint_hz(1.0);

            auto *function = caps->add_functions();
            function->set_function_id(1);
            function->set_name("reset");
            return true;
        }));

    ASSERT_TRUE(registry->discover_provider("sim0", *mock, true));
    EXPECT_EQ(registry->device_count(), 1u);
    EXPECT_FALSE(registry->get_device_copy("sim0", "device0").has_value());

    auto replacement = registry->get_device_copy("sim0", "replacement0");
    ASSERT_TRUE(replacement.has_value());
    EXPECT_EQ(replacement->provider_id, "sim0");
}

TEST_F(DeviceRegistryConcurrencyTest, DiscoverProviderReplaceFailureKeepsPreviousInventory) {
    populate_registry("sim0");
    ASSERT_EQ(registry->device_count(), 3u);
    ASSERT_TRUE(registry->get_device_copy("sim0", "device0").has_value());

    auto mock = std::make_shared<StrictMock<MockProviderHandle>>();
    mock->_err = "transport closed";

    // Only a failed ListDevices fails discovery; a listing none of whose
    // devices describe is an empty inventory (anolishq/anolis#461).
    EXPECT_CALL(*mock, list_devices(_)).WillOnce(Invoke([](std::vector<Device> &devices) {
        Device dev;
        dev.set_device_id("replacement0");
        devices.push_back(dev);
        return false;
    }));
    EXPECT_CALL(*mock, last_error()).WillOnce(ReturnPointee(&mock->_err));

    ASSERT_FALSE(registry->discover_provider("sim0", *mock, true));
    EXPECT_NE(registry->last_error().find("transport closed"), std::string::npos) << registry->last_error();

    // Replacement discovery failure must not mutate existing inventory.
    EXPECT_EQ(registry->device_count(), 3u);
    EXPECT_TRUE(registry->get_device_copy("sim0", "device0").has_value());
    EXPECT_FALSE(registry->get_device_copy("sim0", "replacement0").has_value());
}

// ============================================================================
// Capability Ingestion Tests
// ============================================================================

TEST_F(DeviceRegistryConcurrencyTest, DiscoverProviderKeepsSignalUnitAndDescription) {
    auto mock = std::make_shared<StrictMock<MockProviderHandle>>();
    EXPECT_CALL(*mock, list_devices(_)).WillOnce(Invoke([](std::vector<Device> &devices) {
        Device dev;
        dev.set_device_id("sensor0");
        devices.push_back(dev);
        return true;
    }));
    EXPECT_CALL(*mock, describe_device("sensor0", _))
        .WillOnce(Invoke([](const std::string &, DescribeDeviceResponse &response) {
            response.mutable_device()->set_device_id("sensor0");
            auto *caps = response.mutable_capabilities();

            auto *described = caps->add_signals();
            described->set_signal_id("temp");
            described->set_value_type(deviceprovider::v1::VALUE_TYPE_DOUBLE);
            described->set_unit("C");
            described->set_description("Process temperature");

            auto *bare = caps->add_signals();
            bare->set_signal_id("count");
            bare->set_value_type(deviceprovider::v1::VALUE_TYPE_INT64);
            return true;
        }));

    ASSERT_TRUE(registry->discover_provider("sim0", *mock));
    auto device = registry->get_device_copy("sim0", "sensor0");
    ASSERT_TRUE(device.has_value());

    const auto &signals = device->capabilities.signals_by_id;
    EXPECT_EQ(signals.at("temp").unit, "C");
    EXPECT_EQ(signals.at("temp").description, "Process temperature");
    EXPECT_TRUE(signals.at("count").unit.empty());
    EXPECT_TRUE(signals.at("count").description.empty());
}

// #499: a signal declared with no value type was registered, and HTTP reported
// its type as "unknown", outside the OpenAPI enum. Such a device is now refused
// at discovery, naming the signal, and the provider's other devices register.
TEST_F(DeviceRegistryConcurrencyTest, ADeviceWithASignalOfNoValueTypeIsNotRegistered) {
    auto mock = std::make_shared<StrictMock<MockProviderHandle>>();
    EXPECT_CALL(*mock, list_devices(_)).WillOnce(Invoke([](std::vector<Device> &devices) {
        Device untyped;
        untyped.set_device_id("untyped0");
        devices.push_back(untyped);
        Device typed;
        typed.set_device_id("typed0");
        devices.push_back(typed);
        return true;
    }));
    EXPECT_CALL(*mock, describe_device(_, _))
        .WillRepeatedly(Invoke([](const std::string &device_id, DescribeDeviceResponse &response) {
            response.mutable_device()->set_device_id(device_id);
            auto *signal = response.mutable_capabilities()->add_signals();
            signal->set_signal_id("level");
            if (device_id == "typed0") {
                signal->set_value_type(deviceprovider::v1::VALUE_TYPE_DOUBLE);
            }
            return true;
        }));

    std::vector<registry::RegisteredDevice> devices;
    std::map<std::string, std::string> unregistered;
    ASSERT_TRUE(registry->inspect_provider_devices("sim0", *mock, devices, &unregistered));
    EXPECT_EQ(
        unregistered,
        (std::map<std::string, std::string>{{"untyped0", "signal 'level' declares no value type the runtime knows"}}));
    registry->publish_provider("sim0", mock, std::move(devices), unregistered);
    EXPECT_EQ(registry->inventory()->find_provider("sim0")->unregistered, unregistered);
    EXPECT_FALSE(registry->get_device_copy("sim0", "untyped0").has_value());
    EXPECT_TRUE(registry->get_device_copy("sim0", "typed0").has_value());
}

// ============================================================================
// Concurrency Tests
// ============================================================================

// Test: Clear provider devices while concurrent threads call get_device_copy()
// Ensures: No dangling pointers, no crashes, no data races
TEST_F(DeviceRegistryConcurrencyTest, ClearWhileConcurrentReads) {
    // Populate registry
    populate_registry("sim0");

    // Start 50 reader threads
    std::atomic<bool> stop_reading{false};
    std::atomic<size_t> successful_reads{0};
    std::atomic<size_t> device_not_found{0};
    std::vector<std::thread> reader_threads;
    reader_threads.reserve(50);

    for (int i = 0; i < 50; ++i) {
        reader_threads.emplace_back([&]() {
            while (!stop_reading.load()) {
                auto device = registry->get_device_copy("sim0", "device1");
                if (device.has_value()) {
                    ++successful_reads;
                    // Verify device copy is valid
                    EXPECT_EQ(device->provider_id, "sim0");
                    EXPECT_EQ(device->device_id, "device1");
                } else {
                    ++device_not_found;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(10));
            }
        });
    }

    // Wait for readers to start
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // Clear devices while readers are active
    registry->commit_provider_devices("sim0", {}, true);
    EXPECT_EQ(registry->device_count(), 0);

    // Stop readers
    stop_reading.store(true);
    for (auto &t : reader_threads) {
        t.join();
    }

    // Both outcomes are valid:
    // - Found device before clear
    // - Did not find device after clear
    EXPECT_GT(successful_reads.load() + device_not_found.load(), 0);
    std::cout << "Reads: " << successful_reads.load() << " successful, " << device_not_found.load() << " not found\n";
}

// Test: Restart simulation - repeatedly clear and re-discover while readers active
// Ensures: No crashes during repeated mutations
TEST_F(DeviceRegistryConcurrencyTest, RestartSimulationStressTest) {
    // Initial population
    populate_registry("sim0");

    // Scale for sanitizer builds and CI environments
    // Sanitizers add 2-10x overhead, CI has limited resources
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__) || defined(__has_feature)
#if defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer) || __has_feature(undefined_behavior_sanitizer)
    constexpr int num_reader_threads = 10;
    constexpr int num_restarts = 3;
#else
    constexpr int num_reader_threads = 30;
    constexpr int num_restarts = 5;
#endif
#else
    constexpr int num_reader_threads = 10;
    constexpr int num_restarts = 3;
#endif
#else
    constexpr int num_reader_threads = 30;
    constexpr int num_restarts = 5;
#endif

    std::atomic<bool> stop_test{false};
    std::atomic<size_t> successful_reads{0};
    std::atomic<size_t> failed_reads{0};
    std::vector<std::thread> reader_threads;
    reader_threads.reserve(num_reader_threads);

    for (int i = 0; i < num_reader_threads; ++i) {
        reader_threads.emplace_back([&]() {
            while (!stop_test.load()) {
                auto device = registry->get_device_copy("sim0", "device0");
                if (device.has_value()) {
                    ++successful_reads;
                    // Validate device contents
                    EXPECT_EQ(device->provider_id, "sim0");
                    EXPECT_EQ(device->device_id, "device0");
                    EXPECT_FALSE(device->capabilities.signals_by_id.empty());
                } else {
                    ++failed_reads;
                }
                // Small yield to reduce contention in sanitizer builds
                std::this_thread::yield();
            }
        });
    }

    // Simulate rapid provider restarts
    auto mock = create_mock_provider_with_devices("sim0");
    for (int restart = 0; restart < num_restarts; ++restart) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        // Clear devices (simulates provider disconnect)
        registry->commit_provider_devices("sim0", {}, true);

        // Re-discover (simulates provider reconnect)
        ASSERT_TRUE(registry->discover_provider("sim0", *mock));
    }

    // Stop readers
    stop_test.store(true);
    for (auto &t : reader_threads) {
        t.join();
    }

    EXPECT_GT(successful_reads.load(), 0);
    std::cout << "Restarts: " << num_restarts << "\n";
    std::cout << "Threads: " << num_reader_threads << "\n";
    std::cout << "Reads: " << successful_reads.load() << " successful, " << failed_reads.load() << " failed\n";
}

// Test: Multiple providers with concurrent access
// Ensures: Clearing one provider doesn't affect others
TEST_F(DeviceRegistryConcurrencyTest, MultiProviderIsolation) {
    // Populate two providers
    populate_registry("sim0");
    populate_registry("sim1");
    EXPECT_EQ(registry->device_count(), 6);

    // Read from sim1 while clearing sim0
    std::atomic<bool> stop_reading{false};
    std::atomic<size_t> sim1_reads{0};
    std::thread reader([&]() {
        while (!stop_reading.load()) {
            auto device = registry->get_device_copy("sim1", "device0");
            if (device.has_value()) {
                ++sim1_reads;
                EXPECT_EQ(device->provider_id, "sim1");
            }
        }
    });

    EXPECT_TRUE(wait_for([&] { return sim1_reads.load() > 0; })) << "the reader never read sim1";

    // Clear sim0 (should not affect sim1)
    registry->commit_provider_devices("sim0", {}, true);
    EXPECT_EQ(registry->device_count(), 3);

    // One read may have been under way during the clear; the second began after it.
    const size_t reads_at_clear = sim1_reads.load();
    EXPECT_TRUE(wait_for([&] { return sim1_reads.load() >= reads_at_clear + 2; }))
        << "the reader stopped reading sim1 once sim0 was cleared";
    stop_reading.store(true);
    reader.join();

    // Verify sim1 devices still accessible
    auto device = registry->get_device_copy("sim1", "device0");
    ASSERT_TRUE(device.has_value());
    EXPECT_EQ(device->provider_id, "sim1");
}

// Test: get_device_by_handle_copy concurrency
// Ensures: Handle-based lookup is thread-safe
TEST_F(DeviceRegistryConcurrencyTest, HandleLookupConcurrency) {
    populate_registry("sim0");

    std::atomic<bool> stop_reading{false};
    std::atomic<size_t> handle_reads{0};
    std::vector<std::thread> threads;
    threads.reserve(30);

    // 30 threads reading by handle
    for (int i = 0; i < 30; ++i) {
        threads.emplace_back([&]() {
            while (!stop_reading.load()) {
                auto device = registry->get_device_by_handle_copy("sim0/device1");
                if (device.has_value()) {
                    ++handle_reads;
                    EXPECT_EQ(device->get_handle(), "sim0/device1");
                }
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        });
    }

    // Run for 100ms
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    stop_reading.store(true);

    for (auto &t : threads) {
        t.join();
    }

    EXPECT_GT(handle_reads.load(), 0);
    std::cout << "Handle reads: " << handle_reads.load() << "\n";
}

// Test: get_all_devices concurrency
// Ensures: Snapshot returns don't cause data races
TEST_F(DeviceRegistryConcurrencyTest, GetAllDevicesConcurrency) {
    populate_registry("sim0");

    std::atomic<bool> stop_test{false};
    std::atomic<size_t> snapshot_count{0};
    std::vector<std::thread> threads;
    threads.reserve(20);

    // 20 threads calling get_all_devices repeatedly
    for (int i = 0; i < 20; ++i) {
        threads.emplace_back([&]() {
            while (!stop_test.load()) {
                auto all_devices = registry->get_all_devices();
                if (all_devices.size() == 3) {
                    ++snapshot_count;
                    // Verify device contents
                    for (const auto &device : all_devices) {
                        EXPECT_EQ(device.provider_id, "sim0");
                        EXPECT_FALSE(device.capabilities.signals_by_id.empty());
                    }
                }
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        });
    }

    // Clear and re-discover while snapshots being taken
    auto mock = create_mock_provider_with_devices("sim0");
    for (int i = 0; i < 5; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        registry->commit_provider_devices("sim0", {}, true);
        registry->discover_provider("sim0", *mock);
    }

    stop_test.store(true);
    for (auto &t : threads) {
        t.join();
    }

    EXPECT_GT(snapshot_count.load(), 0);
    std::cout << "Snapshots taken: " << snapshot_count.load() << "\n";
}

// Test: Stress test with mixed operations
// Ensures: No deadlocks or crashes under heavy load
TEST_F(DeviceRegistryConcurrencyTest, MixedOperationsStress) {
    populate_registry("sim0");

    // Scale down for sanitizer builds and CI environments
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__) || defined(__has_feature)
#if defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer) || __has_feature(undefined_behavior_sanitizer)
    constexpr int threads_per_operation = 3;
    constexpr int test_duration_ms = 150;
#else
    constexpr int threads_per_operation = 10;
    constexpr int test_duration_ms = 300;
#endif
#else
    constexpr int threads_per_operation = 3;
    constexpr int test_duration_ms = 150;
#endif
#else
    constexpr int threads_per_operation = 10;
    constexpr int test_duration_ms = 300;
#endif

    std::atomic<bool> stop_test{false};
    std::atomic<size_t> get_device_calls{0};
    std::atomic<size_t> get_all_calls{0};
    std::atomic<size_t> get_by_handle_calls{0};
    std::vector<std::thread> threads;
    threads.reserve(3 * threads_per_operation + 1);

    auto mock = create_mock_provider_with_devices("sim0");

    // threads_per_operation threads: get_device_copy
    for (int i = 0; i < threads_per_operation; ++i) {
        threads.emplace_back([&]() {
            while (!stop_test.load()) {
                auto device = registry->get_device_copy("sim0", "device0");
                if (device.has_value()) {
                    ++get_device_calls;
                }
                std::this_thread::yield();  // Reduce contention
            }
        });
    }

    // threads_per_operation threads: get_all_devices
    for (int i = 0; i < threads_per_operation; ++i) {
        threads.emplace_back([&]() {
            while (!stop_test.load()) {
                auto all = registry->get_all_devices();
                if (!all.empty()) {
                    ++get_all_calls;
                }
                std::this_thread::yield();  // Reduce contention
            }
        });
    }

    // threads_per_operation threads: get_device_by_handle_copy
    for (int i = 0; i < threads_per_operation; ++i) {
        threads.emplace_back([&]() {
            while (!stop_test.load()) {
                auto device = registry->get_device_by_handle_copy("sim0/device1");
                if (device.has_value()) {
                    ++get_by_handle_calls;
                }
                std::this_thread::yield();  // Reduce contention
            }
        });
    }

    // 1 writer thread: clear + discover repeatedly
    threads.emplace_back([&]() {
        for (int i = 0; i < 10 && !stop_test.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            registry->commit_provider_devices("sim0", {}, true);
            registry->discover_provider("sim0", *mock);
        }
    });

    // Run stress test
    std::this_thread::sleep_for(std::chrono::milliseconds(test_duration_ms));
    stop_test.store(true);

    for (auto &t : threads) {
        t.join();
    }

    // Verify operations occurred
    EXPECT_GT(get_device_calls.load(), 0);
    EXPECT_GT(get_all_calls.load(), 0);
    // Note: get_by_handle_calls may be 0 due to lock contention in stress scenarios
    // Dedicated test HandleLookupConcurrency validates this method works

    std::cout << "Stress test results (threads_per_op=" << threads_per_operation << "):\n";
    std::cout << "  get_device_copy: " << get_device_calls.load() << "\n";
    std::cout << "  get_all_devices: " << get_all_calls.load() << "\n";
    std::cout << "  get_by_handle_copy: " << get_by_handle_calls.load() << "\n";
}

namespace {

// One device of provider p0, named for the publish it came from.
registry::RegisteredDevice device_of_publish(size_t publish, const std::string &suffix) {
    registry::RegisteredDevice device;
    device.provider_id = "p0";
    device.device_id = "publish" + std::to_string(publish) + suffix;
    return device;
}

}  // namespace

// #1131: a provider's session, its devices and their generation are published
// in one swap, so a reader never finds the new session with the old devices or
// the reverse, however a restart interleaves with it.
TEST_F(DeviceRegistryConcurrencyTest, ASessionAndItsDevicesAreReadFromOnePublish) {
    constexpr size_t kSessions = 4;
    std::vector<std::shared_ptr<provider::Provider>> sessions;
    for (size_t i = 0; i < kSessions; ++i) {
        sessions.push_back(std::make_shared<NiceMock<MockProviderHandle>>());
    }
    registry->publish_provider("p0", sessions[0], {device_of_publish(0, "a"), device_of_publish(0, "b")});

    constexpr int kReaders = 4;
    std::atomic<bool> publishing{true};
    std::atomic<int> ready{0};
    std::atomic<int> mismatches{0};
    std::atomic<int> generation_went_back{0};
    std::atomic<int> reads{0};
    std::vector<std::thread> readers;
    for (int r = 0; r < kReaders; ++r) {
        readers.emplace_back([&] {
            std::uint64_t last_generation = 0;
            ++ready;
            while (publishing.load()) {
                const auto inventory = registry->inventory();
                const auto *published = inventory->find_provider("p0");
                ASSERT_NE(published, nullptr);
                const auto it = std::find(sessions.begin(), sessions.end(), published->session);
                ASSERT_NE(it, sessions.end());
                const auto publish = static_cast<size_t>(it - sessions.begin());
                std::vector<std::string> ids;
                for (const auto &device : inventory->devices()) {
                    ids.push_back(device.device_id);
                }
                const std::vector<std::string> expected = {"publish" + std::to_string(publish) + "a",
                                                           "publish" + std::to_string(publish) + "b"};
                if (ids != expected) {
                    ++mismatches;
                }
                if (published->generation < last_generation) {
                    ++generation_went_back;
                }
                last_generation = published->generation;
                ++reads;
            }
        });
    }

    // The publishes start once every reader is in its loop, and go on until
    // the readers have read many times while they ran, so the two overlap.
    while (ready.load() < kReaders) {
        std::this_thread::yield();
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    size_t k = 1;
    for (; k < 2000 || (reads.load() < 20000 && std::chrono::steady_clock::now() < deadline); ++k) {
        const size_t publish = k % kSessions;
        registry->publish_provider("p0", sessions[publish],
                                   {device_of_publish(publish, "a"), device_of_publish(publish, "b")});
    }
    publishing = false;
    for (auto &reader : readers) {
        reader.join();
    }

    EXPECT_GE(reads.load(), 20000) << "control: the readers must have read while " << k << " publishes ran";
    EXPECT_EQ(mismatches.load(), 0) << "a reader found a session with another publish's devices";
    EXPECT_EQ(generation_went_back.load(), 0);
}

// #1131: publishing a session keeps the provider's devices, and the provider
// registry lists only providers with a session, as before the two were one
// inventory.
TEST_F(DeviceRegistryConcurrencyTest, ASessionIsPublishedBesideTheDevicesItDoesNotReplace) {
    registry->commit_provider_devices("p0", {device_of_publish(0, "a")});
    registry::ProviderRegistry providers{*registry};
    EXPECT_EQ(providers.get_provider("p0"), nullptr) << "devices alone publish no session";
    EXPECT_TRUE(providers.get_provider_ids().empty());
    EXPECT_EQ(providers.provider_count(), 0U);

    const auto before = registry->inventory()->find_provider("p0")->generation;
    auto session = std::make_shared<NiceMock<MockProviderHandle>>();
    providers.add_provider("p0", session);
    const auto inventory = registry->inventory();
    EXPECT_EQ(inventory->find_provider("p0")->session, session);
    EXPECT_GT(inventory->find_provider("p0")->generation, before);
    ASSERT_NE(inventory->find_device("p0/publish0a"), nullptr) << "the devices stay";
    EXPECT_EQ(providers.get_provider_ids(), std::vector<std::string>{"p0"});

    providers.clear();
    EXPECT_EQ(providers.get_provider("p0"), nullptr);
    EXPECT_NE(registry->inventory()->find_device("p0/publish0a"), nullptr) << "clearing the sessions keeps the devices";
}
