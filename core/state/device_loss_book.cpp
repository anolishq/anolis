#include "state/device_loss_book.hpp"

#include <algorithm>
#include <exception>
#include <format>

#include "logging/logger.hpp"
#include "state/state_cache.hpp"

namespace anolis {
namespace state {

void DeviceLossBook::initialize(const std::vector<std::string> &handles) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &[handle, record] : records_) {
        record.listed.reset();
    }
    for (const auto &handle : handles) {
        records_[handle].listed = Reach{};
    }
}

DeviceLossBook::Change DeviceLossBook::read_succeeded(const std::string &handle) {
    Change change;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = records_.find(handle);
    if (it == records_.end()) {
        return change;
    }
    std::optional<Reach> &listed_reach = it->second.listed;
    if (!listed_reach) {
        return change;
    }
    Reach &reach = *listed_reach;
    reach.available = true;
    if (reach.unavailable_emitted) {
        reach.unavailable_emitted = false;
        change.available = true;
    }
    if (reach.loss_reported) {
        reach.loss_reported = false;
        reach.loss_transport = false;
        apply_return(it->second, handle, change);
    }
    return change;
}

DeviceLossBook::Change DeviceLossBook::read_failed(const std::string &handle, values::Status code, bool shutting_down) {
    Change change;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = records_.find(handle);
    if (it == records_.end()) {
        return change;
    }
    std::optional<Reach> &listed_reach = it->second.listed;
    if (!listed_reach) {
        return change;
    }
    Reach &reach = *listed_reach;
    reach.available = false;
    if (!shutting_down && !reach.unavailable_emitted) {
        reach.unavailable_emitted = true;
        change.unavailable = true;
    }
    // One loss per outage, and one more if it worsens to a transport failure (#764).
    const bool transport = is_transport_failure(code);
    if (!shutting_down && (!reach.loss_reported || (transport && !reach.loss_transport))) {
        reach.loss_reported = true;
        reach.loss_transport = transport;
        apply_loss(it->second, transport, change);
    }
    return change;
}

DeviceLossBook::Change DeviceLossBook::provider_lost(const std::string &handle, bool shutting_down) {
    Change change;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = records_.find(handle);
    if (it == records_.end()) {
        return change;
    }
    std::optional<Reach> &listed_reach = it->second.listed;
    if (!listed_reach) {
        return change;
    }
    Reach &reach = *listed_reach;
    reach.available = false;
    if (!shutting_down && !reach.unavailable_emitted) {
        reach.unavailable_emitted = true;
        change.unavailable = true;
    }
    return change;
}

void DeviceLossBook::listed(const std::string &handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    Record &record = records_[handle];
    if (!record.listed) {
        record.listed = record.departed.value_or(Reach{});
    }
    record.departed.reset();
}

std::vector<std::pair<std::string, DeviceLossBook::Change>> DeviceLossBook::drop_unlisted(
    const std::string &provider_id, const std::vector<std::string> &listed_now, bool shutting_down) {
    std::vector<std::pair<std::string, Change>> dropped;
    const std::string prefix = provider_id + "/";
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &[handle, record] : records_) {
        if (!record.listed || handle.rfind(prefix, 0) != 0 ||
            std::find(listed_now.begin(), listed_now.end(), handle) != listed_now.end()) {
            continue;
        }
        Reach prior = *record.listed;
        record.listed.reset();
        Change change;
        change.removed = true;
        // A device dropped while it was not answering is a transport loss
        // (#801), unless that outage was reported as one already (#764).
        if (!shutting_down && !prior.available && !(prior.loss_reported && prior.loss_transport)) {
            prior.loss_reported = true;
            prior.loss_transport = true;
            apply_loss(record, true, change);
        }
        if (prior.loss_reported) {
            record.departed = prior;
        }
        dropped.emplace_back(handle, change);
    }
    return dropped;
}

std::vector<std::string> DeviceLossBook::rearm() {
    std::vector<std::string> released;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &[handle, record] : records_) {
        if (record.latched && !record.newest_transport_loss && !record.running && !is_due(handle)) {
            record.latched = false;
            released.push_back(handle);
        }
    }
    std::sort(released.begin(), released.end());
    return released;
}

