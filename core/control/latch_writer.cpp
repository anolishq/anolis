#include "control/latch_writer.hpp"

#include <system_error>
#include <utility>

#include "logging/logger.hpp"

namespace anolis {
namespace control {

LatchWriter::~LatchWriter() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!thread_.joinable()) {
            return;
        }
        stopping_ = true;
        if (writing_ || !queue_.empty()) {
            LOG_INFO("[SafeState] Waiting for the E-stop latch to be written");
        }
    }
    wake_.notify_one();
    thread_.join();
}

void LatchWriter::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (thread_.joinable()) {
        return;
    }
    try {
        thread_ = std::thread([this] { run(); });
    } catch (const std::system_error &e) {
        LOG_WARN("[SafeState] No thread to write the E-stop latch (" << e.what()
                                                                     << "); a stop waits for the disk instead");
    }
}

std::future<void> LatchWriter::submit(std::function<void()> write) {
    std::packaged_task<void()> task(std::move(write));
    auto done = task.get_future();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (thread_.joinable()) {
            queue_.push_back(std::move(task));
            wake_.notify_one();
            return done;
        }
    }
    std::lock_guard<std::mutex> one_at_a_time(write_mutex_);
    task();
    return done;
}

void LatchWriter::run() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
        if (queue_.empty()) {
            return;  // stopping, and everything queued has run
        }
        auto task = std::move(queue_.front());
        queue_.pop_front();
        writing_ = true;
        lock.unlock();
        {
            // A write that began before start() can still be running.
            std::lock_guard<std::mutex> one_at_a_time(write_mutex_);
            task();  // what it throws goes to its future
        }
        lock.lock();
        writing_ = false;
    }
}

}  // namespace control
}  // namespace anolis
