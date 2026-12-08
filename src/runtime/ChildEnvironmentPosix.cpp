// POSIX counterpart of ChildEnvironment.cpp. The Windows build validates and
// rebuilds the child environment block; the POSIX transport passes `environ`
// through posix_spawn, so only the scrub predicate is shared logic here.
#ifndef _WIN32

#include "runtime/ChildEnvironment.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cwctype>
#include <set>
#include <stdexcept>

#include <unistd.h>

extern char** environ;

namespace aila::runtime {
namespace {

constexpr std::wstring_view kScrubbedRuntimePrefixes[] = {
    L"XPTI_",
    L"UR_",
    L"ZES_",
    L"ZET_",
    L"ZE_ENABLE_",
    L"OCL_ICD_",
    L"SYCL_CACHE_",
    L"__KMP_REGISTERED_LIB_",
};

bool starts_with_case_insensitively(const std::wstring& value, std::wstring_view prefix) {
    if (value.size() < prefix.size()) return false;
    for (size_t index = 0; index < prefix.size(); ++index) {
        if (std::towupper(static_cast<wint_t>(value[index])) !=
            std::towupper(static_cast<wint_t>(prefix[index]))) {
            return false;
        }
    }
    return true;
}

} // namespace

bool CaseInsensitiveLess::operator()(const std::wstring& left, const std::wstring& right) const noexcept {
    const size_t common = std::min(left.size(), right.size());
    for (size_t index = 0; index < common; ++index) {
        const wint_t a = std::towupper(static_cast<wint_t>(left[index]));
        const wint_t b = std::towupper(static_cast<wint_t>(right[index]));
        if (a != b) return a < b;
    }
    return left.size() < right.size();
}

EnvironmentMap parse_environment_block(const std::vector<wchar_t>& block) {
    EnvironmentMap result;
    size_t offset = 0;
    while (offset < block.size() && block[offset] != L'\0') {
        const size_t begin = offset;
        while (offset < block.size() && block[offset] != L'\0') ++offset;
        const std::wstring entry(block.begin() + static_cast<std::ptrdiff_t>(begin),
                                 block.begin() + static_cast<std::ptrdiff_t>(offset));
        const size_t equals = entry.find(L'=');
        if (equals != std::wstring::npos && equals != 0) {
            result[entry.substr(0, equals)] = entry.substr(equals + 1);
        }
        if (offset < block.size()) ++offset;
    }
    return result;
}

EnvironmentMap current_environment() {
    EnvironmentMap result;
    for (char** entry = environ; entry && *entry; ++entry) {
        const std::string text(*entry);
        const size_t equals = text.find('=');
        if (equals == std::string::npos || equals == 0) continue;
        result[std::wstring(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(equals))] =
            std::wstring(text.begin() + static_cast<std::ptrdiff_t>(equals + 1), text.end());
    }
    return result;
}

bool is_scrubbed_runtime_variable(const std::wstring& name) noexcept {
    for (const std::wstring_view prefix : kScrubbedRuntimePrefixes) {
        if (starts_with_case_insensitively(name, prefix)) return true;
    }
    return false;
}

std::filesystem::path system_root_directory() {
    return std::filesystem::path("/");
}

std::vector<wchar_t> build_isolated_environment(
    const EnvironmentMap& inherited,
    const std::filesystem::path& runtime_directory,
    const std::filesystem::path& system_root) {
    EnvironmentMap isolated = inherited;
    const auto passthrough = isolated.find(L"AILA_WORKER_ENV_PASSTHROUGH");
    std::set<std::wstring, CaseInsensitiveLess> allowed;
    if (passthrough != isolated.end()) {
        std::wstring current;
        for (const wchar_t character : passthrough->second + L",") {
            if (character == L',' || character == L';') {
                const size_t begin = current.find_first_not_of(L" \t");
                const size_t end = current.find_last_not_of(L" \t");
                if (begin != std::wstring::npos) allowed.insert(current.substr(begin, end - begin + 1));
                current.clear();
            } else {
                current.push_back(character);
            }
        }
    }
    for (auto entry = isolated.begin(); entry != isolated.end();) {
        if (is_scrubbed_runtime_variable(entry->first) && allowed.find(entry->first) == allowed.end()) {
            entry = isolated.erase(entry);
        } else {
            ++entry;
        }
    }
    (void)system_root;
    const std::string runtime = runtime_directory.string();
    isolated[L"PATH"] = std::wstring(runtime.begin(), runtime.end());

    std::vector<wchar_t> block;
    for (const auto& [name, value] : isolated) {
        block.insert(block.end(), name.begin(), name.end());
        block.push_back(L'=');
        block.insert(block.end(), value.begin(), value.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

} // namespace aila::runtime

#endif
