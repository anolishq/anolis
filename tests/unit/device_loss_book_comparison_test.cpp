// DeviceLossBook against today's classes (kernel step 8, #1165).
//
// StateCache tells the book every loss input under its own lock, beside the
// edges it sends to DeviceLossLatch and ReissueWorker. Two comparisons:
//
// - Serial: random sequences of reads, provider losses, restarts, re-arms and
//   finished re-asserts, each completing before the next, so every edge is
//   delivered in the order it was decided. The book must agree exactly with
//   the cache's flags, the latch, the events, and the re-asserts the worker
//   runs and their order. A failure names its seed, which replays it.
// - Threaded: reads from several threads at once, as the poll threads and
//   post-call reads make them, with re-arms and restarts only when every read
//   and re-assert has finished. Out-of-order delivery today can run fewer
//   re-asserts than the book does (#1164), so this checks what today's code
//   keeps on every schedule: the same transport-lost devices, the same latched
//   devices under Release::OnAuto, and, on each side, a re-assert after the
//   newest return of each device latched with a return as its newest edge.
//   Under Release::OnReturn a return releases the device, so the last holds
//   trivially there.
//
// Until step 8's PR C, which replaces the latch and the worker with the book.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "control/device_loss_latch.hpp"
#include "control/reissue_worker.hpp"
#include "events/event_emitter.hpp"
#include "logging/logger.hpp"
#include "mocks/mock_provider_handle.hpp"
#include "registry/device_registry.hpp"
#include "registry/provider_registry.hpp"
#include "state/device_loss_book.hpp"
#include "state/state_cache.hpp"

namespace {

using namespace anolis;
using namespace testing;
using namespace anolis::tests;
using control::DeviceLossLatch;
using state::DeviceLossBook;
namespace adpp = anolis::deviceprovider::v1;

const std::string kProvider = "p0";
const std::vector<std::string> kDevices = {"d0", "d1", "d2"};

std::string handle_of(const std::string &device_id) { return kProvider + "/" + device_id; }

std::atomic<bool> host_shutting_down{false};
bool shutting_down() { return host_shutting_down.load(); }

// What one read finds. NoReply: the provider says nothing, and its session is
// unavailable when the cache looks (#301).
enum class Read { Ok, Unavailable, DeadlineExceeded, Internal, NoReply };

// Set by a read with no reply on the reading thread, cleared by the test after
// the read: the cache asks is_available() on the thread that read.
thread_local bool read_had_no_reply = false;

// When the reading thread's last good read returned, on the threaded test's
// clock: before the cache decided any return edge from it.
thread_local std::uint64_t last_good_read_at = 0;

registry::RegisteredDevice polled_device(const std::string &device_id) {
    registry::RegisteredDevice device;
    device.provider_id = kProvider;
    device.device_id = device_id;
    values::SignalSpec spec{};
    spec.signal_id = "temp";
    spec.readable = true;
    spec.writable = false;
    spec.is_polled = true;
    device.capabilities.signals_by_id.emplace("temp", spec);
    return device;
}

std::vector<registry::RegisteredDevice> polled_devices(const std::vector<std::string> &ids) {
    std::vector<registry::RegisteredDevice> devices;
    for (const auto &id : ids) {
        devices.push_back(polled_device(id));
    }
    return devices;
}

DeviceLossLatch::Release latch_release(DeviceLossBook::Release release) {
    return release == DeviceLossBook::Release::OnAuto ? DeviceLossLatch::Release::OnAuto
                                                      : DeviceLossLatch::Release::OnReturn;
}

// The cache, the latch and the worker as Runtime joins them, with the book fed
// by the cache. `reissue` is the worker's re-assert.
struct Rig {
    Rig(DeviceLossBook::Release release, std::function<Read(const std::string &)> next_read,
        std::function<void(const std::string &)> reissue)
        : latch(latch_release(release)), book(release), next_read_(std::move(next_read)) {
        ON_CALL(*session, is_available()).WillByDefault(Invoke([this] {
            return provider_up.load() && !read_had_no_reply;
        }));
        ON_CALL(*session, last_error()).WillByDefault(Return("read failed"));
        ON_CALL(*session, read_signals(_, _, _, _))
            .WillByDefault(Invoke([this](const std::string &device_id, const std::vector<std::string> &,
                                         ReadSignalsResponse &response, adpp::Status_Code &code) {
                switch (next_read_(device_id)) {
                    case Read::Ok: {
                        auto *value = response.add_values();
                        value->set_signal_id("temp");
                        value->mutable_value()->set_double_value(1.0);
                        value->set_quality(adpp::SignalValue_Quality_QUALITY_OK);
                        code = adpp::Status_Code_CODE_OK;
                        return true;
                    }
                    case Read::Unavailable:
                        code = adpp::Status_Code_CODE_UNAVAILABLE;
                        return false;
                    case Read::DeadlineExceeded:
                        code = adpp::Status_Code_CODE_DEADLINE_EXCEEDED;
                        return false;
                    case Read::Internal:
                        code = adpp::Status_Code_CODE_INTERNAL;
                        return false;
                    case Read::NoReply:
                        read_had_no_reply = true;
                        code = adpp::Status_Code_CODE_DEADLINE_EXCEEDED;
                        return false;
                }
                return false;
            }));
        publish(kDevices);
        subscription = emitter->subscribe();
        worker = std::make_unique<control::ReissueWorker>(std::move(reissue));
        cache = std::make_unique<state::StateCache>(registry, 100, &shutting_down);
        cache->set_event_emitter(emitter);
        cache->set_device_reachability_sink(control::make_reachability_sink(latch, *worker));
        cache->set_device_loss_book(&book);
        EXPECT_TRUE(cache->initialize());
    }

