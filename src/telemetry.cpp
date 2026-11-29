#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#else
#include <unistd.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
using Microseconds = std::chrono::microseconds;
using Nanoseconds = std::chrono::nanoseconds;
using Frame = std::array<std::uint8_t, 64>;

enum class Policy { block, drop_oldest };

class Delay {
public:
    Delay() = default;
    Delay(const Delay&) = delete;
    Delay& operator=(const Delay&) = delete;

#ifdef _WIN32
    ~Delay() {
        if (timer_ != nullptr) {
            CloseHandle(timer_);
        }
    }
#endif

    void until(Clock::time_point target) const {
#ifdef _WIN32
        if (timer_ != nullptr) {
            for (auto now = Clock::now(); now < target; now = Clock::now()) {
                using TimerTicks = std::chrono::duration<long long, std::ratio<1, 10000000>>;
                LARGE_INTEGER due;
                due.QuadPart = -std::chrono::ceil<TimerTicks>(target - now).count();
                if (!SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)
                    || WaitForSingleObject(timer_, INFINITE) != WAIT_OBJECT_0) {
                    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                            "wait for high-resolution timer");
                }
            }
            return;
        }
#endif
        std::this_thread::sleep_until(target);
    }

private:
#ifdef _WIN32
    HANDLE timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_MODIFY_STATE | SYNCHRONIZE);
#endif
};

std::uint64_t nanoseconds(Clock::duration duration) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<Nanoseconds>(duration).count());
}

std::uint64_t timestamp(Clock::time_point time) {
    return nanoseconds(time.time_since_epoch());
}

void encode(Frame& frame, std::size_t offset, std::uint64_t value) {
    for (std::size_t byte = 0; byte < 8; ++byte) {
        frame[offset + byte] = static_cast<std::uint8_t>(value >> (8 * byte));
    }
}

std::uint64_t decode(const Frame& frame, std::size_t offset) {
    std::uint64_t value = 0;
    for (std::size_t byte = 0; byte < 8; ++byte) {
        value |= std::uint64_t{frame[offset + byte]} << (8 * byte);
    }
    return value;
}

Frame make_frame(std::uint64_t sequence, std::uint64_t sampled_ns, std::uint64_t scheduled_ns) {
    Frame frame{};
    encode(frame, 0, sequence);
    encode(frame, 8, sampled_ns);
    encode(frame, 16, scheduled_ns);
    for (std::size_t index = 24; index < frame.size(); ++index) {
        frame[index] = static_cast<std::uint8_t>(sequence * 17 + index);
    }
    return frame;
}

void binary_streams() {
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) < 0 || _setmode(_fileno(stdout), _O_BINARY) < 0) {
        throw std::system_error(errno, std::generic_category(), "set binary pipe mode");
    }
#else
    if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        throw std::system_error(errno, std::generic_category(), "ignore SIGPIPE");
    }
#endif
}

void write_frame(const Frame& frame) {
    std::size_t offset = 0;
    while (offset < frame.size()) {
        const auto length = static_cast<unsigned>(frame.size() - offset);
#ifdef _WIN32
        const auto count = _write(_fileno(stdout), frame.data() + offset, length);
#else
        const auto count = ::write(STDOUT_FILENO, frame.data() + offset, length);
#endif
        if (count == 0) {
            throw std::runtime_error("telemetry pipe write made no progress");
        }
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::system_error(errno, std::generic_category(), "write telemetry pipe");
        }
        offset += static_cast<std::size_t>(count);
    }
}

bool read_frame(Frame& frame) {
    std::size_t offset = 0;
    while (offset < frame.size()) {
        const auto length = static_cast<unsigned>(frame.size() - offset);
#ifdef _WIN32
        const auto count = _read(_fileno(stdin), frame.data() + offset, length);
#else
        const auto count = ::read(STDIN_FILENO, frame.data() + offset, length);
#endif
        if (count == 0) {
            if (offset != 0) {
                throw std::runtime_error("truncated telemetry frame");
            }
            return false;
        }
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::system_error(errno, std::generic_category(), "read telemetry pipe");
        }
        offset += static_cast<std::size_t>(count);
    }
    return true;
}

struct QueueStats {
    std::size_t high_water = 0;
    std::uint64_t dropped = 0;
    std::uint64_t blocked_pushes = 0;
    std::uint64_t blocked_ns = 0;
};

class Buffer {
public:
    Buffer(std::size_t capacity, Policy policy) : records_(capacity), policy_(policy) {}

    bool push(const Frame& frame) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (policy_ == Policy::block && size_ == records_.size() && !closed_) {
            const auto start = Clock::now();
            writable_.wait(lock, [this] { return closed_ || size_ < records_.size(); });
            ++stats_.blocked_pushes;
            stats_.blocked_ns += nanoseconds(Clock::now() - start);
        }
        if (closed_) {
            return false;
        }
        if (size_ == records_.size()) {
            head_ = (head_ + 1) % records_.size();
            --size_;
            ++stats_.dropped;
        }
        records_[(head_ + size_) % records_.size()] = frame;
        ++size_;
        stats_.high_water = std::max(stats_.high_water, size_);
        lock.unlock();
        readable_.notify_one();
        return true;
    }

    bool pop(Frame& frame) {
        std::unique_lock<std::mutex> lock(mutex_);
        readable_.wait(lock, [this] { return closed_ || size_ != 0; });
        if (size_ == 0) {
            return false;
        }
        frame = records_[head_];
        head_ = (head_ + 1) % records_.size();
        --size_;
        lock.unlock();
        writable_.notify_one();
        return true;
    }

    void close() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
        }
        readable_.notify_all();
        writable_.notify_all();
    }

    QueueStats stats() const { return stats_; }  // Read after joining the generator.

