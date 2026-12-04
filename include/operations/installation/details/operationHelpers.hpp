#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace Blatman::Operations
{

class DestinationLock
{
    int fd_ = -1;
    std::filesystem::path canonicalRoot_;

public:
    explicit DestinationLock(const std::filesystem::path& canonicalRoot);
    ~DestinationLock();

    DestinationLock(const DestinationLock&) = delete;
    DestinationLock& operator=(const DestinationLock&) = delete;

    DestinationLock(DestinationLock&& other) noexcept;
    DestinationLock& operator=(DestinationLock&&) = delete;

    [[nodiscard]] const std::filesystem::path& canonicalRoot() const noexcept
    {
        return canonicalRoot_;
    }

    [[nodiscard]] int fd() const noexcept
    {
        return fd_;
    }
};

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
    [[nodiscard]] int fd() const noexcept
    {
      return fd_;
    }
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
