// POSIX isolated-worker transport for the IPC v2 client.
//
// Mirrors the Windows transport contract: three unidirectional pipes carry
// commands, responses and events, the worker inherits only those three
// descriptors, and reads/writes poll with a short timeout so Stop() can wake
// blocked callers without closing an in-flight descriptor.
#ifndef _WIN32

#include "runtime/InferenceClient.hpp"

#include "ipc/PipeIo.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace aila::runtime {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

constexpr int kPollSliceMs = 1;

std::string sys_error(const char* operation) {
    std::string error = operation;
    error += " failed with errno ";
    error += std::to_string(errno);
    error += ": ";
    error += std::strerror(errno);
    return error;
}

class Fd {
public:
    Fd() = default;
    explicit Fd(int value) : value_(value) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : value_(other.release()) {}
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) reset(other.release());
        return *this;
    }
    ~Fd() { reset(); }

    int get() const noexcept { return value_; }
    explicit operator bool() const noexcept { return value_ >= 0; }
    int release() noexcept {
        const int value = value_;
        value_ = -1;
        return value;
    }
    void reset(int value = -1) noexcept {
        if (value_ >= 0) ::close(value_);
        value_ = value;
    }

private:
    int value_ = -1;
};

bool ordinary_component(const fs::path& path, bool directory) {
    struct stat info;
    if (::lstat(path.c_str(), &info) != 0) return false;
    if (S_ISLNK(info.st_mode)) return false;
    return directory ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode);
}

void verify_components(const fs::path& path) {
    fs::path current = path.root_path();
    if (current.empty() || !ordinary_component(current, true)) {
        throw std::runtime_error("Runtime root must be an ordinary absolute directory");
    }
    for (const auto& component : path.relative_path()) {
        current /= component;
        if (!ordinary_component(current, true)) {
            throw std::runtime_error("Runtime path contains a missing directory or symlink");
        }
    }
}

struct LaunchPaths {
    fs::path runtime;
    fs::path worker;
};

LaunchPaths validate_paths(const fs::path& runtime, const fs::path& executable) {
    LaunchPaths result;
    result.runtime = fs::absolute(runtime).lexically_normal();
    result.worker = fs::absolute(executable).lexically_normal();
    verify_components(result.runtime);
    if (result.worker.parent_path() != result.runtime) {
        throw std::runtime_error("Worker must reside directly in the isolated runtime directory");
    }
    if (!ordinary_component(result.worker, false)) {
        throw std::runtime_error("Worker is not an ordinary file");
    }
    if (::access(result.worker.c_str(), X_OK) != 0) {
        throw std::runtime_error("Worker is not executable");
    }
    return result;
}

fs::path require_worker_executable(const fs::path& runtime) {
    const fs::path worker = fs::absolute(runtime).lexically_normal() / "AilaWorker";
    if (!fs::exists(worker)) {
        throw std::runtime_error("AilaWorker was not found in the runtime directory");
    }
    return worker;
}

void make_pipe(Fd& read_end, Fd& write_end) {
    int descriptors[2] = {-1, -1};
    if (::pipe2(descriptors, O_CLOEXEC) != 0) throw std::runtime_error(sys_error("pipe2"));
    read_end.reset(descriptors[0]);
    write_end.reset(descriptors[1]);
}

const char* current_path() {
    const char* value = std::getenv("PATH");
    return value ? value : "";
}

class PosixPipeTransport final : public InferenceTransport {
public:
    Fd commandWrite;
    Fd responseRead;
    Fd eventRead;
    pid_t pid = -1;

    ~PosixPipeTransport() override {
        Stop(true);
        if (pid > 0) {
            int status = 0;
            for (int attempt = 0; attempt < 2000; ++attempt) {
                const pid_t result = ::waitpid(pid, &status, WNOHANG);
                if (result == pid || (result < 0 && errno != EINTR)) { pid = -1; break; }
                std::this_thread::sleep_for(1ms);
            }
            if (pid > 0) {
                ::kill(pid, SIGKILL);
                (void)::waitpid(pid, &status, 0);
                pid = -1;
            }
        }
    }

    bool ReadResponse(ipc::Frame& frame, std::string& error) override {
        const bool first = firstResponse;
        const bool result = Read(responseRead.get(), wire::Channel::Response, first, frame, error);
        firstResponse = false;
        return result;
    }

