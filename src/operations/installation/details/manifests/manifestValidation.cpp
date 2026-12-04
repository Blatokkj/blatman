#include "operations/installation/details/manifests/manifestInternal.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <string>

namespace Blatman::Install::detail {

bool isValidPackageName(const std::string& name) {
    if (name.empty() || name == "." || name == "..") {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.';
    });
}

bool isSafeArtifactPath(const std::string& value) {
    if (value.empty() || value.find('\0') != std::string::npos) {
        return false;
    }

    const fs::path path(value);
    if (path.empty() || path.is_absolute() || path.has_root_name() ||
        path.has_root_directory() || path.filename().empty() ||
        path != path.lexically_normal()) {
        return false;
    }

    return std::none_of(path.begin(), path.end(), [](const fs::path& part) {
        return part.empty() || part == "." || part == "..";
    });
}

bool isValidSha256(const std::string& value) {
    return value.size() == 64 &&
           std::all_of(value.begin(), value.end(), [](unsigned char ch) {
               return std::isxdigit(ch) != 0;
           });
}

std::string currentIso8601Utc() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm utcTm{};
    ::gmtime_r(&tt, &utcTm);

    std::array<char, 32> buf{};
    if (std::strftime(buf.data(), buf.size(), "%Y-%m-%dT%H:%M:%SZ", &utcTm) == 0) {
        return "1970-01-01T00:00:00Z";
    }
    return std::string(buf.data());
}

} // namespace Blatman::Install::detail
