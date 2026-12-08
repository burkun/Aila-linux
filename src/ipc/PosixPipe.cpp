// POSIX pipe/file-descriptor transport for the IPC frame protocol.
#ifndef _WIN32

#include "ipc/PipeIo.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <exception>
#include <limits>
#include <new>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace aila::ipc {
namespace {

constexpr size_t kFramePrefixBytes = 8;

std::string system_error(const char* operation) {
    std::string error = operation;
    error += " failed with errno ";
    error += std::to_string(errno);
    error += ": ";
    error += std::strerror(errno);
    return error;
}

bool validate_lengths(
    uint32_t header_bytes,
    uint32_t attachment_bytes,
    size_t& frame_bytes,
    std::string& error) {
    if (header_bytes > kMaxHeaderBytes) {
        error = "declared header length exceeds kMaxHeaderBytes";
        return false;
    }
    if (attachment_bytes > kMaxAttachmentBytes) {
        error = "declared attachment length exceeds kMaxAttachmentBytes";
        return false;
    }

    frame_bytes = kFramePrefixBytes;
    if (header_bytes > (std::numeric_limits<size_t>::max)() - frame_bytes) {
        error = "declared frame length overflows addressable size";
        return false;
    }
    frame_bytes += header_bytes;
    if (attachment_bytes > (std::numeric_limits<size_t>::max)() - frame_bytes) {
        error = "declared frame length overflows addressable size";
        return false;
    }
    frame_bytes += attachment_bytes;
    return true;
}

} // namespace

bool wait_readable(PipeHandle handle, int timeout_ms) {
    struct pollfd descriptor { handle, POLLIN, 0 };
    for (;;) {
        const int ready = ::poll(&descriptor, 1, timeout_ms);
        if (ready >= 0) return ready > 0;
        if (errno != EINTR) return false;
    }
}

bool bytes_available(PipeHandle handle, size_t& available, std::string& error) {
    int pending = 0;
    if (::ioctl(handle, FIONREAD, &pending) != 0) {
        error = system_error("ioctl(FIONREAD)");
        return false;
    }
    available = pending > 0 ? static_cast<size_t>(pending) : 0;
    return true;
}

bool write_all(PipeHandle handle, const void* data, size_t size, std::string& error) {
    error.clear();
    if (size != 0 && data == nullptr) {
        error = "write_all received a null buffer";
        return false;
    }

    const auto* bytes = static_cast<const std::byte*>(data);
    size_t offset = 0;
    while (offset < size) {
        const ssize_t written = ::write(handle, bytes + offset, size - offset);
        if (written < 0) {
            if (errno == EINTR) continue;
            error = system_error("write");
            return false;
        }
        if (written == 0) {
            error = "write succeeded without writing data";
            return false;
        }
        offset += static_cast<size_t>(written);
    }
    return true;
}

bool read_exact(PipeHandle handle, void* data, size_t size, std::string& error) {
    error.clear();
    if (size != 0 && data == nullptr) {
        error = "read_exact received a null buffer";
        return false;
    }

    auto* bytes = static_cast<std::byte*>(data);
    size_t offset = 0;
    while (offset < size) {
        const ssize_t read = ::read(handle, bytes + offset, size - offset);
        if (read < 0) {
            if (errno == EINTR) continue;
            error = system_error("read");
            return false;
        }
        if (read == 0) {
            error = "read returned end of pipe before the frame was complete";
            return false;
        }
        offset += static_cast<size_t>(read);
    }
    return true;
}

bool write_frame(PipeHandle handle, const Frame& frame, std::string& error) {
    error.clear();
    const std::vector<std::byte> encoded = encode_frame(frame);
    if (encoded.empty()) {
        error = "failed to encode frame for pipe write";
        return false;
    }
    return write_all(handle, encoded.data(), encoded.size(), error);
}

bool read_frame(PipeHandle handle, Frame& frame, std::string& error) {
    error.clear();

    std::array<std::byte, kFramePrefixBytes> prefix{};
    if (!read_exact(handle, prefix.data(), prefix.size(), error)) {
        return false;
    }

    const uint32_t header_bytes = read_u32_le(prefix.data());
    const uint32_t attachment_bytes = read_u32_le(prefix.data() + 4);
    size_t frame_bytes = 0;
    if (!validate_lengths(header_bytes, attachment_bytes, frame_bytes, error)) {
        return false;
    }

    try {
        std::vector<std::byte> encoded(frame_bytes);
        std::memcpy(encoded.data(), prefix.data(), prefix.size());
        if (frame_bytes > prefix.size() &&
            !read_exact(
                handle,
                encoded.data() + prefix.size(),
                frame_bytes - prefix.size(),
                error)) {
            return false;
        }

        Frame decoded;
        if (!decode_frame(encoded, decoded, error)) {
            return false;
        }
        frame = std::move(decoded);
        return true;
    } catch (const std::bad_alloc&) {
        error = "failed to allocate bounded frame buffer";
        return false;
    } catch (const std::exception& exception) {
        error = std::string("failed to read frame: ") + exception.what();
        return false;
    } catch (...) {
        error = "failed to read frame: unknown error";
        return false;
    }
}

} // namespace aila::ipc

#endif
