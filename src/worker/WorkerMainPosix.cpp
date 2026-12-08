// POSIX entry point for the isolated Aila worker process (IPC v1 and v2).
//
// The Windows build passes inherited HANDLE values on the command line; here the
// parent passes inherited file descriptors with the same frame protocol.
#ifndef _WIN32

#include "aila_api.h"
#include "ipc/IpcProtocol.hpp"
#include "ipc/PipeIo.hpp"
#include "utils/EnvUtils.hpp"
#include "worker/CApiWorkerEngine.hpp"
#include "worker/InferenceWorkerMain.hpp"
#include "worker/SharedInferenceEngine.hpp"
#include "worker/WorkerDispatcher.hpp"
#include "simdjson.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <unistd.h>

#ifndef AILA_BUILD_ID
#error "AilaWorker requires the deterministic AILA_BUILD_ID compile definition"
#endif

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

class UniqueFd {
public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    UniqueFd(UniqueFd&& other) noexcept : fd_(other.release()) {}
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) reset(other.release());
        return *this;
    }
    ~UniqueFd() { reset(); }

    int get() const noexcept { return fd_; }
    explicit operator bool() const noexcept { return fd_ >= 0; }
    int release() noexcept {
        const int fd = fd_;
        fd_ = -1;
        return fd;
    }
    void reset(int fd = -1) noexcept {
        if (fd_ >= 0) ::close(fd_);
        fd_ = fd;
    }

private:
    int fd_ = -1;
};

struct Handles {
    UniqueFd command_read;
    UniqueFd response_write;
    UniqueFd event_write;
    bool inference_v2 = false;
};

std::string json_string(std::string_view value) {
    constexpr char hex[] = "0123456789abcdef";
    std::string result = "\"";
    for (const unsigned char character : value) {
        switch (character) {
            case '"': result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\b': result += "\\b"; break;
            case '\f': result += "\\f"; break;
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            default:
                if (character < 0x20) {
                    result += "\\u00";
                    result += hex[character >> 4];
                    result += hex[character & 0x0f];
                } else {
                    result += static_cast<char>(character);
                }
                break;
        }
    }
    result += '"';
    return result;
}

int parse_fd(const char* value) {
    if (value == nullptr || *value == '\0' || *value == '-') {
        throw std::runtime_error("missing or invalid inherited descriptor value");
    }
    char* end = nullptr;
    errno = 0;
    const long parsed = std::strtol(value, &end, 10);
    if (errno == ERANGE || end == value || *end != '\0' || parsed < 0) {
        throw std::runtime_error("invalid inherited descriptor value");
    }
    return static_cast<int>(parsed);
}

Handles parse_arguments(int argc, char** argv) {
    if (argc != 8 || argv == nullptr || argv[1] == nullptr ||
        (std::string_view(argv[1]) != "--ffi-worker" &&
         std::string_view(argv[1]) != "--ffi-worker-v2")) {
        throw std::runtime_error("invalid worker command line");
    }

    Handles handles;
    handles.inference_v2 = std::string_view(argv[1]) == "--ffi-worker-v2";
    for (int index = 2; index < argc; index += 2) {
        if (argv[index] == nullptr || argv[index + 1] == nullptr) {
            throw std::runtime_error("worker command line contains a missing option value");
        }
        const std::string_view option(argv[index]);
        if (option == "--command-read-handle") {
            if (handles.command_read) throw std::runtime_error("duplicate --command-read-handle option");
            handles.command_read = UniqueFd(parse_fd(argv[index + 1]));
        } else if (option == "--response-write-handle") {
            if (handles.response_write) throw std::runtime_error("duplicate --response-write-handle option");
            handles.response_write = UniqueFd(parse_fd(argv[index + 1]));
        } else if (option == "--event-write-handle") {
            if (handles.event_write) throw std::runtime_error("duplicate --event-write-handle option");
            handles.event_write = UniqueFd(parse_fd(argv[index + 1]));
        } else {
            throw std::runtime_error("unknown worker option");
        }
    }
    if (!handles.command_read || !handles.response_write || !handles.event_write) {
        throw std::runtime_error("worker did not receive all protocol descriptors");
    }
    return handles;
}

fs::path module_path() {
    return fs::read_symlink("/proc/self/exe");
}

