#pragma once

#include "operations/installation/details/operationHelpers.hpp"

#include <string>

class Build;
class Install;
bool buildProject(const std::string &, const Build &);
bool installProject(const std::string &, const Install &);
bool installProjectLocked(
    const std::string &argument,
    const Install &installer,
    const Blatman::Operations::DestinationLock &destinationLock,
    const Blatman::Operations::CacheLock *existingCacheLock = nullptr);