    void publish(const std::vector<std::string> &ids) {
        published = ids;
        registry.publish_provider(kProvider, session, polled_devices(ids));
    }

    // A restart that lists `ids`, as Runtime::restart_provider does it.
    void restart(const std::vector<std::string> &ids) {
        publish(ids);
        cache->rebuild_poll_configs(kProvider);
    }

    void read(const std::string &device_id) {
        cache->poll_device_now(handle_of(device_id), providers);
        read_had_no_reply = false;
    }

    // Each device's state in the cache and in the book agree, as do the latch
    // and the book.
    void expect_same_state() const {
        for (const auto &id : kDevices) {
            const auto handle = handle_of(id);
            const auto cached = cache->get_device_state(handle);
            const auto booked = book.reach(handle);
            ASSERT_EQ(cached != nullptr, booked.has_value()) << handle << ": listed in one and not the other";
            if (cached) {
                const DeviceLossBook::Reach from_cache{cached->provider_available, cached->loss_reported,
                                                       cached->loss_was_transport, cached->unavailable_emitted};
                EXPECT_EQ(from_cache, *booked) << handle;
            }
            EXPECT_EQ(latch.is_transport_lost(handle), book.is_transport_lost(handle)) << handle;
        }
    }

    void expect_same_latched() const {
        for (const auto &id : kDevices) {
            EXPECT_EQ(latch.is_latched(handle_of(id)), book.is_latched(handle_of(id))) << handle_of(id);
        }
    }

    std::map<std::string, std::optional<DeviceLossBook::Reach>> book_reach() const {
        std::map<std::string, std::optional<DeviceLossBook::Reach>> out;
        for (const auto &id : kDevices) {
            out[handle_of(id)] = book.reach(handle_of(id));
        }
        return out;
    }

    // The availability and removal events the cache emitted since the last call.
    std::multiset<std::string> take_events() {
        std::multiset<std::string> out;
        while (auto event = subscription->try_pop()) {
            if (const auto *availability = std::get_if<events::DeviceAvailabilityEvent>(&*event)) {
                out.insert((availability->available ? "available " : "unavailable ") + availability->provider_id + "/" +
                           availability->device_id);
            } else if (const auto *removed = std::get_if<events::DeviceRemovedEvent>(&*event)) {
                out.insert("removed " + removed->provider_id + "/" + removed->device_id);
            }
        }
        return out;
    }

