// POSIX host telemetry sampler: /proc and sysfs only, no Level Zero or SYCL.
#ifndef _WIN32

#include "server/SystemTelemetry.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <unistd.h>

namespace aila::server {
namespace {

namespace fs = std::filesystem;

std::optional<std::string> read_text(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::nullopt;
    std::string text;
    std::getline(file, text);
    if (!text.empty() && text.back() == '\r') text.pop_back();
    return text;
}

std::optional<uint64_t> read_u64(const fs::path& path) {
    const auto text = read_text(path);
    if (!text) return std::nullopt;
    try {
        return static_cast<uint64_t>(std::stoull(*text));
    } catch (...) {
        return std::nullopt;
    }
}

struct CpuJiffies {
    uint64_t idle = 0;
    uint64_t total = 0;
};

CpuJiffies read_cpu_jiffies() {
    CpuJiffies result;
    std::ifstream file("/proc/stat");
    std::string label;
    if (!(file >> label) || label != "cpu") return result;
    uint64_t values[10] = {0};
    for (int index = 0; index < 10 && (file >> values[index]); ++index) {}
    result.idle = values[3] + values[4];
    for (uint64_t value : values) result.total += value;
    return result;
}

struct CpuCores {
    int physical = 0;
    int logical = 0;
};

CpuCores read_cpu_cores() {
    CpuCores result;
    const long online = ::sysconf(_SC_NPROCESSORS_ONLN);
    result.logical = online > 0 ? static_cast<int>(online) : 0;
    std::ifstream file("/proc/cpuinfo");
    std::string line;
    int cores = 0;
    while (std::getline(file, line)) {
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string key = line.substr(0, colon);
        if (key.find("cpu cores") != std::string::npos) {
            try {
                cores += std::stoi(line.substr(colon + 1));
            } catch (...) {}
        }
    }
    result.physical = cores > 0 ? cores : result.logical;
    return result;
}

struct MemoryInfo {
    uint64_t total = 0;
    uint64_t available = 0;
};

MemoryInfo read_memory() {
    MemoryInfo result;
    std::ifstream file("/proc/meminfo");
    std::string key;
    uint64_t value = 0;
    std::string unit;
    while (file >> key >> value >> unit) {
        if (key == "MemTotal:") result.total = value * 1024;
        else if (key == "MemAvailable:") result.available = value * 1024;
        if (result.total && result.available) break;
    }
    return result;
}

struct DiskTotals {
    uint64_t read_sectors = 0;
    uint64_t write_sectors = 0;
};

std::vector<std::string> block_devices() {
    std::vector<std::string> devices;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator("/sys/block", ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("loop", 0) == 0 || name.rfind("ram", 0) == 0 ||
            name.rfind("sr", 0) == 0 || name.rfind("md", 0) == 0) {
            continue;
        }
        devices.push_back(name);
    }
    return devices;
}

DiskTotals read_disk_totals(const std::vector<std::string>& devices) {
    DiskTotals result;
    std::ifstream file("/proc/diskstats");
    std::string line;
    while (std::getline(file, line)) {
        char name[64] = {0};
        unsigned long long fields[14] = {0};
        const int parsed = std::sscanf(
            line.c_str(), "%*u %*u %63s %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
            name, &fields[0], &fields[1], &fields[2], &fields[3], &fields[4], &fields[5],
            &fields[6], &fields[7], &fields[8], &fields[9], &fields[10], &fields[11],
            &fields[12]);
        if (parsed < 12) continue;
        if (std::find(devices.begin(), devices.end(), std::string(name)) == devices.end()) continue;
        result.read_sectors += fields[2];
        result.write_sectors += fields[6];
    }
    return result;
}

struct GpuDevice {
    fs::path sys;
    std::string name;
    std::optional<double> load_pct;
    uint64_t vram_total = 0;
    uint64_t vram_used = 0;
    uint64_t idle_ms = 0;
};

const char* dg2_name(uint32_t device_id) {
    switch (device_id) {
        case 0x56a0: return "Intel Arc A770";
        case 0x56a1: return "Intel Arc A750";
        case 0x56a2: return "Intel Arc A580";
        case 0x56a5: return "Intel Arc A380";
        case 0x56a6: return "Intel Arc A310";
        case 0x5690: return "Intel Arc A770M";
        case 0x5691: return "Intel Arc A730M";
        case 0x5692: return "Intel Arc A550M";
        case 0x5693: return "Intel Arc A370M";
        case 0x5694: return "Intel Arc A350M";
        default: return "Intel Arc Graphics";
    }
}

std::optional<GpuDevice> find_intel_gpu() {
    std::error_code ec;
    std::optional<GpuDevice> best;
    for (const auto& entry : fs::directory_iterator("/sys/class/drm", ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("card", 0) != 0 || name.find('-') != std::string::npos) continue;
        const fs::path device = entry.path() / "device";
        const auto vendor = read_text(device / "vendor");
        if (!vendor || *vendor != "0x8086") continue;

        GpuDevice candidate;
        candidate.sys = device;
        const auto device_id = read_text(device / "device");
        uint32_t id = 0;
        if (device_id) id = static_cast<uint32_t>(std::stoul(*device_id, nullptr, 16));
        candidate.name = dg2_name(id);

        if (const auto total = read_u64(device / "mem_info_vram_total")) {
            candidate.vram_total = *total;
        } else if (const auto size = fs::file_size(device / "resource2", ec); !ec) {
            candidate.vram_total = size;
        }
        if (const auto used = read_u64(device / "mem_info_vram_used")) candidate.vram_used = *used;

        if (const auto busy = read_text(device / "gpu_busy_percent")) {
            try {
                candidate.load_pct = std::clamp(std::stod(*busy), 0.0, 100.0);
            } catch (...) {}
        }
        if (const auto idle = read_u64(device / "tile0/gt0/gtidle/idle_residency_ms")) {
            candidate.idle_ms = *idle;
        }

        if (!best || candidate.vram_total > best->vram_total) best = candidate;
    }
    return best;
}

} // namespace

