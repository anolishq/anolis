/**
 * @file framed_stdio_client.cpp
 * @brief Cross-platform framed stdio transport used for runtime-to-provider RPCs.
 *
 * This transport is intentionally simple: one reader, one writer, length-prefixed
 * frames, and explicit timeout/error reporting for the higher-level provider
 * client. Writes do not block, since a provider that hangs leaves the pipe full.
 */

#include "framed_stdio_client.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

namespace anolis {
namespace provider {

namespace {
// Invalid handle value for each platform
#ifdef _WIN32
constexpr FramedStdioClient::PipeHandle kInvalidHandle = nullptr;
#else
constexpr FramedStdioClient::PipeHandle kInvalidHandle = -1;
#endif
}  // namespace

FramedStdioClient::FramedStdioClient() : stdin_write_(kInvalidHandle), stdout_read_(kInvalidHandle) {}

FramedStdioClient::~FramedStdioClient() {
    // Note: Handles closed by ProviderProcess, not here
}

bool FramedStdioClient::set_handles(PipeHandle stdin_write, PipeHandle stdout_read) {
    stdin_write_ = stdin_write;
    stdout_read_ = stdout_read;
    // Only this end of the pipe: the provider's reads still block.
#ifdef _WIN32
    DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
    if (!SetNamedPipeHandleState(stdin_write_, &mode, NULL, NULL)) {
        error_ = "Cannot make the stdin pipe non-blocking: " + std::to_string(GetLastError());
        return false;
    }
#else
    const int flags = fcntl(stdin_write_, F_GETFL);
    if (flags < 0 || fcntl(stdin_write_, F_SETFL, flags | O_NONBLOCK) < 0) {
        error_ = "Cannot make the stdin pipe non-blocking: " + std::string(strerror(errno));
        return false;
    }
#endif
    return true;
}

bool FramedStdioClient::write_frame(const uint8_t *data, size_t len, int timeout_ms) {
    if (len > kMaxFrameSize) {
        error_ = "Frame too large: " + std::to_string(len) + " bytes";
        return false;
    }

    // Frame boundaries are encoded explicitly so protobuf payloads can remain
    // binary and do not depend on line buffering or delimiter escaping.
    uint32_t len32 = static_cast<uint32_t>(len);
    uint8_t len_buf[4];
    len_buf[0] = (len32 >> 0) & 0xFF;
    len_buf[1] = (len32 >> 8) & 0xFF;
    len_buf[2] = (len32 >> 16) & 0xFF;
    len_buf[3] = (len32 >> 24) & 0xFF;

    Deadline deadline;
    if (timeout_ms >= 0) {
        deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    }

    // Write length prefix using write_exact
    if (!write_exact(len_buf, 4, deadline)) {
        return false;
    }

    // Write payload using write_exact
    if (len > 0) {
        if (!write_exact(data, len, deadline)) {
            return false;
        }
    }

    return true;
}

bool FramedStdioClient::read_frame(std::vector<uint8_t> &out, int timeout_ms) {
    mid_frame_ = false;
    // Read uint32_le length prefix
    uint8_t len_buf[4];
    if (!read_exact(len_buf, 4, timeout_ms)) {
        if (error_.empty()) {
            error_ = "EOF reading frame length";
        }
        return false;
    }

    uint32_t len = (uint32_t(len_buf[0]) << 0) | (uint32_t(len_buf[1]) << 8) | (uint32_t(len_buf[2]) << 16) |
                   (uint32_t(len_buf[3]) << 24);

    mid_frame_ = true;  // until the payload is in
    if (len > kMaxFrameSize) {
        error_ = "Frame too large: " + std::to_string(len) + " bytes";
        return false;
    }

    // Read payload
    out.resize(len);
    if (len > 0) {
        if (!read_exact(out.data(), len, timeout_ms)) {
            if (error_.empty()) {
                error_ = "EOF reading frame payload";
            }
            return false;
        }
    }

    mid_frame_ = false;
    return true;
}

bool FramedStdioClient::wait_for_data(int timeout_ms) {
    error_.clear();
#ifdef _WIN32
    auto start = std::chrono::steady_clock::now();
    while (true) {
        DWORD bytes_available = 0;
        if (!PeekNamedPipe(stdout_read_, NULL, 0, NULL, &bytes_available, NULL)) {
            error_ = "PeekNamedPipe failed: " + std::to_string(GetLastError());
            return false;
        }

        if (bytes_available > 0) {
            return true;
        }

        if (timeout_ms <= 0) {
            return false;
        }

        auto elapsed = std::chrono::steady_clock::now() - start;
        if (std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() >= timeout_ms) {
            return false;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
#else
    if (stdout_read_ < 0) {
        error_ = "Invalid stdout pipe";
        return false;
    }

    struct pollfd pfd;
    pfd.fd = stdout_read_;
    pfd.events = POLLIN;
    // A signal always ends poll(), SA_RESTART or not, and is no fault of the
    // pipe: wait out what is left (#559).
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    int result = poll(&pfd, 1, timeout_ms);
    while (result < 0 && errno == EINTR) {
        const auto left =
            std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        result = poll(&pfd, 1, left > 0 ? static_cast<int>(left) : 0);
    }
    if (result < 0) {
        error_ = "poll failed: " + std::string(strerror(errno));
        return false;
    }
    if (result == 0) {
        return false;
    }

    if ((pfd.revents & POLLIN) != 0) {
        return true;
    }
    if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
        error_ = "poll error on stdout pipe";
    }
    return false;
#endif
}

bool FramedStdioClient::write_exact(const uint8_t *buf, size_t n, const Deadline &deadline) {
    size_t total = 0;

    while (total < n) {
        if (deadline && std::chrono::steady_clock::now() >= *deadline) {
            error_ = "Timeout writing frame";
            return false;
        }

#ifdef _WIN32
        // A write that does not fit may take nothing at all, so a large frame
        // goes in pieces that fit once the provider has read.
        constexpr size_t kPiece = 4096;
        DWORD written = 0;
        if (!WriteFile(stdin_write_, buf + total, static_cast<DWORD>((std::min)(n - total, kPiece)), &written, NULL)) {
            error_ = "Write failed: " + std::to_string(GetLastError());
            return false;
        }
        if (written == 0) {
            // The pipe is full, and nothing can wait for room in it.
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        total += written;
#else
        ssize_t w = write(stdin_write_, buf + total, n - total);
        if (w < 0) {
            if (errno == EINTR) {
                // Interrupted by signal, retry
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                // The pipe is full. Whatever ends the wait, the next turn of the
                // loop finds out: the deadline, room, or a provider that is gone.
                struct pollfd pfd = {stdin_write_, POLLOUT, 0};
                int wait_ms = -1;
                if (deadline) {
                    const auto left =
                        std::chrono::ceil<std::chrono::milliseconds>(*deadline - std::chrono::steady_clock::now());
                    wait_ms = static_cast<int>(std::max<std::chrono::milliseconds::rep>(left.count(), 0));
                }
                if (poll(&pfd, 1, wait_ms) < 0 && errno != EINTR) {
                    error_ = "poll failed: " + std::string(strerror(errno));
                    return false;
                }
                continue;
            }
            if (errno == EPIPE) {
                error_ = "Broken pipe (provider terminated)";
            } else {
                error_ = "Write failed: " + std::string(strerror(errno));
            }
            return false;
        }
        if (w == 0) {
            // Unexpected: pipe closed?
            error_ = "Write returned 0 bytes";
            return false;
        }
        total += w;
#endif
    }
    return true;
}

bool FramedStdioClient::read_exact(uint8_t *buf, size_t n, int timeout_ms) {
    size_t total = 0;
    auto start_time = std::chrono::steady_clock::now();

    while (total < n) {
        // Apply the timeout across the entire read, not per individual chunk.
        if (timeout_ms >= 0) {
            auto elapsed = std::chrono::steady_clock::now() - start_time;
            auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();

            if (elapsed_ms >= timeout_ms) {
                if (error_.empty()) {
                    error_ = "Timeout reading frame";
                }
                return false;
            }

            int remaining_ms = static_cast<int>(timeout_ms - elapsed_ms);
            if (!wait_for_data(remaining_ms)) {
                if (error_.empty()) {
                    error_ = "Timeout waiting for data chunk";
                }
                return false;
            }
        }

#ifdef _WIN32
        DWORD read = 0;
        if (!ReadFile(stdout_read_, buf + total, static_cast<DWORD>(n - total), &read, NULL)) {
            error_ = "Read failed: " + std::to_string(GetLastError());
            return false;
        }
        if (read == 0) {
            // EOF
            return false;
        }
        total += read;
        mid_frame_ = true;
#else
        ssize_t r = read(stdout_read_, buf + total, n - total);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            error_ = "Read failed: " + std::string(strerror(errno));
            return false;
        }
        if (r == 0) {
            // EOF
            return false;
        }
        total += r;
        mid_frame_ = true;
#endif
    }
    return true;
}

void FramedStdioClient::close_stdin() {
#ifdef _WIN32
    if (stdin_write_) {
        CloseHandle(stdin_write_);
        stdin_write_ = nullptr;
    }
#else
    if (stdin_write_ >= 0) {
        close(stdin_write_);
        stdin_write_ = -1;
    }
#endif
}

void FramedStdioClient::close_stdout() {
#ifdef _WIN32
    if (stdout_read_) {
        CloseHandle(stdout_read_);
        stdout_read_ = nullptr;
    }
#else
    if (stdout_read_ >= 0) {
        close(stdout_read_);
        stdout_read_ = -1;
    }
#endif
}

}  // namespace provider
}  // namespace anolis
