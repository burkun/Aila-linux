#pragma once

#include "ipc/IpcProtocol.hpp"

#include <cstddef>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <poll.h>
#endif

namespace aila::ipc {

#ifdef _WIN32
using PipeHandle = HANDLE;
#else
using PipeHandle = int;
#endif

bool write_frame(PipeHandle handle, const Frame& frame, std::string& error);
bool read_frame(PipeHandle handle, Frame& frame, std::string& error);
bool write_all(PipeHandle handle, const void* data, size_t size, std::string& error);
bool read_exact(PipeHandle handle, void* data, size_t size, std::string& error);

#ifndef _WIN32
// POSIX has no CancelSynchronousIo/PeekNamedPipe equivalent, so worker loops
// poll with a short timeout and re-check their stop flag between calls.
bool wait_readable(PipeHandle handle, int timeout_ms);
bool bytes_available(PipeHandle handle, size_t& available, std::string& error);
#endif

} // namespace aila::ipc
