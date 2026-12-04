#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace Blatman::Operations
{

class CacheLock
{
    int fd_ = -1;

public:
    explicit CacheLock(const std::filesystem::path& lockFile);
    ~CacheLock();

    CacheLock(const CacheLock&) = delete;
    CacheLock& operator=(const CacheLock&) = delete;

    CacheLock(CacheLock&& other) noexcept;
    CacheLock& operator=(CacheLock&&) = delete;
};

std::uint64_t stableHash(std::string_view value) noexcept;

[[nodiscard]] CacheLock acquireCacheLock(
    const std::filesystem::path& cacheRoot,
    std::string_view identity);

bool isValidPackageName(std::string_view name) noexcept;

std::string normalizeRepoIdentity(std::string_view raw);

std::filesystem::path resolveTargetRoot(
    const std::filesystem::path& rootPath);

std::filesystem::path resolveDestinationRootFromEnv(
    bool createIfMissing = true);

std::filesystem::path resolveTargetPrefix(
    const std::filesystem::path& canonicalRoot);

}