    bool ReadEvent(ipc::Frame& frame, std::string& error) override {
        return Read(eventRead.get(), wire::Channel::Event, false, frame, error);
    }

    bool WriteCommand(const ipc::Frame& frame, std::string& error) override {
        wire::Limits limits;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopped_) { error = "Inference pipe is closed"; return false; }
            limits = limits_;
        }
        std::vector<std::byte> bytes;
        wire::ValidationError validation;
        if (!wire::encode_frame(frame, bytes, validation, wire::frame_bounds(wire::Channel::Command, limits))) {
            error = validation.message;
            return false;
        }
        return WriteAll(bytes.data(), bytes.size(), error);
    }

    void SetLimits(const wire::Limits& limits) override {
        std::lock_guard<std::mutex> lock(mutex_);
        limits_ = limits;
    }

    void Stop(bool force) noexcept override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopped_ = true;
        }
        changed_.notify_all();
        if (force && pid > 0) ::kill(pid, SIGKILL);
    }

    bool WaitForExit(std::chrono::milliseconds timeout, std::string& error) override {
        if (pid <= 0) return true;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        int status = 0;
        for (;;) {
            const pid_t result = ::waitpid(pid, &status, WNOHANG);
            if (result == pid) {
                pid = -1;
                if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                    error = "Worker exit code " + std::to_string(
                        WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
                    return false;
                }
                return true;
            }
            if (result < 0 && errno != EINTR) {
                error = sys_error("waitpid");
                return false;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                error = "Worker process exit timed out";
                return false;
            }
            std::this_thread::sleep_for(1ms);
        }
    }

private:
    bool WriteAll(const std::byte* data, size_t size, std::string& error) {
        size_t offset = 0;
        while (offset < size) {
            if (Stopped()) { error = "Inference pipe is closed"; return false; }
            const ssize_t written = ::write(commandWrite.get(), data + offset, size - offset);
            if (written > 0) {
                offset += static_cast<size_t>(written);
                continue;
            }
            if (written < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                error = sys_error("write");
                return false;
            }
            WaitFor(1ms, commandWrite.get(), POLLOUT);
        }
        return true;
    }

    bool Stopped() {
        std::lock_guard<std::mutex> lock(mutex_);
        return stopped_;
    }

    void WaitFor(std::chrono::milliseconds timeout, int fd, short events) {
        struct pollfd descriptor { fd, events, 0 };
        const int ready = ::poll(&descriptor, 1, static_cast<int>(timeout.count()));
        if (ready < 0 && errno != EINTR) {
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait_for(lock, timeout, [&] { return stopped_; });
        }
    }

    bool ReadAvailable(int fd, std::byte* destination, size_t count, std::string& error) {
        size_t offset = 0;
        while (offset != count) {
            if (Stopped()) { error = "Inference pipe is closed"; return false; }
            struct pollfd descriptor { fd, POLLIN, 0 };
            const int ready = ::poll(&descriptor, 1, kPollSliceMs);
            if (ready < 0) {
                if (errno == EINTR) continue;
                error = sys_error("poll");
                return false;
            }
            if (ready == 0) continue;
            // POLLHUP can be reported together with buffered data (the worker
            // wrote its terminal frame and exited). Drain the data first and
            // only treat HUP as EOF once read() returns 0.
            if (!(descriptor.revents & POLLIN)) {
                if (descriptor.revents & (POLLERR | POLLNVAL)) {
                    error = "Inference pipe reported an error";
                    return false;
                }
                if (descriptor.revents & POLLHUP) {
                    error = "Inference pipe closed unexpectedly";
                    return false;
                }
                continue;
            }
            const ssize_t read = ::read(fd, destination + offset, count - offset);
            if (read > 0) {
                offset += static_cast<size_t>(read);
                continue;
            }
            if (read == 0) {
                error = "Inference pipe closed unexpectedly";
                return false;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                error = sys_error("read");
                return false;
            }
        }
        return true;
    }

    bool Read(int fd, wire::Channel channel, bool bootstrap, ipc::Frame& frame, std::string& error) {
        std::array<std::byte, 8> prefix{};
        if (!ReadAvailable(fd, prefix.data(), prefix.size(), error)) return false;
        wire::FrameBounds bounds;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            bounds = bootstrap ? wire::bootstrap_bounds() : wire::frame_bounds(channel, limits_);
        }
        wire::FrameSizes sizes;
        wire::ValidationError validation;
        if (!wire::inspect_prefix(prefix.data(), prefix.size(), sizes, validation, bounds)) {
            throw InferenceClientError(ClientErrorCode::ProtocolError, validation.message, validation.code);
        }
        std::vector<std::byte> bytes(sizes.totalBytes);
        std::copy(prefix.begin(), prefix.end(), bytes.begin());
        if (!ReadAvailable(fd, bytes.data() + prefix.size(), bytes.size() - prefix.size(), error)) return false;
        if (!wire::decode_frame(bytes, frame, validation, bounds)) {
            throw InferenceClientError(validation.code == wire::ErrorCode::UnsupportedProtocol
                    ? ClientErrorCode::RemoteError : ClientErrorCode::ProtocolError,
                validation.message, validation.code);
        }
        return true;
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    wire::Limits limits_;
    bool stopped_ = false;
    bool firstResponse = true;
};

} // namespace

