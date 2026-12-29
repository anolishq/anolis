// What the controller's own work costs per operation: allocations, bytes and
// time, against a provider in this process that answers at once. No I/O, so it
// says nothing about a device or a bus.
//
//   controller_benchmark           print one JSON line per operation
//   controller_benchmark --check   only count allocations, and fail when an
//                                  operation makes more or fewer than expected
//
// The counts repeat exactly for one build, so CI checks them (#98). The times
// depend on the machine and its load: compare them only between runs on the
// same idle one. Each device has 16 signals and 8 functions.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include "control/call_router.hpp"
#include "control/mode_manager.hpp"
#include "control/safe_state.hpp"
#include "events/event_emitter.hpp"
#include "logging/logger.hpp"
#include "provider/device_codec.hpp"
#include "provider/provider_session.hpp"
#include "provider/value_codec.hpp"
#include "registry/device_registry.hpp"
#include "registry/provider_registry.hpp"
#include "runtime/config.hpp"
#include "state/state_cache.hpp"

namespace {
std::atomic<size_t> g_allocations{0};
std::atomic<size_t> g_bytes{0};
}  // namespace

// Out of line, or GCC pairs an inlined free() with the library's new.
#define ANOLIS_NOINLINE __attribute__((noinline))
ANOLIS_NOINLINE void *operator new(size_t size) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    g_bytes.fetch_add(size, std::memory_order_relaxed);
    if (void *p = std::malloc(size)) {
        return p;
    }
    throw std::bad_alloc();
}
ANOLIS_NOINLINE void operator delete(void *p) noexcept { std::free(p); }
ANOLIS_NOINLINE void operator delete(void *p, size_t /*size*/) noexcept { std::free(p); }

using namespace anolis;
namespace adpp = anolis::deviceprovider::v1;