    registry::DeviceRegistry registry;
    registry::ProviderRegistry providers{registry};
    std::shared_ptr<NiceMock<MockProviderHandle>> session = std::make_shared<NiceMock<MockProviderHandle>>();
    std::shared_ptr<events::EventEmitter> emitter = std::make_shared<events::EventEmitter>(1000, 4);
    std::unique_ptr<events::Subscription> subscription;
    DeviceLossLatch latch;
    DeviceLossBook book;
    std::vector<std::string> published;
    std::atomic<bool> provider_up{true};  // false: the poll loop finds the provider unavailable
    std::function<Read(const std::string &)> next_read_;
    std::unique_ptr<control::ReissueWorker> worker;
    std::unique_ptr<state::StateCache> cache;  // last: destroyed first
};

// The events a step's book changes stand for: one per device at most, since a
// step is one read, one provider loss or one restart.
std::multiset<std::string> events_between(const std::map<std::string, std::optional<DeviceLossBook::Reach>> &before,
                                          const std::map<std::string, std::optional<DeviceLossBook::Reach>> &after) {
    std::multiset<std::string> out;
    for (const auto &[handle, was] : before) {
        const auto &now = after.at(handle);
        if (was && !now) {
            out.insert("removed " + handle);
        } else if (was && now && was->unavailable_emitted != now->unavailable_emitted) {
            out.insert((now->unavailable_emitted ? "unavailable " : "available ") + handle);
        }
    }
    return out;
}

// The worker's re-assert, held until the test lets it finish, so the test
// decides whether a second ask finds the first one waiting or running.
class GatedReassert {
public:
    void run(const std::string &handle) {
        std::unique_lock<std::mutex> lock(mutex_);
        started_.push_back(handle);
        changed_.notify_all();
        changed_.wait(lock, [this] { return open_ || permits_ > 0; });
        if (!open_) {
            --permits_;
        }
    }

    void finish_one() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++permits_;
        }
        changed_.notify_all();
    }

    void open() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            open_ = true;
        }
        changed_.notify_all();
    }

    // Wait until `count` re-asserts have started, or a few seconds.
    std::vector<std::string> started_after(std::size_t count) {
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait_for(lock, std::chrono::seconds(5), [&] { return started_.size() >= count; });
        return started_;
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<std::string> started_;
    int permits_ = 0;
    bool open_ = false;
};

class DeviceLossBookComparisonTest : public TestWithParam<DeviceLossBook::Release> {
protected:
    void SetUp() override {
        logging::Logger::set_level(logging::Level::LVL_NONE);
        host_shutting_down.store(false);
    }
    void TearDown() override {
        host_shutting_down.store(false);
        logging::Logger::set_level(logging::Level::LVL_INFO);
    }
};

INSTANTIATE_TEST_SUITE_P(Release, DeviceLossBookComparisonTest,
                         Values(DeviceLossBook::Release::OnAuto, DeviceLossBook::Release::OnReturn),
                         [](const TestParamInfo<DeviceLossBook::Release> &param_info) {
                             return param_info.param == DeviceLossBook::Release::OnAuto ? std::string("OnAuto")
                                                                                        : std::string("OnReturn");
                         });

constexpr int kSerialSequences = 1500;
constexpr int kSerialSteps = 40;