std::shared_ptr<InferenceTransport> StartInferencePipeTransport(
    const fs::path& runtimeDirectory, const fs::path& workerExecutable,
    const std::string& buildId, ExpectedInferenceIdentity& expected) {
    const auto selectedWorker = workerExecutable.empty()
        ? require_worker_executable(runtimeDirectory) : workerExecutable;
    const auto validated = validate_paths(runtimeDirectory, selectedWorker);

    auto transport = std::make_shared<PosixPipeTransport>();
    Fd commandRead, responseWrite, eventWrite;
    make_pipe(commandRead, transport->commandWrite);
    make_pipe(transport->responseRead, responseWrite);
    make_pipe(transport->eventRead, eventWrite);

    // Non-blocking parent ends so Stop() can wake blocked writers; the child
    // ends are separate file descriptions and keep blocking semantics.
    for (int fd : {transport->commandWrite.get(), transport->responseRead.get(), transport->eventRead.get()}) {
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    const std::string childCommand = std::to_string(commandRead.get());
    const std::string childResponse = std::to_string(responseWrite.get());
    const std::string childEvent = std::to_string(eventWrite.get());
    std::vector<std::string> arguments{
        validated.worker.string(), "--ffi-worker-v2",
        "--command-read-handle", childCommand,
        "--response-write-handle", childResponse,
        "--event-write-handle", childEvent};
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1);
    for (auto& argument : arguments) argv.push_back(argument.data());
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    if (::posix_spawn_file_actions_init(&actions) != 0) {
        throw std::runtime_error("posix_spawn_file_actions_init failed");
    }
    const auto cleanup_actions = [&] { ::posix_spawn_file_actions_destroy(&actions); };
    // dup2(fd, fd) clears FD_CLOEXEC without moving the descriptor, so the
    // worker inherits exactly the three protocol descriptors.
    for (int fd : {commandRead.get(), responseWrite.get(), eventWrite.get()}) {
        if (::posix_spawn_file_actions_adddup2(&actions, fd, fd) != 0) {
            cleanup_actions();
            throw std::runtime_error("posix_spawn_file_actions_adddup2 failed");
        }
    }
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 29))
    (void)::posix_spawn_file_actions_addchdir_np(&actions, validated.runtime.c_str());
#endif

    pid_t pid = -1;
    const int spawn = ::posix_spawn(&pid, validated.worker.c_str(), &actions, nullptr,
                                    argv.data(), environ);
    cleanup_actions();
    if (spawn != 0) {
        errno = spawn;
        throw std::runtime_error(sys_error("posix_spawn"));
    }
    transport->pid = pid;

    // The child owns its ends now; keeping them open in the parent would stop
    // EOF detection when the worker exits.
    commandRead.reset();
    responseWrite.reset();
    eventWrite.reset();

    expected.buildId = buildId;
    expected.executable = validated.worker.string();
    expected.runtimeDirectory = validated.runtime.string();
    expected.currentDirectory = validated.runtime.string();
    expected.path = current_path();
    return transport;
}

} // namespace aila::runtime

#endif
