#include "operations/installation/details/operationHelpers.hpp"

#include "operations/installation/base/baseInstall.hpp"

#include <cstdlib>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace Blatman::Operations
{

namespace
{

void closeFd(int& fd) noexcept
{
    if (fd >= 0)
    {
        (void)::close(fd);
        fd = -1;
    }
}

[[noreturn]] void throwFsError(
    const char* operation,
    const fs::path& path,
    const std::error_code& error)
{
    throw std::runtime_error(
        std::string(operation) + " '" +
        path.string() + "': " + error.message());
}

bool isAsciiAlphanumeric(unsigned char ch) noexcept
{
    return (ch >= 'a' && ch <= 'z') ||
           (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9');
}

}

// CacheLock

CacheLock::CacheLock(const fs::path& lockFile)
{
    constexpr int flags =
        O_CREAT |
        O_RDWR |
        O_NOFOLLOW |
        O_NONBLOCK |
        O_CLOEXEC;

    do
    {
        fd_ = ::open(lockFile.c_str(), flags, 0600);
    }
    while (fd_ < 0 && errno == EINTR);

    if (fd_ < 0)
    {
        throw std::system_error(
            errno,
            std::generic_category(),
            "Não foi possível abrir a trava do cache: " +
                lockFile.string());
    }

    struct stat status{};

    if (::fstat(fd_, &status) != 0)
    {
        const int error = errno;
        closeFd(fd_);

        throw std::system_error(
            error,
            std::generic_category(),
            "Não foi possível verificar a trava do cache.");
    }

    if (!S_ISREG(status.st_mode) ||
        status.st_uid != ::geteuid() ||
        status.st_nlink != 1)
    {
        closeFd(fd_);

        throw std::runtime_error(
            "Arquivo de trava inválido: tipo, proprietário ou "
            "quantidade de hardlinks incompatível.");
    }

    if (::fchmod(fd_, 0600) != 0)
    {
        const int error = errno;
        closeFd(fd_);

        throw std::system_error(
            error,
            std::generic_category(),
            "Não foi possível proteger as permissões da trava.");
    }

    int lockResult;

    do
    {
        lockResult = ::flock(fd_, LOCK_EX | LOCK_NB);
    }
    while (lockResult != 0 && errno == EINTR);

    if (lockResult != 0)
    {
        const int error = errno;
        closeFd(fd_);

        if (error == EWOULDBLOCK || error == EAGAIN)
        {
            throw std::runtime_error(
                "Cache em uso por outro processo; tente novamente depois.");
        }

        throw std::system_error(
            error,
            std::generic_category(),
            "Não foi possível adquirir a trava do cache.");
    }
}

CacheLock::~CacheLock()
{
    closeFd(fd_);
}

CacheLock::CacheLock(CacheLock&& other) noexcept
    : fd_(other.fd_)
{
    other.fd_ = -1;
}

// DestinationLock

DestinationLock::DestinationLock(const fs::path& canonicalRoot)
    : canonicalRoot_(canonicalRoot)
{
    if (canonicalRoot_.empty() || !canonicalRoot_.is_absolute())
    {
        throw std::runtime_error(
            "A raiz de destino para trava precisa ser um caminho absoluto.");
    }

    constexpr int flags =
        O_RDONLY |
        O_DIRECTORY |
        O_NOFOLLOW |
        O_CLOEXEC;

    do
    {
        fd_ = ::open(canonicalRoot_.c_str(), flags);
    }
    while (fd_ < 0 && errno == EINTR);

    if (fd_ < 0)
    {
        throw std::system_error(
            errno,
            std::generic_category(),
            "Não foi possível abrir a raiz de destino: " +
                canonicalRoot_.string());
    }

    int lockResult;

    do
    {
        lockResult = ::flock(fd_, LOCK_EX | LOCK_NB);
    }
    while (lockResult != 0 && errno == EINTR);

    if (lockResult != 0)
    {
        const int error = errno;
        closeFd(fd_);

        if (error == EWOULDBLOCK || error == EAGAIN)
        {
            throw std::runtime_error(
                "Outra operação de instalação, atualização ou remoção está em andamento neste destino.");
        }

        throw std::system_error(
            error,
            std::generic_category(),
            "Não foi possível adquirir a trava do destino.");
    }
}

DestinationLock::~DestinationLock()
{
    closeFd(fd_);
}

DestinationLock::DestinationLock(DestinationLock&& other) noexcept
    : fd_(other.fd_),
      canonicalRoot_(std::move(other.canonicalRoot_))
{
    other.fd_ = -1;
}

// Hash

std::uint64_t stableHash(std::string_view value) noexcept
{
    constexpr std::uint64_t offsetBasis = 14695981039346656037ULL;
    constexpr std::uint64_t prime = 1099511628211ULL;

    std::uint64_t hash = offsetBasis;

    for (const unsigned char ch : value)
    {
        hash ^= ch;
        hash *= prime;
    }

    return hash;
}

// Cache locking

CacheLock acquireCacheLock(
    const fs::path& cacheRoot,
    std::string_view identity)
{
    if (identity.empty())
    {
        throw std::invalid_argument(
            "A identidade utilizada na trava do cache não pode ser vazia.");
    }

    std::error_code ec;

    const fs::path canonicalCacheRoot =
        fs::canonical(cacheRoot, ec);

    if (ec)
    {
        throwFsError(
            "Não foi possível resolver a raiz do cache",
            cacheRoot,
            ec);
    }

    const bool isDirectory =
        fs::is_directory(canonicalCacheRoot, ec);

    if (ec)
    {
        throwFsError(
            "Não foi possível verificar a raiz do cache",
            canonicalCacheRoot,
            ec);
    }

    if (!isDirectory)
    {
        throw std::runtime_error(
            "A raiz do cache não é um diretório: " +
            canonicalCacheRoot.string());
    }

    std::ostringstream lockName;

    lockName << ".lock-"
             << std::hex
             << std::setfill('0')
             << std::setw(16)
             << stableHash(identity);

    return CacheLock(canonicalCacheRoot / lockName.str());
}

// Package validation

bool isValidPackageName(std::string_view name) noexcept
{
    if (name.empty() || name == "." || name == "..")
        return false;

    for (const unsigned char ch : name)
    {
        if (!isAsciiAlphanumeric(ch) &&
            ch != '-' &&
            ch != '_' &&
            ch != '.')
        {
            return false;
        }
    }

    return true;
}

// Repository identity

std::string normalizeRepoIdentity(std::string_view raw)
{
    const auto first = raw.find_first_not_of(" \t\r\n");

    if (first == std::string_view::npos)
        return {};

    const auto last = raw.find_last_not_of(" \t\r\n");

    std::string normalized(raw.substr(first, last - first + 1));

    // Preserva o delimitador de esquema, como "https://".
    const auto schemePosition = normalized.find("://");

    const std::size_t minimumLength =
        schemePosition == std::string::npos
            ? 0
            : schemePosition + 3;

    while (normalized.size() > minimumLength &&
           normalized.back() == '/')
    {
        normalized.pop_back();
    }

    if (normalized.ends_with(".git"))
        normalized.resize(normalized.size() - 4);

    return normalized;
}

// Target root

fs::path resolveTargetRoot(const fs::path& rootPath)
{
    if (rootPath.empty() || !rootPath.is_absolute())
    {
        throw std::runtime_error(
            "A raiz de destino precisa ser um caminho absoluto.");
    }

    std::error_code ec;

    const auto initialStatus =
        fs::symlink_status(rootPath, ec);

    if (ec == std::errc::no_such_file_or_directory ||
        initialStatus.type() == fs::file_type::not_found)
    {
        throw std::runtime_error(
            "Raiz de destino inexistente: " + rootPath.string());
    }

    if (ec)
    {
        throwFsError(
            "Não foi possível inspecionar a raiz de destino",
            rootPath,
            ec);
    }

    // Caminhos simbólicos são aceitos, mas resolvidos para seu destino real.
    const fs::path canonicalRoot =
        fs::canonical(rootPath, ec);

    if (ec)
    {
        throwFsError(
            "Não foi possível canonicalizar a raiz de destino",
            rootPath,
            ec);
    }

    const bool isDirectory =
        fs::is_directory(canonicalRoot, ec);

    if (ec)
    {
        throwFsError(
            "Não foi possível verificar o diretório de destino",
            canonicalRoot,
            ec);
    }

    if (!isDirectory)
    {
        throw std::runtime_error(
            "Raiz de destino inválida: " + rootPath.string());
    }

    return canonicalRoot;
}

// DESTDIR resolution

fs::path resolveDestinationRootFromEnv(bool createIfMissing)
{
    const char* destination = std::getenv("BLATMAN_DESTDIR");

    if (!destination || !*destination)
        return fs::path("/");

    const fs::path root(destination);

    if (!root.is_absolute())
    {
        throw std::runtime_error(
            "BLATMAN_DESTDIR precisa ser um caminho absoluto.");
    }

    if (createIfMissing)
    {
        std::error_code ec;

        fs::create_directories(root, ec);

        if (ec)
        {
            throwFsError(
                "Não foi possível criar BLATMAN_DESTDIR",
                root,
                ec);
        }
    }

    return resolveTargetRoot(root);
}

// Target prefix

fs::path resolveTargetPrefix(const fs::path& canonicalRoot)
{
    if (canonicalRoot.empty() || !canonicalRoot.is_absolute())
    {
        throw std::runtime_error(
            "A raiz canonicalizada precisa ser um caminho absoluto.");
    }

    const fs::path& prefix =
        Blatman::Install::getInstallPaths().PREFIX;

    if (prefix.empty() || !prefix.is_absolute())
    {
        throw std::runtime_error(
            "PREFIX precisa ser um caminho absoluto.");
    }

    // Impede que componentes ".." escapem do DESTDIR.
    for (const auto& component : prefix.relative_path())
    {
        if (component == "..")
        {
            throw std::runtime_error(
                "PREFIX contém um componente '..' inválido.");
        }
    }

    const fs::path relativePrefix =
        prefix.relative_path().lexically_normal();

    if (canonicalRoot == fs::path("/"))
        return prefix.lexically_normal();

    return (canonicalRoot / relativePrefix).lexically_normal();
}

} // namespace Blatman::Operations