namespace {

struct Provider : provider::Provider {
    explicit Provider(int n) : devices(n) {}
    int devices;
    double level = 0;
    provider::Result<provider::Handshake> start(std::optional<std::chrono::milliseconds>) override {
        return provider::Handshake{};
    }
    bool is_available() const override { return true; }
    bool stop() override { return true; }
    provider::Result<std::vector<std::string>> list_devices() override {
        std::vector<std::string> ids;
        for (int i = 0; i < devices; ++i) {
            ids.push_back("device" + std::to_string(i));
        }
        return ids;
    }
    provider::Result<provider::DescribedDevice> describe_device(const std::string &dev) override {
        adpp::DescribeDeviceResponse r;
        r.mutable_device()->set_device_id(dev);
        for (int k = 0; k < 16; ++k) {
            auto *s = r.mutable_capabilities()->add_signals();
            s->set_signal_id("signal_number_" + std::to_string(k));
            s->set_value_type(adpp::VALUE_TYPE_DOUBLE);
            s->set_poll_hint_hz(2);
        }
        for (int k = 0; k < 8; ++k) {
            auto *f = r.mutable_capabilities()->add_functions();
            f->set_function_id(k + 1);
            f->set_name("function_number_" + std::to_string(k));
            f->mutable_policy()->set_category(adpp::FunctionPolicy_Category_CATEGORY_ACTUATE);
            for (int j = 0; j < 2; ++j) {
                auto *a = f->add_args();
                a->set_name("argument_number_" + std::to_string(j));
                a->set_type(adpp::VALUE_TYPE_DOUBLE);
                a->set_required(true);
            }
        }
        return provider::to_described_device(r);
    }
    // As ProviderHandle does: the provider's reply, converted by the codec.
    provider::Result<std::vector<provider::Sample>> read(const std::string &, const std::vector<std::string> &,
                                                         provider::Priority /*priority*/) override {
        adpp::ReadSignalsResponse r;
        level += 1;
        for (int k = 0; k < 16; ++k) {
            auto *v = r.add_values();
            v->set_signal_id("signal_number_" + std::to_string(k));
            v->mutable_value()->set_type(adpp::VALUE_TYPE_DOUBLE);
            v->mutable_value()->set_double_value(level + k);
            v->set_quality(adpp::SignalValue_Quality_QUALITY_OK);
        }
        return provider::to_samples(r);
    }
    // As ProviderHandle does: the arguments converted to the provider's wire
    // values, which the router did before #1101, and a reply with one result,
    // converted by the codec; nothing is sent.
    provider::Result<provider::Done> call(const std::string &, const values::FunctionSpec &,
                                          const std::map<std::string, values::Value> &args,
                                          const provider::DispatchCheck &may_dispatch,
                                          provider::Priority /*priority*/) override {
        if (!may_dispatch()) {
            return provider::ExchangeError{values::Status::FailedPrecondition, {}};
        }
        std::map<std::string, adpp::Value> wire;
        for (const auto &[name, value] : args) {
            wire.emplace(name, provider::to_proto_value(value));
        }
        adpp::CallResponse r;
        (*r.mutable_results())["accepted"].set_bool_value(true);
        return provider::to_done(r);
    }
    provider::Result<provider::ProviderReport> health(std::optional<std::chrono::milliseconds>) override {
        return provider::ExchangeError{values::Status::Unavailable, "no health in the benchmark"};
    }
};

// The allocations each operation makes, by number of devices. A change that
// moves one updates it in the same PR, and says why when it goes up. They hold
// for the toolchain of the strict Linux lane: a compiler, standard library or
// protobuf update can move them too.
//
// execute_call grows with the number of devices because the read after a call
// copies every device's poll plan to find one (docs/rfcs/kernel.md, D7). It
// rose by 4 when the arguments became values::Value (#1098): the router builds
// the provider's protobuf map at the send, two nodes and two argument names
// too long for the short-string buffer. Step 5's ProviderSession moves that
// conversion behind the provider. execute_call and refused_call fell by 17
// when the registry's specs became native (#1098): each copies the device,
// whose 8 functions hold 2 argument specs each, and a native spec copies with
// fewer allocations than a protobuf one, with no protobuf description to copy.
// poll_once rose by 7 a device, and execute_call, which polls after the call,
// by 7, when the session began returning native samples (#1101): the samples'
// vector, and 6 of the 16 signal ids, signal_number_10 to _15, too long for
// the short-string buffer. execute_call fell by 1 when the router's own lock
// went (#1117): its lookup made a std::mutex for every call, as an argument to
// try_emplace, and threw it away when the provider already had one.
// execute_call and refused_call fell by 78 when the router began reading one
// published inventory (#1131): each copied the called device, its description
// and both maps, and now finds it in place. execute_call fell to 111 with
// either size, and poll_once by 8 with 1 device and 449 with 64, when the
// poll targets were kept per inventory (#1131): each copied every device's
// targets, a vector and per device its signal ids, 6 of them too long for the
// short-string buffer; the read after a call now finds its device's in place.
// execute_call rose by 3 when a call began returning the provider's results
// (#722): 1 holds the one result natively, 2 are this file's protobuf reply.
struct Expected {
    const char *operation;
    int devices;
    double allocations;
};
constexpr std::array kExpected = {
    Expected{"execute_call", 1, 114}, Expected{"refused_call", 1, 11},   Expected{"read_signal", 1, 1},
    Expected{"poll_once", 1, 91},     Expected{"execute_call", 64, 114}, Expected{"refused_call", 64, 11},
    Expected{"read_signal", 64, 1},   Expected{"poll_once", 64, 5641},
};

class Bench {
public:
    explicit Bench(bool check) : check_(check) {}

