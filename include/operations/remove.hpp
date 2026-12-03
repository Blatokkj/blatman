#pragma once

#include <filesystem>
#include <string>

bool removeCommand(const std::string& argument);

bool removePackageAtRoot(
    const std::string& packageName,
    const std::filesystem::path& rootPath = "/",
    bool force = false);
