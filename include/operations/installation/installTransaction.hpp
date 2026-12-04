#pragma once

#include "operations/installation/details/operationHelpers.hpp"
#include "operations/installation/installManifest.hpp"

#include <filesystem>
#include <string>

bool publishTree(const std::filesystem::path &stage, const std::filesystem::path &root);

bool publishTreeLocked(
    const std::filesystem::path &stage,
    const Blatman::Operations::DestinationLock &destinationLock,
    bool *rollbackComplete = nullptr);

bool publishPackageWithManifest(
    const std::filesystem::path &stage,
    const std::filesystem::path &root,
    const std::string &packageName,
    const Blatman::Install::InstallOrigin &origin);

bool publishPackageWithManifestLocked(
    const std::filesystem::path &stage,
    const Blatman::Operations::DestinationLock &destinationLock,
    const std::string &packageName,
    const Blatman::Install::InstallOrigin &origin);