private:
    std::vector<Frame> records_;
    Policy policy_;
    std::mutex mutex_;
    std::condition_variable readable_;
    std::condition_variable writable_;
    std::size_t head_ = 0;
    std::size_t size_ = 0;
    bool closed_ = false;
    QueueStats stats_;
};

void produce(Policy policy, std::uint64_t count, std::size_t capacity, Microseconds interval) {
    Buffer buffer(capacity, policy);
    std::exception_ptr generation_error;
    Clock::time_point start;
    std::thread generator([&] {
        try {
            const Delay delay;
            start = Clock::now();
            auto scheduled = start;
            for (std::uint64_t seq = 0; seq < count; ++seq) {
                if (interval.count() != 0) {
                    delay.until(scheduled);
                }
                const auto sampled = Clock::now();
                if (!buffer.push(make_frame(seq, timestamp(sampled), timestamp(scheduled)))) {
                    break;
                }
                scheduled += interval;
            }
        } catch (...) {
            generation_error = std::current_exception();
        }
        buffer.close();
    });

    std::uint64_t sent = 0;
    try {
        Frame frame;
        while (buffer.pop(frame)) {
            write_frame(frame);
            ++sent;
        }
    } catch (...) {
        buffer.close();
        generator.join();
        throw;
    }
    generator.join();
    if (generation_error) {
        std::rethrow_exception(generation_error);
    }
    const auto stats = buffer.stats();
    std::cerr << "{\"start_ns\":" << timestamp(start) << ",\"generated\":" << count
              << ",\"sent\":" << sent << ",\"dropped\":" << stats.dropped
              << ",\"buffer_high_water\":" << stats.high_water
              << ",\"blocked_pushes\":" << stats.blocked_pushes
              << ",\"blocked_ns\":" << stats.blocked_ns << "}\n";
}

std::uint64_t percentile(std::vector<std::uint64_t>& values, std::size_t percent) {
    const auto rank = (percent * values.size() + 99) / 100 - 1;
    auto nth = values.begin() + static_cast<std::ptrdiff_t>(rank);
    std::nth_element(values.begin(), nth, values.end());
    return *nth;
}

void consume(std::uint64_t expected, Microseconds service_time) {
    const Delay delay;
    std::vector<std::uint64_t> latencies;
    std::vector<std::uint64_t> schedule_latencies;
    latencies.reserve(static_cast<std::size_t>(expected));
    schedule_latencies.reserve(static_cast<std::size_t>(expected));
    std::uint64_t next = 0;
    std::uint64_t missing = 0;
    std::uint64_t finished = 0;
    Frame frame;
    while (read_frame(frame)) {
        const auto seq = decode(frame, 0);
        const auto sampled = decode(frame, 8);
        const auto scheduled = decode(frame, 16);
        if (seq < next || seq >= expected || scheduled > sampled || frame != make_frame(seq, sampled, scheduled)) {
            throw std::runtime_error("invalid or out-of-order telemetry frame");
        }
        missing += seq - next;
        next = seq + 1;
        if (service_time.count() != 0) {
            delay.until(Clock::now() + service_time);
        }
        finished = timestamp(Clock::now());
        if (finished < sampled) {
            throw std::runtime_error("producer and consumer timestamps are incompatible");
        }
        latencies.push_back(finished - sampled);
        schedule_latencies.push_back(finished - scheduled);
    }
    if (latencies.empty()) {
        throw std::runtime_error("no telemetry frames received");
    }
    missing += expected - next;
    const auto p50 = percentile(latencies, 50);
    const auto p95 = percentile(latencies, 95);
    const auto p99 = percentile(latencies, 99);
    const auto schedule_p95 = percentile(schedule_latencies, 95);
    std::cout << "{\"received\":" << latencies.size() << ",\"missing\":" << missing
              << ",\"finished_ns\":" << finished << ",\"latency_p50_ns\":" << p50
              << ",\"latency_p95_ns\":" << p95 << ",\"latency_p99_ns\":" << p99
              << ",\"schedule_to_completion_p95_ns\":" << schedule_p95 << "}\n";
}

std::uint64_t number(std::string_view text, std::uint64_t min, std::uint64_t max) {
    std::uint64_t value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value < min || value > max) {
        throw std::invalid_argument("numeric argument is invalid or out of range");
    }
    return value;
}

Policy parse_policy(std::string_view text) {
    if (text == "block") {
        return Policy::block;
    }
    if (text == "drop-oldest") {
        return Policy::drop_oldest;
    }
    throw std::invalid_argument("policy must be block or drop-oldest");
}

Microseconds parse_delay(std::string_view text) {
    return Microseconds{static_cast<Microseconds::rep>(number(text, 0, 1000000))};
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 6 && std::string_view{argv[1]} == "produce") {
            binary_streams();
            produce(parse_policy(argv[2]), number(argv[3], 1, 1000000),
                    static_cast<std::size_t>(number(argv[4], 1, 100000)),
                    parse_delay(argv[5]));
        } else if (argc == 4 && std::string_view{argv[1]} == "consume") {
            binary_streams();
            consume(number(argv[2], 1, 1000000), parse_delay(argv[3]));
        } else {
            std::cerr << "usage: telemetry_ipc produce POLICY RECORDS CAPACITY INTERVAL_US\n"
                         "       telemetry_ipc consume RECORDS SERVICE_US\n";
            return 2;
        }
    } catch (const std::exception& error) {
        std::cerr << "telemetry_ipc: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
