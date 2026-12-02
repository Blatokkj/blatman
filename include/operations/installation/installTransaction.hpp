#pragma once

#include "operations/installation/installManifest.hpp"
#include <filesystem>
#include <string>

bool publishTree(const std::filesystem::path &stage, const std::filesystem::path &root);

bool publishPackageWithManifest(
    const std::filesystem::path &stage,
    const std::filesystem::path &root,
    const std::string &packageName,
    const Blatman::Install::InstallOrigin &origin);
