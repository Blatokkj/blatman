#pragma once

#include <filesystem>
#include <string>

bool updateCommand(const std::string& argument);

bool updatePackageAtRoot(
    const std::string& packageName,
    const std::filesystem::path& rootPath = "/",
    bool force = false);
