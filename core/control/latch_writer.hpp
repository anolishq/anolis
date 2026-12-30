#pragma once

/**
 * @file latch_writer.hpp
 * @brief Runs the stop latch's disk writes in order, off the caller's thread (#910).
 *
 * A disk can take seconds to sync, and the stop chain's hold is taken on the
 * runtime's main loop, which must go on judging the stop meanwhile. Saves and
 * erases run one at a time in the order they were submitted, so a clear's
 * erase cannot land before the save it follows, nor a save after the clear
 * that followed it.
 *
 * Before start(), and if the thread cannot be created, submit() runs the write
 * before it returns, one at a time.
 *
 * Lock order: `mutex_` is a leaf, and is not held while a write runs.
 * `inline_mutex_` is, for a write on the caller's thread. A write must not take a
 * lock that a thread waiting for a write may hold.
 */

#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <thread>

namespace anolis {
namespace control {

class LatchWriter {
public:
    LatchWriter() = default;

    /** @brief Run what is queued, then join the thread. Nothing may submit meanwhile. */
    ~LatchWriter();

    LatchWriter(const LatchWriter &) = delete;
    LatchWriter &operator=(const LatchWriter &) = delete;

    /** @brief Start the thread. A thread that cannot be created is logged, not thrown. */
    void start();

    /** @brief Run `write` after every earlier one. The future is ready once it has run. */
    std::future<void> submit(std::function<void()> write);

private:
    void run();

    std::mutex inline_mutex_;  // held for a write that runs on the caller's thread
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::packaged_task<void()>> queue_;
    bool writing_ = false;
    bool stopping_ = false;
    std::thread thread_;
};

}  // namespace control
}  // namespace anolis