// One serial sequence. Each step completes before the next, so today's edges
// arrive in the order they were decided, and the book must agree exactly.
void run_serial(std::uint32_t seed, DeviceLossBook::Release release) {
    std::mt19937 rng(seed);
    const auto chance = [&rng](int percent) { return std::uniform_int_distribution<int>(0, 99)(rng) < percent; };
    const auto any_of = [&rng](std::size_t n) { return std::uniform_int_distribution<std::size_t>(0, n - 1)(rng); };

    std::mutex script_mutex;
    std::map<std::string, Read> script;
    GatedReassert gate;
    Rig rig(
        release,
        [&](const std::string &device_id) {
            std::lock_guard<std::mutex> lock(script_mutex);
            return script[device_id];
        },
        [&gate](const std::string &handle) { gate.run(handle); });
    // On any way out, before the worker joins: a re-assert still held would
    // keep it from finishing.
    struct OpenOnExit {
        GatedReassert &gate;
        ~OpenOnExit() { gate.open(); }
    } open_on_exit{gate};

    // The book's re-asserts, run as the worker runs its own: one at a time,
    // the next taken as soon as one is due and none is running.
    std::vector<std::string> book_started;
    std::optional<std::string> book_running;
    const auto take_next = [&] {
        if (!book_running) {
            book_running = rig.book.take_due();
            if (book_running) {
                book_started.push_back(*book_running);
            }
        }
    };

    for (int step = 0; step < kSerialSteps; ++step) {
        SCOPED_TRACE(::testing::Message() << "step " << step);
        const auto before = rig.book_reach();
        const int kind = std::uniform_int_distribution<int>(0, 99)(rng);
        std::string what;
        if (kind < 62 && !rig.published.empty()) {
            const std::string device_id = rig.published[any_of(rig.published.size())];
            const int found = std::uniform_int_distribution<int>(0, 99)(rng);
            const Read read = found < 40   ? Read::Ok
                              : found < 55 ? Read::Unavailable
                              : found < 65 ? Read::DeadlineExceeded
                              : found < 85 ? Read::Internal
                                           : Read::NoReply;
            {
                std::lock_guard<std::mutex> lock(script_mutex);
                script[device_id] = read;
            }
            what = "read " + device_id + " " + std::to_string(static_cast<int>(read));
            rig.read(device_id);
        } else if (kind < 64) {
            what = "provider lost";
            rig.cache->mark_provider_lost(kProvider);
        } else if (kind < 66) {
            what = "poll finds the provider unavailable";
            rig.provider_up.store(false);
            rig.cache->poll_once(rig.providers);
            rig.provider_up.store(true);
        } else if (kind < 72) {
            std::vector<std::string> listed;
            for (const auto &id : kDevices) {
                if (chance(70)) {
                    listed.push_back(id);
                }
            }
            what = "restart listing " + std::to_string(listed.size());
            rig.restart(listed);
        } else if (kind < 79 && release == DeviceLossBook::Release::OnAuto) {
            what = "rearm";
            auto released = rig.latch.release_reachable();
            auto booked = rig.book.rearm();
            std::sort(released.begin(), released.end());
            std::sort(booked.begin(), booked.end());
            EXPECT_EQ(released, booked) << "released by a re-arm";
        } else if (kind < 96) {
            what = "finish";
            if (book_running) {
                rig.book.finished(*book_running);
                book_running.reset();
                gate.finish_one();
            }
        } else {
            what = "shutting down " + std::to_string(!host_shutting_down.load());
            host_shutting_down.store(!host_shutting_down.load());
        }
        SCOPED_TRACE(what);

        take_next();
        EXPECT_EQ(gate.started_after(book_started.size()), book_started) << "re-asserts run";
        rig.expect_same_state();
        rig.expect_same_latched();
        EXPECT_EQ(rig.take_events(), events_between(before, rig.book_reach())) << "events";
        if (::testing::Test::HasFailure()) {
            return;
        }
    }

    // Shutdown: what is due still runs, and nothing asked after is queued.
    while (book_running) {
        rig.book.finished(*book_running);
        book_running.reset();
        gate.finish_one();
        take_next();
        EXPECT_EQ(gate.started_after(book_started.size()), book_started) << "re-asserts run at the end";
    }
    gate.open();
    rig.worker->stop();
    rig.book.stop();
    for (const auto &id : rig.published) {
        {
            std::lock_guard<std::mutex> lock(script_mutex);
            script[id] = Read::Unavailable;
        }
        rig.read(id);
        {
            std::lock_guard<std::mutex> lock(script_mutex);
            script[id] = Read::Ok;
        }
        rig.read(id);
    }
    take_next();
    EXPECT_EQ(gate.started_after(book_started.size()), book_started) << "re-asserts asked after stop()";
    rig.expect_same_state();
    rig.expect_same_latched();
}

