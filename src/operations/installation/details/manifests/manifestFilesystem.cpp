#include "operations/installation/details/manifests/manifestInternal.hpp"

#include "operations/installation/base/baseInstall.hpp"

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Blatman::Install::detail {

fs::path resolvePrefixInRoot(const fs::path& rootPath) {
    const fs::path prefixRel = getInstallPaths().PREFIX.relative_path();
    return rootPath / prefixRel;
}

int openOrCreateDirNoFollow(const fs::path& rootPath, const fs::path& relPath, bool createMissing) {
    int current = ::open(rootPath.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (current < 0) {
        return -1;
    }

    for (const auto& part : relPath) {
        if (part.empty() || part == ".") {
            continue;
        }
        if (part == "..") {
            ::close(current);
            errno = EINVAL;
            return -1;
        }

        if (createMissing) {
            if (::mkdirat(current, part.c_str(), 0755) != 0 && errno != EEXIST) {
                const int saved = errno;
                ::close(current);
                errno = saved;
                return -1;
            }
        }

        const int next = ::openat(
            current,
            part.c_str(),
            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const int saved = errno;
        ::close(current);
        if (next < 0) {
            errno = saved;
            return -1;
        }
        current = next;
    }

    return current;
}

void writeFileAtomicInDir(
    int dirFd,
    const std::string& targetName,
    const std::string& content,
    mode_t mode) {
    const std::string tmpName =
        ".tmp-" + targetName + "-" + std::to_string(::getpid());

    int fd = -1;
    do {
        fd = ::openat(
            dirFd,
            tmpName.c_str(),
            O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
            mode);
    } while (fd < 0 && errno == EINTR);

    if (fd < 0) {
        throw std::runtime_error(
            "Falha criando arquivo temporário '" + tmpName + "': " + std::strerror(errno));
    }

    std::size_t offset = 0;
    while (offset < content.size()) {
        const ssize_t written = ::write(
            fd,
            content.data() + offset,
            content.size() - offset);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int saved = errno;
            ::close(fd);
            (void)::unlinkat(dirFd, tmpName.c_str(), 0);
            throw std::runtime_error(
                "Falha gravando '" + tmpName + "': " + std::strerror(saved));
        }
        offset += static_cast<std::size_t>(written);
    }

    if (::fchmod(fd, mode) != 0 || ::fsync(fd) != 0) {
        const int saved = errno;
        ::close(fd);
        (void)::unlinkat(dirFd, tmpName.c_str(), 0);
        throw std::runtime_error(
            "Falha sincronizando '" + tmpName + "': " + std::strerror(saved));
    }

    ::close(fd);

    if (::renameat(dirFd, tmpName.c_str(), dirFd, targetName.c_str()) != 0) {
        const int saved = errno;
        (void)::unlinkat(dirFd, tmpName.c_str(), 0);
        throw std::runtime_error(
            "Falha publicando '" + targetName + "': " + std::strerror(saved));
    }

    (void)::fsync(dirFd);
}

} // namespace Blatman::Install::detail
