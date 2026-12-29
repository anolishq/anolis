// The host's re-assert thread: state::run_reasserts over a DeviceLossBook
// (#427, #1165). A device is made due as the cache makes it: a transport loss
// latches it, and its return asks for its safe state to be re-asserted.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "state/device_loss_book.hpp"

using anolis::state::DeviceLossBook;

namespace {

constexpr auto kDeadline = std::chrono::seconds(5);

// A worker that never runs would hang the test in stop(); report it and exit
// instead of wedging the run.
void wait_or_exit(std::future<void> &f, const char *what) {
    if (f.wait_for(kDeadline) == std::future_status::timeout) {
        std::cout << "HANG: " << what << " within " << kDeadline.count() << " s" << std::endl;
        std::fflush(nullptr);
        std::_Exit(3);
    }
}

// Records each re-assert; the first one for `block_on` waits until opened.
class Recorder {
public:
    explicit Recorder(std::string block_on = "") : block_on_(std::move(block_on)) {}

    void operator()(const std::string &handle) {
        std::unique_lock<std::mutex> lock(mutex_);
        ran_.push_back(handle);
        threads_.push_back(std::this_thread::get_id());
        if (handle == block_on_ && !blocked_once_) {
            blocked_once_ = true;
            entered_.set_value();
            // Bounded: if the re-assert ran on the posting thread, nothing
            // would ever open this.
            if (!opened_cv_.wait_for(lock, kDeadline, [this] { return opened_; })) {
                std::cout << "HANG: a blocked re-assert was never released (did it run on the posting thread?)"
                          << std::endl;
                std::fflush(nullptr);
                std::_Exit(3);
            }
        }
        ran_cv_.notify_all();
    }

    void open() {
        std::lock_guard<std::mutex> lock(mutex_);
        opened_ = true;
        opened_cv_.notify_all();
    }

    std::future<void> entered() { return entered_.get_future(); }

    // Wait until `n` re-asserts have run.
    void wait_for_runs(size_t n) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!ran_cv_.wait_for(lock, kDeadline, [&] { return ran_.size() >= n; })) {
            std::cout << "HANG: " << n << " re-asserts did not run; ran " << ran_.size() << std::endl;
            std::fflush(nullptr);
            std::_Exit(3);
        }
    }

    std::vector<std::string> ran() {
        std::lock_guard<std::mutex> lock(mutex_);
        return ran_;
    }
    std::vector<std::thread::id> threads() {
        std::lock_guard<std::mutex> lock(mutex_);
        return threads_;
    }

private:
    std::string block_on_;
    std::mutex mutex_;
    std::condition_variable opened_cv_;
    std::condition_variable ran_cv_;
    bool opened_ = false;
    bool blocked_once_ = false;
    std::promise<void> entered_;
    std::vector<std::string> ran_;
    std::vector<std::thread::id> threads_;
};

// The book, and run_reasserts on a thread of its own, as Runtime runs them.
class Host {
public:
    explicit Host(std::function<void(const std::string &)> reassert) : reassert_(std::move(reassert)) {
        book_.initialize({"sim0/dev1", "sim0/dev2", "sim0/dev3", "sim0/probe"});
        thread_ = std::thread([this] { anolis::state::run_reasserts(book_, reassert_); });
    }
    ~Host() { stop(); }

    // The device returns from a transport loss: its re-assert is due.
    void post(const std::string &handle) {
        book_.read_failed(handle, anolis::values::Status::Unavailable, false);
        book_.read_succeeded(handle);
    }

    void stop() {
        book_.stop();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    bool running(const std::string &handle) const { return book_.is_running(handle); }

    // Stop, and run the rest on another thread.
    std::thread stop_elsewhere() {
        book_.stop();
        return std::thread([this] { thread_.join(); });
    }

private:
    DeviceLossBook book_;
    std::function<void(const std::string &)> reassert_;
    std::thread thread_;
};

}  // namespace

// The point of the thread: the re-assert never runs on the thread that read
// the return, which must not start one (#427).
TEST(RunReassertsTest, RunsOffThePostingThread) {
    Recorder rec;
    Host worker([&rec](const std::string &h) { rec(h); });
    worker.post("sim0/dev1");
    rec.wait_for_runs(1);
    ASSERT_EQ(rec.threads().size(), 1U);
    EXPECT_NE(rec.threads()[0], std::this_thread::get_id());
}