std::vector<std::string> DeviceLossBook::holding_auto_back() const {
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &[handle, record] : records_) {
        const bool transport_lost = record.latched && record.newest_transport_loss;
        if ((record.running || is_due(handle)) && !transport_lost) {
            out.push_back(handle);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::optional<std::string> DeviceLossBook::take_due() {
    std::lock_guard<std::mutex> lock(mutex_);
    return take_due_locked();
}

std::optional<std::string> DeviceLossBook::wait_due() {
    std::unique_lock<std::mutex> lock(mutex_);
    due_changed_.wait(lock, [this] { return stopping_ || !due_.empty(); });
    return take_due_locked();
}

bool DeviceLossBook::is_due(const std::string &handle) const {
    return std::find(due_.begin(), due_.end(), handle) != due_.end();
}

std::optional<std::string> DeviceLossBook::take_due_locked() {
    if (due_.empty()) {
        return std::nullopt;
    }
    std::string handle = std::move(due_.front());
    due_.pop_front();
    records_[handle].running = true;
    return handle;
}

void DeviceLossBook::finished(const std::string &handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto it = records_.find(handle); it != records_.end()) {
        it->second.running = false;
    }
}

void DeviceLossBook::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    due_changed_.notify_all();
}

bool DeviceLossBook::is_latched(const std::string &handle) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = records_.find(handle);
    return it != records_.end() && it->second.latched;
}

bool DeviceLossBook::is_transport_lost(const std::string &handle) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = records_.find(handle);
    return it != records_.end() && it->second.latched && it->second.newest_transport_loss;
}

std::vector<std::string> DeviceLossBook::latched() const {
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &[handle, record] : records_) {
        if (record.latched) {
            out.push_back(handle);
        }
    }
    std::sort(out.begin(), out.end());  // as GET /v0/runtime/status lists them
    return out;
}

std::optional<DeviceLossBook::Reach> DeviceLossBook::reach(const std::string &handle) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = records_.find(handle);
    if (it == records_.end()) {
        return std::nullopt;
    }
    return it->second.listed;
}

std::vector<std::string> DeviceLossBook::due() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {due_.begin(), due_.end()};
}

bool DeviceLossBook::is_running(const std::string &handle) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = records_.find(handle);
    return it != records_.end() && it->second.running;
}

void DeviceLossBook::apply_loss(Record &record, bool transport, Change &change) {
    record.newest_transport_loss = transport;
    // A loss the device answered (a decode error, INTERNAL) does not latch.
    if (transport && !record.latched) {
        record.latched = true;
        change.engaged = true;
    }
}

void DeviceLossBook::apply_return(Record &record, const std::string &handle, Change &change) {
    record.newest_transport_loss = false;
    if (!record.latched) {
        return;
    }
    if (release_ == Release::OnReturn) {
        record.latched = false;
    }
    ask(handle, change);
}

void DeviceLossBook::ask(const std::string &handle, Change &change) {
    change.reassert = true;
    if (stopping_) {
        LOG_WARN("[DeviceLossBook] " << handle
                                     << " returned while latched during shutdown; its safe state was not re-asserted");
        return;
    }
    if (std::find(due_.begin(), due_.end(), handle) == due_.end()) {
        due_.push_back(handle);  // a device already due is covered by that re-assert
        due_changed_.notify_one();
    }
}

std::string latch_engaged_line(const std::string &handle, DeviceLossBook::Release release,
                               const std::optional<std::string> &expected) {
    const bool on_auto = release == DeviceLossBook::Release::OnAuto;
    if (expected) {
        return std::format(
            "[DeviceLossLatch] {} went unreachable under {} (expected, not a device fault); held until {}", handle,
            *expected, on_auto ? "a deliberate reset" : "it returns");
    }
    return std::format("[DeviceLossLatch] {} went unreachable; {}", handle,
                       on_auto ? "autonomous actuation to it is blocked until a read succeeds and MANUAL -> AUTO "
                                 "re-arms it"
                               : "its safe state is re-asserted when a read succeeds");
}

void run_reasserts(DeviceLossBook &book, const std::function<void(const std::string &)> &reassert) {
    while (const auto device_handle = book.wait_due()) {
        try {
            reassert(*device_handle);
        } catch (const std::exception &e) {
            LOG_ERROR("[DeviceLossBook] safe-state re-assert for " << *device_handle << " threw: " << e.what());
        } catch (...) {
            LOG_ERROR("[DeviceLossBook] safe-state re-assert for " << *device_handle << " threw");
        }
        book.finished(*device_handle);
    }
}

}  // namespace state
}  // namespace anolis
