#pragma once

#include "operations/installation/details/operationHelpers.hpp"

#include <filesystem>
#include <string>

bool removeCommand(const std::string& argument);

bool removePackageAtRoot(
    const std::string& packageName,
    const std::filesystem::path& rootPath = "/",
    bool force = false);

bool removePackageLocked(
    const std::string& packageName,
    const Blatman::Operations::DestinationLock& destinationLock,
    bool force = false);