// A handle already waiting is covered by the run it is waiting for.
TEST(RunReassertsTest, CoalescesAHandleThatIsAlreadyWaiting) {
    Recorder rec("sim0/dev1");
    Host worker([&rec](const std::string &h) { rec(h); });
    auto entered = rec.entered();
    worker.post("sim0/dev1");
    wait_or_exit(entered, "the first re-assert did not start");

    worker.post("sim0/dev2");
    worker.post("sim0/dev2");
    rec.open();
    worker.stop();

    EXPECT_EQ(rec.ran(), (std::vector<std::string>{"sim0/dev1", "sim0/dev2"}));
}

// A device that returns again while its re-assert is running gets another
// one: the running one may already be past the call that mattered.
TEST(RunReassertsTest, PostDuringItsOwnRunQueuesItAgain) {
    Recorder rec("sim0/dev1");
    Host worker([&rec](const std::string &h) { rec(h); });
    auto entered = rec.entered();
    worker.post("sim0/dev1");
    wait_or_exit(entered, "the first re-assert did not start");

    worker.post("sim0/dev1");
    rec.open();
    rec.wait_for_runs(2);
    EXPECT_EQ(rec.ran(), (std::vector<std::string>{"sim0/dev1", "sim0/dev1"}));
}

// A stop runs what is still due before the thread ends; a re-assert asked for
// before it is never silently lost.
TEST(RunReassertsTest, StopRunsWhatIsQueued) {
    Recorder rec("sim0/dev1");
    Host worker([&rec](const std::string &h) { rec(h); });
    auto entered = rec.entered();
    worker.post("sim0/dev1");
    wait_or_exit(entered, "the first re-assert did not start");
    worker.post("sim0/dev2");
    worker.post("sim0/dev3");

    // Stop while dev2 and dev3 are due; one asked for after it is dropped.
    std::thread stopper = worker.stop_elsewhere();
    std::ostringstream captured;
    std::streambuf *old = std::cerr.rdbuf(captured.rdbuf());
    worker.post("sim0/probe");
    std::cerr.rdbuf(old);
    rec.open();
    stopper.join();

    EXPECT_EQ(rec.ran(), (std::vector<std::string>{"sim0/dev1", "sim0/dev2", "sim0/dev3"}));
    EXPECT_NE(captured.str().find("sim0/probe returned while latched during shutdown"), std::string::npos)
        << captured.str();
}

// After stop() nothing runs, and in particular not on the caller's thread.
TEST(RunReassertsTest, PostAfterStopIsDroppedWithAWarning) {
    Recorder rec;
    Host worker([&rec](const std::string &h) { rec(h); });
    worker.stop();

    std::ostringstream captured;
    std::streambuf *old = std::cerr.rdbuf(captured.rdbuf());
    worker.post("sim0/dev1");
    std::cerr.rdbuf(old);

    EXPECT_TRUE(rec.ran().empty());
    EXPECT_NE(captured.str().find("sim0/dev1 returned while latched during shutdown"), std::string::npos)
        << captured.str();
}

// A re-assert that throws is logged and finishes; the thread keeps serving.
TEST(RunReassertsTest, AThrowingReassertDoesNotStopTheWorker) {
    Recorder rec;
    Host worker([&rec](const std::string &h) {
        if (h == "sim0/dev1") {
            throw std::runtime_error("provider gone");
        }
        rec(h);
    });
    std::ostringstream captured;
    std::streambuf *old = std::cerr.rdbuf(captured.rdbuf());
    worker.post("sim0/dev1");
    worker.post("sim0/dev2");
    rec.wait_for_runs(1);
    worker.stop();
    std::cerr.rdbuf(old);

    EXPECT_EQ(rec.ran(), (std::vector<std::string>{"sim0/dev2"}));
    EXPECT_NE(captured.str().find("sim0/dev1 threw: provider gone"), std::string::npos) << captured.str();
    EXPECT_FALSE(worker.running("sim0/dev1")) << "a re-assert that threw stays running";
}
