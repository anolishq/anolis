// Writes to a provider that does not read, or reads slowly (#1232).

#include "provider/framed_stdio_client.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <unistd.h>
#endif

namespace anolis {
namespace provider {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// More than a pipe holds: 64 KiB on Linux.
constexpr size_t kLarge = 300'000;

class FramedStdioClientTest : public ::testing::Test {
protected:
    void SetUp() override {
#ifdef _WIN32
        ASSERT_TRUE(CreatePipe(&read_end_, &write_end_, NULL, 0));
#else
        // As the runtime does (#549).
        ASSERT_NE(signal(SIGPIPE, SIG_IGN), SIG_ERR);
        std::array<int, 2> ends{};
        ASSERT_EQ(pipe(ends.data()), 0);
        read_end_ = ends[0];
        write_end_ = ends[1];
#endif
        ASSERT_TRUE(client_.set_handles(write_end_, {}));
    }

    void TearDown() override {
        close_read_end();
        client_.close_stdin();
    }

    void close_read_end() {
        if (!read_end_open_.exchange(false)) {
            return;
        }
#ifdef _WIN32
        CloseHandle(read_end_);
#else
        close(read_end_);
#endif
    }

    // Up to `most` bytes, waiting for the first one.
    std::vector<uint8_t> read_some(size_t most) {
        std::vector<uint8_t> bytes(most);
#ifdef _WIN32
        DWORD got = 0;
        if (!ReadFile(read_end_, bytes.data(), static_cast<DWORD>(most), &got, NULL)) {
            got = 0;
        }
#else
        const ssize_t got = std::max<ssize_t>(read(read_end_, bytes.data(), most), 0);
#endif
        bytes.resize(static_cast<size_t>(got));
        return bytes;
    }

    std::future<bool> write_in_background(const std::vector<uint8_t> &payload, int timeout_ms) {
        return std::async(std::launch::async, [this, &payload, timeout_ms] {
            return client_.write_frame(payload.data(), payload.size(), timeout_ms);
        });
    }

    // Whether the write has ended. One that has not is let go, so the test can fail.
    bool ended_within(std::future<bool> &write, std::chrono::milliseconds limit) {
        if (write.wait_for(limit) == std::future_status::ready) {
            return true;
        }
        close_read_end();
        return false;
    }

    FramedStdioClient client_;
    FramedStdioClient::PipeHandle read_end_{};
    FramedStdioClient::PipeHandle write_end_{};
    std::atomic<bool> read_end_open_{true};
};

TEST_F(FramedStdioClientTest, AWriteThatNobodyReadsTimesOut) {
    const std::vector<uint8_t> payload(kLarge, 'x');
    const auto began = Clock::now();
    auto write = write_in_background(payload, 200);

    ASSERT_TRUE(ended_within(write, 5s)) << "the write waits for a provider that does not read";
    EXPECT_FALSE(write.get());
    EXPECT_GE(Clock::now() - began, 200ms);
    EXPECT_EQ(client_.last_error(), "Timeout writing frame");
}

TEST_F(FramedStdioClientTest, AFrameLargerThanThePipeArrivesWhole) {
    std::vector<uint8_t> payload(kLarge);
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>(i % 251);
    }
    auto write = std::async(std::launch::async, [&] {
        const bool written = client_.write_frame(payload.data(), payload.size(), 20'000);
        if (!written) {
            client_.close_stdin();  // ends the reads below
        }
        return written;
    });
    std::this_thread::sleep_for(50ms);  // the pipe is full by now

    std::vector<uint8_t> received;
    while (received.size() < payload.size() + 4) {
        const auto some = read_some(50'000);
        ASSERT_FALSE(some.empty());
        received.insert(received.end(), some.begin(), some.end());
    }

    EXPECT_TRUE(write.get()) << client_.last_error();
    const std::vector<uint8_t> length = {kLarge & 0xFF, (kLarge >> 8) & 0xFF, (kLarge >> 16) & 0xFF, 0};
    EXPECT_TRUE(std::equal(length.begin(), length.end(), received.begin()));
    EXPECT_TRUE(std::equal(payload.begin(), payload.end(), received.begin() + 4, received.end()));
}

TEST_F(FramedStdioClientTest, AReaderThatIsSlowDoesNotExtendTheTimeout) {
    const std::vector<uint8_t> payload(1'000'000, 'x');
    std::atomic<bool> stop{false};
    std::thread reader([&] {
        while (!stop && !read_some(8192).empty()) {
            std::this_thread::sleep_for(50ms);
        }
    });
    // Whole, it would take the reader about 6 s.
    auto write = write_in_background(payload, 300);

    const bool ended = write.wait_for(3s) == std::future_status::ready;
    stop = true;
    client_.close_stdin();  // the reader sees the end of the file
    reader.join();
    close_read_end();
    EXPECT_TRUE(ended) << "each read by the provider gave the write more time";
    EXPECT_FALSE(write.get());
}

TEST_F(FramedStdioClientTest, AWriteThatWaitsEndsWhenTheProviderIsGone) {
    const std::vector<uint8_t> payload(kLarge, 'x');
    auto write = write_in_background(payload, 20'000);
    std::this_thread::sleep_for(50ms);  // the pipe is full by now
    close_read_end();

    ASSERT_EQ(write.wait_for(5s), std::future_status::ready);
    EXPECT_FALSE(write.get());
    EXPECT_NE(client_.last_error(), "Timeout writing frame");
}

}  // namespace
}  // namespace provider
}  // namespace anolis
