#pragma once

#include "operations/installation/installManifest.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <sys/stat.h>

namespace Blatman::Install::detail {

// Shared validation rules for package names, artifact paths and SHA-256 values.
bool isValidPackageName(const std::string& name);
bool isSafeArtifactPath(const std::string& value);
bool isValidSha256(const std::string& value);

// Manifest timestamp and JSON schema conversion.
std::string currentIso8601Utc();
nlohmann::json toJson(const InstallManifest& manifest);
InstallManifest fromJson(const nlohmann::json& json);

// Filesystem helpers used by manifest and journal persistence.
fs::path resolvePrefixInRoot(const fs::path& rootPath);
int openOrCreateDirNoFollow(
    const fs::path& rootPath,
    const fs::path& relativePath,
    bool createMissing);
void writeFileAtomicInDir(
    int directoryFd,
    const std::string& targetName,
    const std::string& content,
    mode_t mode);

} // namespace Blatman::Install::detail