std::string handshake_payload() {
    const fs::path executable = fs::absolute(module_path()).lexically_normal();
    const fs::path runtime = executable.parent_path().lexically_normal();
    const fs::path cwd = fs::absolute(fs::current_path()).lexically_normal();
    const char* path = std::getenv("PATH");
    return std::string("{") +
        "\"buildId\":" + json_string(AILA_BUILD_ID) + "," +
        "\"executable\":" + json_string(executable.string()) + "," +
        "\"runtimeDirectory\":" + json_string(runtime.string()) + "," +
        "\"currentDirectory\":" + json_string(cwd.string()) + "," +
        "\"path\":" + json_string(path ? path : "") +
        "}";
}

void send_frame(aila::ipc::PipeHandle handle, const aila::ipc::Frame& frame) {
    std::string error;
    if (!aila::ipc::write_frame(handle, frame, error)) {
        throw std::runtime_error(error);
    }
}

class EventWriter {
public:
    explicit EventWriter(aila::ipc::PipeHandle handle) : handle_(handle) {}

    void send(const aila::ipc::Frame& frame) {
        std::lock_guard<std::mutex> lock(mutex_);
        send_frame(handle_, frame);
    }

    void log(int level, const char* message) noexcept {
        if (level < 0 || level > 3 || message == nullptr) return;
        try {
            const std::string_view view(message);
            if (!simdjson::validate_utf8(view)) return;
            aila::ipc::Frame event;
            event.header.kind = "event";
            event.header.method = "log";
            event.header.payload_json =
                std::string("{\"level\":") + std::to_string(level) +
                ",\"message\":" + json_string(view) + "}";
            std::lock_guard<std::mutex> lock(mutex_);
            std::string error;
            (void)aila::ipc::write_frame(handle_, event, error);
        } catch (...) {}
    }

private:
    aila::ipc::PipeHandle handle_;
    std::mutex mutex_;
};

void worker_log_callback(int level, const char* message, void* user_data) noexcept {
    static_cast<EventWriter*>(user_data)->log(level, message);
}

class WorkerLogRegistration {
public:
    explicit WorkerLogRegistration(EventWriter& writer) {
        aila_set_log_callback(worker_log_callback, &writer);
    }
    ~WorkerLogRegistration() { aila_set_log_callback(nullptr, nullptr); }
};

bool command_eof(size_t available_before_read, const std::string& error) {
    return available_before_read == 0 &&
           (error.find("end of pipe") != std::string::npos ||
            error.find("end of file") != std::string::npos);
}