    template <class Operation>
    void measure(const char *name, int devices, int repeats, Operation operation) {
        constexpr int kCounted = 100;
        for (int i = 0; i < 200; ++i) {
            operation();  // warm up: caches, and containers that grow once
        }
        const size_t allocations_before = g_allocations;
        const size_t bytes_before = g_bytes;
        for (int i = 0; i < kCounted; ++i) {
            operation();
        }
        const double allocations = static_cast<double>(g_allocations - allocations_before) / kCounted;
        const double bytes = static_cast<double>(g_bytes - bytes_before) / kCounted;

        if (check_) {
            check(name, devices, allocations);
            return;
        }
        std::vector<double> micros;
        micros.reserve(static_cast<size_t>(repeats));
        for (int i = 0; i < repeats; ++i) {
            const auto start = std::chrono::steady_clock::now();
            operation();
            micros.push_back(
                std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
        }
        std::sort(micros.begin(), micros.end());
        std::printf(
            "{\"op\":\"%s\",\"devices\":%d,\"n\":%d,\"allocs\":%.1f,\"bytes\":%.0f,\"p50_us\":%.2f,\"p99_us\":%.2f,"
            "\"max_us\":%.1f}\n",
            name, devices, repeats, allocations, bytes, micros[micros.size() / 2], micros[micros.size() * 99 / 100],
            micros.back());
    }

    int failures() const { return failures_; }
    size_t checked() const { return checked_; }

private:
    void check(std::string_view name, int devices, double allocations) {
        for (const auto &expected : kExpected) {
            if (expected.operation != name || expected.devices != devices) {
                continue;
            }
            ++checked_;
            const bool same = allocations == expected.allocations;
            failures_ += same ? 0 : 1;
            std::printf("%s %s, %d device(s): %.2f allocations, expected %.0f\n", same ? "ok  " : "FAIL",
                        expected.operation, devices, allocations, expected.allocations);
        }
    }

    bool check_;
    int failures_ = 0;
    size_t checked_ = 0;
};

// False when the rig does not behave as the operations below assume.
bool run(Bench &bench, int devices) {
    auto provider = std::make_shared<Provider>(devices);
    registry::DeviceRegistry registry;
    registry::ProviderRegistry providers{registry};
    // The runtime always attaches one. Here nobody is subscribed to it.
    const auto events = std::make_shared<events::EventEmitter>();
    state::StateCache cache(registry);
    cache.set_event_emitter(events);
    control::CallRouter router(registry, cache);
    automation::ModeManager modes;
    const runtime::SafetyConfig safety;
    control::SafeStateController stop(registry, router, providers, safety);
    stop.set_mode_manager(&modes);
    router.set_mode_manager(&modes, "BLOCK");
    router.set_actuation_latch(&stop);
    std::string error;
    if (!registry.discover_provider("bench0", *provider)) {
        return false;
    }
    providers.add_provider("bench0", provider);
    if (!cache.initialize() || !modes.set_mode(automation::RuntimeMode::MANUAL, error)) {
        return false;
    }
    cache.poll_once(providers);

    control::CallRequest call;
    call.device_handle = "bench0/device0";
    call.function_name = "function_number_3";
    call.args["argument_number_0"] = 1.5;
    call.args["argument_number_1"] = 1.5;
    auto incomplete = call;
    incomplete.args.erase("argument_number_1");
    if (!router.execute_call(call, providers).success || router.execute_call(incomplete, providers).success ||
        !cache.get_signal_value("bench0/device0", "signal_number_7")) {
        return false;
    }

    bench.measure("execute_call", devices, 20000, [&] { router.execute_call(call, providers); });
    bench.measure("refused_call", devices, 20000, [&] { router.execute_call(incomplete, providers); });
    bench.measure("read_signal", devices, 20000,
                  [&] { (void)cache.get_signal_value("bench0/device0", "signal_number_7"); });
    bench.measure("poll_once", devices, 2000, [&] { cache.poll_once(providers); });
    return true;
}

}  // namespace

int main(int argc, char **argv) {
    const bool check = argc == 2 && std::string_view(argv[1]) == "--check";
    if (argc > 1 && !check) {
        std::fprintf(stderr, "usage: %s [--check]\n", argv[0]);
        return 2;
    }
    logging::Logger::init(logging::Level::LVL_NONE);
    Bench bench(check);
    for (const int devices : {1, 16, 64}) {
        if (!run(bench, devices)) {
            std::fprintf(stderr, "the benchmark's rig does not work with %d device(s)\n", devices);
            return 2;
        }
    }
    if (check && bench.checked() != kExpected.size()) {
        std::fprintf(stderr, "checked %zu of %zu counts\n", bench.checked(), kExpected.size());
        return 2;
    }
    return bench.failures() == 0 ? 0 : 1;
}