TEST_P(DeviceLossBookComparisonTest, InOrderTheBookAgreesExactly) {
    for (int sequence = 0; sequence < kSerialSequences; ++sequence) {
        const auto seed = static_cast<std::uint32_t>(sequence);
        SCOPED_TRACE(::testing::Message() << "seed " << seed);
        run_serial(seed, GetParam());
        if (HasFailure()) {
            return;
        }
    }
}

constexpr int kThreadedRounds = 150;
constexpr int kThreads = 4;
constexpr int kReadsPerThread = 30;

// Reads from several threads at once. Between rounds, with every read and
// re-assert finished, today's classes and the book are compared on what
// today's code keeps on every schedule.
TEST_P(DeviceLossBookComparisonTest, AcrossThreadsTheBookKeepsTodaysProperties) {
    const auto release = GetParam();
    const std::string kSentinel = "sentinel";

    // Each re-assert's start on one clock with the good reads.
    std::atomic<std::uint64_t> clock{0};
    std::mutex runs_mutex;
    std::map<std::string, std::vector<std::uint64_t>> worker_runs;
    std::map<std::string, std::vector<std::uint64_t>> book_runs_at;
    std::condition_variable sentinel_ran;
    bool sentinel_seen = false;

    Rig rig(
        release,
        [&clock](const std::string &) {
            thread_local std::mt19937 rng(std::random_device{}());
            const int found = std::uniform_int_distribution<int>(0, 99)(rng);
            if (found < 45) {
                last_good_read_at = ++clock;
                return Read::Ok;
            }
            return found < 65   ? Read::Unavailable
                   : found < 75 ? Read::DeadlineExceeded
                   : found < 92 ? Read::Internal
                                : Read::NoReply;
        },
        [&](const std::string &handle) {
            std::lock_guard<std::mutex> lock(runs_mutex);
            if (handle == kSentinel) {
                sentinel_seen = true;
                sentinel_ran.notify_all();
                return;
            }
            worker_runs[handle].push_back(++clock);
        });

    // Today's newest edge per device, through a sink wrapped around the one
    // Runtime installs, and for a return the read it came from: the cache
    // decides and delivers it on the reading thread.
    struct Delivered {
        std::uint64_t seq = 0;
        bool reachable = false;
        std::uint64_t read_at = 0;
    };
    std::map<std::string, Delivered> newest;
    auto inner = control::make_reachability_sink(rig.latch, *rig.worker);
    rig.cache->set_device_reachability_sink(
        [&, inner](const std::string &handle, bool reachable, values::Status status, std::uint64_t seq) {
            {
                std::lock_guard<std::mutex> lock(runs_mutex);
                auto &edge = newest[handle];
                if (seq > edge.seq) {
                    edge = {seq, reachable, reachable ? last_good_read_at : 0};
                }
            }
            inner(handle, reachable, status, seq);
        });

    // The book's re-asserts, run on a thread of their own as the host will.
    std::atomic<bool> host_stopping{false};
    std::atomic<int> book_runs{0};
    std::thread host([&] {
        while (!host_stopping.load()) {
            if (const auto handle = rig.book.take_due()) {
                ++book_runs;
                {
                    std::lock_guard<std::mutex> lock(runs_mutex);
                    book_runs_at[*handle].push_back(++clock);
                }
                rig.book.finished(*handle);
            } else {
                std::this_thread::yield();
            }
        }
    });

    const auto quiesce = [&] {
        // The worker's queue is first in, first out: once a handle posted now
        // has run, everything posted before it has.
        {
            std::unique_lock<std::mutex> lock(runs_mutex);
            sentinel_seen = false;
        }
        rig.worker->post(kSentinel);
        {
            std::unique_lock<std::mutex> lock(runs_mutex);
            ASSERT_TRUE(sentinel_ran.wait_for(lock, std::chrono::seconds(5), [&] { return sentinel_seen; }));
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            bool idle = rig.book.due().empty();
            for (const auto &id : kDevices) {
                idle = idle && !rig.book.is_running(handle_of(id));
            }
            if (idle) {
                return;
            }
            std::this_thread::yield();
        }
        FAIL() << "the book's re-asserts did not finish";
    };

    std::mt19937 rng(20261229);
    for (int round = 0; round < kThreadedRounds; ++round) {
        SCOPED_TRACE(::testing::Message() << "round " << round);
        const auto listed = rig.published;
        std::vector<std::thread> readers;
        for (int t = 0; t < kThreads && !listed.empty(); ++t) {
            readers.emplace_back([&rig, &listed, t] {
                std::mt19937 pick(static_cast<std::uint32_t>(t) * 7919U + 1U);
                for (int i = 0; i < kReadsPerThread; ++i) {
                    rig.read(listed[std::uniform_int_distribution<std::size_t>(0, listed.size() - 1)(pick)]);
                }
            });
        }
        for (auto &reader : readers) {
            reader.join();
        }
        quiesce();
        if (HasFatalFailure()) {
            break;
        }

        rig.expect_same_state();
        if (release == DeviceLossBook::Release::OnAuto) {
            rig.expect_same_latched();
        }
        // A latched device whose newest edge is a return has had a re-assert
        // started since the read it returned on, by the worker and by the book.
        {
            std::lock_guard<std::mutex> lock(runs_mutex);
            const auto reasserted_since = [](const std::vector<std::uint64_t> &runs, std::uint64_t since) {
                return std::any_of(runs.begin(), runs.end(), [since](std::uint64_t at) { return at > since; });
            };
            for (const auto &[handle, edge] : newest) {
                if (!edge.reachable) {
                    continue;
                }
                EXPECT_GT(edge.read_at, 0U) << handle << ": a return with no good read before it";
                if (rig.latch.is_latched(handle)) {
                    EXPECT_TRUE(reasserted_since(worker_runs[handle], edge.read_at))
                        << handle << " is latched and back, and the worker did not re-assert it after it came back";
                }
                if (rig.book.is_latched(handle)) {
                    EXPECT_TRUE(reasserted_since(book_runs_at[handle], edge.read_at))
                        << handle << " is latched and back, and the book did not re-assert it after it came back";
                }
            }
        }
        if (HasFailure()) {
            break;
        }

        // Between rounds: a re-arm, a provider loss, a restart, or the shutdown flag.
        const int kind = std::uniform_int_distribution<int>(0, 99)(rng);
        if (kind < 30 && release == DeviceLossBook::Release::OnAuto) {
            auto released = rig.latch.release_reachable();
            auto booked = rig.book.rearm();
            std::sort(released.begin(), released.end());
            std::sort(booked.begin(), booked.end());
            EXPECT_EQ(released, booked) << "released by a re-arm";
        } else if (kind < 40) {
            rig.cache->mark_provider_lost(kProvider);
        } else if (kind < 55) {
            std::vector<std::string> ids;
            for (const auto &id : kDevices) {
                if (std::uniform_int_distribution<int>(0, 99)(rng) < 70) {
                    ids.push_back(id);
                }
            }
            rig.restart(ids);
        } else if (kind < 58) {
            host_shutting_down.store(!host_shutting_down.load());
        }
        quiesce();
        if (HasFatalFailure()) {
            break;
        }
        rig.expect_same_state();
    }

    host_stopping.store(true);
    host.join();
    EXPECT_GT(book_runs.load(), 0) << "no re-assert ran: the rounds tested nothing";
}

}  // namespace