int run(const Handles& handles) {
    EventWriter event_writer(handles.event_write.get());
    WorkerLogRegistration log_registration(event_writer);
    aila::worker::WorkerDispatcher dispatcher(
        std::make_unique<aila::worker::CApiWorkerEngine>());

    aila::ipc::Frame handshake;
    handshake.header.kind = "handshake";
    handshake.header.payload_json = handshake_payload();
    send_frame(handles.response_write.get(), handshake);

    aila::ipc::Frame event;
    event.header.kind = "event";
    event.header.method = "log";
    event.header.payload_json = "{\"level\":1,\"message\":\"Aila worker ready\"}";
    event_writer.send(event);

    for (;;) {
        // A closed command descriptor (parent exit) must terminate the worker
        // cleanly instead of spinning on POLLHUP.
        if (!aila::ipc::wait_readable(handles.command_read.get(), -1)) {
            return 3;
        }
        size_t available = 0;
        std::string error;
        if (!aila::ipc::bytes_available(handles.command_read.get(), available, error)) {
            return 3;
        }

        aila::ipc::Frame command;
        if (!aila::ipc::read_frame(handles.command_read.get(), command, error)) {
            if (command_eof(available, error)) return 0;
            return 3;
        }
        if (command.header.method == "cancel") {
            continue;
        }

        if (aila::worker::WorkerDispatcher::is_stream_method(command.header.method)) {
            std::atomic_bool cancelled = false;
            std::atomic_bool finished = false;
            uint64_t emitted_event_count = 0;
            aila::ipc::Frame stream_response;
            std::thread inference([&] {
                stream_response = dispatcher.dispatch_stream(
                    command,
                    [&](const aila::ipc::Frame& stream_event) {
                        event_writer.send(stream_event);
                        ++emitted_event_count;
                        return true;
                    },
                    cancelled);
                finished.store(true, std::memory_order_release);
            });
            while (!finished.load(std::memory_order_acquire)) {
                size_t pending = 0;
                if (!aila::ipc::bytes_available(handles.command_read.get(), pending, error)) {
                    cancelled.store(true, std::memory_order_release);
                    break;
                }
                if (pending == 0) {
                    std::this_thread::sleep_for(1ms);
                    continue;
                }
                aila::ipc::Frame control;
                if (!aila::ipc::read_frame(handles.command_read.get(), control, error)) {
                    cancelled.store(true, std::memory_order_release);
                    break;
                }
                simdjson::dom::parser parser;
                simdjson::dom::element payload;
                uint64_t target = 0;
                if (control.header.kind != "request" || control.header.method != "cancel" ||
                    control.header.request_id != command.header.request_id ||
                    parser.parse(control.header.payload_json).get(payload) != simdjson::SUCCESS ||
                    payload["requestId"].get_uint64().get(target) != simdjson::SUCCESS ||
                    target != command.header.request_id) {
                    cancelled.store(true, std::memory_order_release);
                    break;
                }
                cancelled.store(true, std::memory_order_release);
            }
            inference.join();
            const uint64_t terminal_count = emitted_event_count + 1;
            if (terminal_count == 0 || terminal_count > aila::ipc::kMaxStreamEventCount) {
                throw std::runtime_error("stream emitted too many events");
            }
            if (stream_response.header.kind == "result") {
                simdjson::dom::parser parser;
                simdjson::dom::element payload;
                uint64_t declared_count = 0;
                if (parser.parse(stream_response.header.payload_json).get(payload) !=
                        simdjson::SUCCESS ||
                    payload["eventCount"].get_uint64().get(declared_count) !=
                        simdjson::SUCCESS ||
                    declared_count != terminal_count) {
                    throw std::runtime_error("stream result omitted terminal eventCount");
                }
            } else if (stream_response.header.kind == "error") {
                simdjson::dom::parser parser;
                simdjson::dom::element payload;
                int64_t code = 0;
                std::string_view message;
                if (parser.parse(stream_response.header.payload_json).get(payload) !=
                        simdjson::SUCCESS ||
                    payload["code"].get_int64().get(code) != simdjson::SUCCESS ||
                    payload["message"].get_string().get(message) != simdjson::SUCCESS ||
                    message.find('\0') != std::string_view::npos) {
                    throw std::runtime_error("stream error response schema was invalid");
                }
                stream_response.header.payload_json =
                    std::string("{\"code\":") + std::to_string(code) +
                    ",\"message\":" + json_string(message) +
                    ",\"eventCount\":" + std::to_string(terminal_count) + "}";
            } else {
                throw std::runtime_error("stream dispatcher returned an invalid response kind");
            }
            aila::ipc::Frame end = command;
            end.header.kind = "event";
            end.header.payload_json =
                std::string("{\"event\":\"end\",\"eventCount\":") +
                std::to_string(terminal_count) + "}";
            end.attachment.clear();
            event_writer.send(end);
            if (!aila::ipc::write_frame(handles.response_write.get(), stream_response, error)) {
                return 4;
            }
            continue;
        }

        bool should_shutdown = false;
        const aila::ipc::Frame response = dispatcher.dispatch(command, should_shutdown);
        if (!aila::ipc::write_frame(handles.response_write.get(), response, error)) {
            return 4;
        }
        if (should_shutdown) {
            return 0;
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    aila::env::configure_sycl_runtime_defaults();
    if (aila::env::disable_persistent_sycl_cache()) {
        std::fprintf(
            stderr,
            "[Aila] SYCL_CACHE_PERSISTENT was inherited enabled; forcing 0 "
            "(known runtime crash; set AILA_KEEP_SYCL_CACHE_PERSISTENT=1 to keep)\n");
    }
    try {
        Handles handles = parse_arguments(argc, argv);
        if (handles.inference_v2) {
            const fs::path executable = fs::absolute(module_path()).lexically_normal();
            aila::ipc::v2::Hello hello;
            hello.buildId = AILA_BUILD_ID;
            hello.executable = executable.string();
            hello.runtimeDirectory = executable.parent_path().string();
            hello.currentDirectory = fs::absolute(fs::current_path()).lexically_normal().string();
            const char* path = std::getenv("PATH");
            hello.path = path ? path : "";
            return aila::worker::RunInferenceWorker(
                handles.command_read.get(), handles.response_write.get(),
                handles.event_write.get(), std::move(hello),
                aila::worker::MakeSharedInferenceModelFactory());
        }
        return run(handles);
    } catch (...) {
        return 2;
    }
}

#endif
