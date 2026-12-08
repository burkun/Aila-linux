#include "memory/LargePages.hpp"

#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>

#ifdef _WIN32
#include <windows.h>
#pragma comment(lib, "advapi32.lib")
#else
#include <sys/mman.h>
#endif

namespace aila::memory {
namespace {

#ifdef _WIN32

void enable_lock_pages() {
    static const bool enabled = [] {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
            throw std::runtime_error("OpenProcessToken for large pages failed: " + std::to_string(GetLastError()));
        TOKEN_PRIVILEGES privileges{};
        privileges.PrivilegeCount = 1;
        DWORD error = ERROR_SUCCESS;
        if (!LookupPrivilegeValueW(nullptr, L"SeLockMemoryPrivilege", &privileges.Privileges[0].Luid)) {
            error = GetLastError();
        } else {
            privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            SetLastError(ERROR_SUCCESS);
            const BOOL adjusted = AdjustTokenPrivileges(token, FALSE, &privileges, 0, nullptr, nullptr);
            error = GetLastError(); // TRUE can still mean ERROR_NOT_ALL_ASSIGNED.
            if (!adjusted && error == ERROR_SUCCESS) error = ERROR_PRIVILEGE_NOT_HELD;
        }
        CloseHandle(token);
        if (error != ERROR_SUCCESS)
            throw std::runtime_error("Enabling SeLockMemoryPrivilege failed: " + std::to_string(error));
        return true;
    }();
    (void)enabled;
}

#else

constexpr size_t kLinuxHugePageBytes = size_t{2} << 20;

std::mutex& allocation_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<void*, size_t>& allocation_sizes() {
    static std::unordered_map<void*, size_t> sizes;
    return sizes;
}

#endif

} // namespace

size_t LargePageAllocationSize(size_t bytes) {
#ifdef _WIN32
    const size_t page = GetLargePageMinimum();
#else
    const size_t page = kLinuxHugePageBytes;
#endif
    if (!page || !bytes || bytes > std::numeric_limits<size_t>::max() - (page - 1))
        throw std::invalid_argument("Invalid large-page allocation size");
    return (bytes + page - 1) / page * page;
}

void* AllocateLargePages(size_t rounded_bytes) {
    if (LargePageAllocationSize(rounded_bytes) != rounded_bytes)
        throw std::invalid_argument("Large-page allocation is not page aligned");
#ifdef _WIN32
    enable_lock_pages();
    void* ptr = VirtualAlloc(nullptr, rounded_bytes, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
    if (!ptr) {
        const DWORD error = GetLastError();
        if (error == ERROR_NO_SYSTEM_RESOURCES && rounded_bytes <= (512ULL << 20)) {
            ptr = VirtualAlloc(nullptr, rounded_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (ptr) {
                (void)VirtualLock(ptr, rounded_bytes);
                return ptr;
            }
        }
        throw std::runtime_error("MEM_LARGE_PAGES allocation failed: bytes=" + std::to_string(rounded_bytes) +
                                 " win32_error=" + std::to_string(error));
    }
    return ptr;
#else
    void* ptr = ::mmap(nullptr, rounded_bytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB, -1, 0);
    if (ptr == MAP_FAILED) {
        ptr = ::mmap(nullptr, rounded_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ptr == MAP_FAILED)
            throw std::runtime_error("large-page allocation failed: bytes=" + std::to_string(rounded_bytes));
        (void)::madvise(ptr, rounded_bytes, MADV_HUGEPAGE);
        (void)::mlock(ptr, rounded_bytes);
    }
    {
        std::lock_guard<std::mutex> lock(allocation_mutex());
        allocation_sizes()[ptr] = rounded_bytes;
    }
    return ptr;
#endif
}

void FreeLargePages(void* ptr) noexcept {
    if (!ptr) return;
#ifdef _WIN32
    VirtualFree(ptr, 0, MEM_RELEASE);
#else
    size_t bytes = 0;
    {
        std::lock_guard<std::mutex> lock(allocation_mutex());
        auto found = allocation_sizes().find(ptr);
        if (found == allocation_sizes().end()) return;
        bytes = found->second;
        allocation_sizes().erase(found);
    }
    ::munmap(ptr, bytes);
#endif
}

} // namespace aila::memory