struct SystemTelemetrySampler::Impl {
    CpuJiffies prev_cpu;
    bool has_cpu = false;
    uint64_t prev_idle_ms = 0;
    bool has_idle = false;
    std::chrono::steady_clock::time_point prev_time;
    bool has_time = false;
    DiskTotals prev_disk;
    bool has_disk = false;
    std::vector<std::string> devices = block_devices();
    CpuCores cores = read_cpu_cores();
};

SystemTelemetrySampler::SystemTelemetrySampler() : impl_(new Impl()) {}
SystemTelemetrySampler::~SystemTelemetrySampler() { delete impl_; }

HardwareSnapshot SystemTelemetrySampler::Sample() {
    HardwareSnapshot snapshot;
    if (!impl_) return snapshot;
    const auto now = std::chrono::steady_clock::now();

    snapshot.cpuPhysicalCores = impl_->cores.physical;
    snapshot.cpuLogicalCores = impl_->cores.logical;

    const CpuJiffies cpu = read_cpu_jiffies();
    if (impl_->has_cpu && cpu.total > impl_->prev_cpu.total) {
        const uint64_t delta_total = cpu.total - impl_->prev_cpu.total;
        const uint64_t delta_idle = cpu.idle >= impl_->prev_cpu.idle ? cpu.idle - impl_->prev_cpu.idle : 0;
        snapshot.cpuPct = 100.0 * static_cast<double>(delta_total - delta_idle) /
                          static_cast<double>(delta_total);
    }
    impl_->prev_cpu = cpu;
    impl_->has_cpu = true;

    const MemoryInfo memory = read_memory();
    snapshot.ramTotalBytes = memory.total;
    snapshot.ramAvailBytes = memory.available;
    snapshot.ramUsedBytes = memory.total > memory.available ? memory.total - memory.available : 0;

    if (const auto gpu = find_intel_gpu()) {
        snapshot.gpuName = gpu->name;
        snapshot.vramTotalBytes = gpu->vram_total;
        snapshot.vramUsedBytes = gpu->vram_used;
        snapshot.vramBudgetBytes = gpu->vram_total;

        if (gpu->load_pct) {
            snapshot.gpuLoadPct = gpu->load_pct;
        } else if (gpu->idle_ms) {
            // xe exposes GT idle residency instead of a busy percentage.
            if (impl_->has_idle && impl_->has_time && gpu->idle_ms >= impl_->prev_idle_ms) {
                const double wall_ms =
                    std::chrono::duration<double, std::milli>(now - impl_->prev_time).count();
                const double idle_delta = static_cast<double>(gpu->idle_ms - impl_->prev_idle_ms);
                if (wall_ms > 1.0) {
                    snapshot.gpuLoadPct = std::clamp(100.0 * (1.0 - idle_delta / wall_ms), 0.0, 100.0);
                }
            }
            impl_->prev_idle_ms = gpu->idle_ms;
            impl_->has_idle = true;
            impl_->prev_time = now;
            impl_->has_time = true;
        }
    }

    const DiskTotals disk = read_disk_totals(impl_->devices);
    if (impl_->has_disk && impl_->has_time) {
        const double seconds =
            std::chrono::duration<double>(now - impl_->prev_time).count();
        if (seconds > 0.001) {
            const auto delta = [](uint64_t current, uint64_t previous) {
                return current >= previous ? current - previous : 0;
            };
            snapshot.diskReadMbS =
                static_cast<double>(delta(disk.read_sectors, impl_->prev_disk.read_sectors)) * 512.0 /
                (1024.0 * 1024.0) / seconds;
            snapshot.diskWriteMbS =
                static_cast<double>(delta(disk.write_sectors, impl_->prev_disk.write_sectors)) * 512.0 /
                (1024.0 * 1024.0) / seconds;
        }
    }
    impl_->prev_disk = disk;
    impl_->has_disk = true;
    impl_->prev_time = now;
    impl_->has_time = true;
    return snapshot;
}

} // namespace aila::server

#endif
