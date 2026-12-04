#include "operations/installation/installTransaction.hpp"

#include "operations/installation/base/baseInstall.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace
{
class Descriptor
{
    int fd_;

  public:
    explicit Descriptor(int fd) : fd_(fd)
    {
        if (fd < 0)
            throw std::runtime_error(std::strerror(errno));
    }
    ~Descriptor()
    {
        ::close(fd_);
    }
    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;
    int get() const
    {
        return fd_;
    }
};
struct Entry
{
    fs::path relative;
    fs::file_type type;
    fs::path link;
};
struct Created
{
    fs::path relative;
    dev_t device;
    ino_t inode;
    bool directory;
};

bool withinInstallPrefix(const fs::path &p)
{
    const fs::path prefix =
        Blatman::Install::getInstallPaths().PREFIX.relative_path();

    if (p.empty() || p.is_absolute() || prefix.empty() || prefix.is_absolute())
        return false;

    auto pathIt = p.begin();

    for (const auto &part : prefix)
    {
        if (pathIt == p.end() || *pathIt != part)
            return false;

        ++pathIt;
    }

    return std::none_of(p.begin(), p.end(), [](const auto &part) {
        return part == "..";
    });
}

bool isInstallPrefixParent(const fs::path &p)
{
    const fs::path prefix =
        Blatman::Install::getInstallPaths().PREFIX.relative_path();

    if (p.empty() || p.is_absolute() || prefix.empty() || prefix.is_absolute())
        return false;

    if (std::any_of(p.begin(), p.end(), [](const auto &part) {
            return part == "..";
        }))
        return false;

    auto pathIt = p.begin();
    auto prefixIt = prefix.begin();

    for (; pathIt != p.end(); ++pathIt, ++prefixIt)
    {
        if (prefixIt == prefix.end() || *pathIt != *prefixIt)
            return false;
    }

    return prefixIt != prefix.end();
}

int openDirectory(int root, const fs::path &path)
{
    int current = ::dup(root);
    if (current < 0)
        return current;
    for (const auto &part : path)
    {
        if (part == "." || part.empty())
            continue;
        int next = ::openat(current, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int saved = errno;
        ::close(current);
        if (next < 0)
        {
            errno = saved;
            return -1;
        }
        current = next;
    }
    return current;
}
fs::path readLink(int parent, const fs::path &name)
{
    std::array<char, 65536> buffer{};
    auto count = ::readlinkat(parent, name.c_str(), buffer.data(), buffer.size());
    if (count < 0 || static_cast<std::size_t>(count) == buffer.size())
        throw std::runtime_error("Falha lendo link: " + name.string());
    return std::string(buffer.data(), static_cast<std::size_t>(count));
}
void validateLink(const Entry &original, const std::map<fs::path, Entry> &entries)
{
    fs::path pending = original.relative;
    for (int redirects = 0; redirects < 40; ++redirects)
    {
        fs::path current;
        bool redirected = false;
        for (auto it = pending.begin(); it != pending.end(); ++it)
        {
            current /= *it;
            const auto found = entries.find(current);
            if (found == entries.end())
                throw std::runtime_error("Link pendente: " + original.relative.string());
            if (found->second.type == fs::file_type::symlink)
            {
                const auto &target = found->second.link;
                fs::path next =
                    target.is_absolute() ? target.relative_path() : current.parent_path() / target;
                for (++it; it != pending.end(); ++it)
                    next /= *it;
                pending = next.lexically_normal();
                if (pending.filename().empty())
                    pending = pending.parent_path();
                if (!withinInstallPrefix(pending))
                    throw std::runtime_error("Link fora de ~/.blatman: " + original.relative.string());
                redirected = true;
                break;
            }
            if (std::next(it) != pending.end() && found->second.type != fs::file_type::directory)
                throw std::runtime_error("Link atravessa arquivo: " + original.relative.string());
        }
        if (!redirected)
            return;
    }
    throw std::runtime_error("Ciclo de links: " + original.relative.string());
}
void preflight(int root, const Entry &entry)
{
    fs::path current;
    for (const auto &part : entry.relative)
    {
        Descriptor parent(openDirectory(root, current));
        struct stat status{};
        if (::fstatat(parent.get(), part.c_str(), &status, AT_SYMLINK_NOFOLLOW) != 0)
        {
            if (errno == ENOENT)
                return;
            throw std::runtime_error("Falha verificando destino: " + entry.relative.string());
        }
        current /= part;
        bool directory = current != entry.relative || entry.type == fs::file_type::directory;
        if (!directory || !S_ISDIR(status.st_mode))
            throw std::runtime_error("Conflito no destino: " + current.string());
    }
}
void recordCreated(int parent, const fs::path &path, bool directory, std::vector<Created> &created)
{
    struct stat s{};
    if (::fstatat(parent, path.filename().c_str(), &s, AT_SYMLINK_NOFOLLOW) != 0)
        throw std::runtime_error("Falha registrando destino: " + path.string());
    created.push_back({path, s.st_dev, s.st_ino, directory});
}
bool rollback(int root, const std::vector<Created> &created)
{
    bool complete = true;
    for (auto it = created.rbegin(); it != created.rend(); ++it)
    {
        int fd = openDirectory(root, it->relative.parent_path());
        if (fd < 0)
        {
            std::cerr << "Rollback: confira " << it->relative << '\n';
            complete = false;
            continue;
        }
        Descriptor parent(fd);
        struct stat now{};
        const auto name = it->relative.filename();
        if (::fstatat(fd, name.c_str(), &now, AT_SYMLINK_NOFOLLOW) != 0)
        {
            if (errno != ENOENT)
            {
                std::cerr << "Rollback: confira " << it->relative << '\n';
                complete = false;
            }
            continue;
        }
        // Só remove o inode criado por esta publicação. Um destino substituído é
        // preservado e torna o rollback incompleto.
        if (now.st_dev != it->device || now.st_ino != it->inode)
        {
            std::cerr << "Rollback incompleto: identidade alterada em "
                      << it->relative << '\n';
            complete = false;
            continue;
        }
        if (::unlinkat(fd, name.c_str(), it->directory ? AT_REMOVEDIR : 0) != 0)
        {
            std::cerr << "Rollback incompleto: não foi possível remover "
                      << it->relative << ": " << std::strerror(errno) << '\n';
            complete = false;
            continue;
        }
        if (::fsync(fd) != 0)
        {
            std::cerr << "Rollback: não foi possível sincronizar "
                      << it->relative.parent_path() << '\n';
            complete = false;
        }
    }
    return complete;
}

std::vector<std::string> collectStagedPrefixArtifactPaths(
    const fs::path &stagePath,
    const std::string &packageName)
{
    const fs::path prefixRel =
        Blatman::Install::getInstallPaths().PREFIX.relative_path();
    const fs::path stagedPrefix = fs::canonical(stagePath) / prefixRel;
    if (!fs::exists(stagedPrefix) || !fs::is_directory(stagedPrefix))
        throw std::runtime_error("Staging não contém hierarquia de prefixo ~/.blatman.");

    std::vector<std::string> planned;
    for (const auto &entry : fs::recursive_directory_iterator(stagedPrefix))
    {
        if (entry.symlink_status().type() == fs::file_type::directory)
            continue;
        planned.push_back(entry.path().lexically_relative(stagedPrefix).generic_string());
    }

    const std::string manifestRel = "manifests/" + packageName + ".json";
    if (std::find(planned.begin(), planned.end(), manifestRel) == planned.end())
        planned.push_back(manifestRel);

    return planned;
}
} // namespace

bool publishTreeLocked(
    const fs::path &stagePath,
    const Blatman::Operations::DestinationLock &destinationLock,
    bool *rollbackComplete)
{
    if (rollbackComplete)
        *rollbackComplete = true;

    std::vector<Created> created;
    try
    {
        if (destinationLock.fd() < 0)
            throw std::runtime_error("Trava de destino inválida.");
        const auto stage = fs::canonical(stagePath);
        Descriptor source(::open(stage.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        const int rootFd = destinationLock.fd();

        std::map<fs::path, Entry> entries;
        std::size_t files = 0;
        for (const auto &item : fs::recursive_directory_iterator(stage))
        {
            const auto relative = item.path().lexically_relative(stage);
            const auto status = item.symlink_status();
            const auto type = status.type();

            const bool prefixParentDirectory =
                type == fs::file_type::directory && isInstallPrefixParent(relative);

            if (!withinInstallPrefix(relative) && !prefixParentDirectory)
                throw std::runtime_error("Receita tentou instalar fora de ~/.blatman: " +
                                         relative.string());
            if (type != fs::file_type::directory && type != fs::file_type::regular &&
                type != fs::file_type::symlink)
                throw std::runtime_error("Tipo não suportado: " + relative.string());
            if (type != fs::file_type::symlink &&
                (status.permissions() & (fs::perms::set_uid | fs::perms::set_gid)) !=
                    fs::perms::none)
                throw std::runtime_error("Permissões especiais não suportadas: " +
                                         relative.string());
            entries.emplace(
                relative,
                Entry{relative, type,
                      type == fs::file_type::symlink ? fs::read_symlink(item.path()) : fs::path{}});
            files += type != fs::file_type::directory;
        }
        if (!files)
            throw std::runtime_error("A receita não preparou arquivos para instalar.");
        for (const auto &[name, entry] : entries)
        {
            (void)name;
            if (entry.type == fs::file_type::symlink)
                validateLink(entry, entries);
            preflight(rootFd, entry);
        }
        created.reserve(entries.size());
        bool rollbackCanBeComplete = true;
        const auto registerCreated = [&](int parentFd, const fs::path &path, bool directory) {
            try
            {
                recordCreated(parentFd, path, directory, created);
            }
            catch (...)
            {
                rollbackCanBeComplete = false;
                throw;
            }
        };
        try
        {
            for (const auto &[relative, entry] : entries)
            {
                Descriptor parent(openDirectory(rootFd, relative.parent_path()));
                const auto name = relative.filename();
                if (entry.type == fs::file_type::directory)
                {
                    if (::mkdirat(parent.get(), name.c_str(), 0755) == 0)
                    {
                        registerCreated(parent.get(), relative, true);
                        if (::fsync(parent.get()) != 0)
                            throw std::runtime_error("Falha sincronizando diretório: " + relative.string());
                    }
                    else if (errno != EEXIST)
                        throw std::runtime_error("Falha criando diretorio: " + relative.string());
                    Descriptor directory(::openat(parent.get(), name.c_str(),
                                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
                    continue;
                }
                Descriptor sourceParent(openDirectory(source.get(), relative.parent_path()));
                if (entry.type == fs::file_type::symlink)
                {
                    if (readLink(sourceParent.get(), name) != entry.link)
                        throw std::runtime_error("Link mudou durante instalação: " +
                                                 relative.string());
                    if (::symlinkat(entry.link.c_str(), parent.get(), name.c_str()) != 0)
                        throw std::runtime_error("Falha criando link: " + relative.string());
                    registerCreated(parent.get(), relative, false);
                    if (::fsync(parent.get()) != 0)
                        throw std::runtime_error("Falha sincronizando link: " + relative.string());
                    continue;
                }
                Descriptor input(::openat(sourceParent.get(), name.c_str(),
                                          O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
                struct stat s{};
                if (::fstat(input.get(), &s) != 0 || !S_ISREG(s.st_mode) ||
                    (s.st_mode & (S_ISUID | S_ISGID)))
                    throw std::runtime_error("Arquivo mudou durante instalação: " +
                                             relative.string());
                Descriptor output(::openat(parent.get(), name.c_str(),
                                           O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                                           0600));
                struct stat copied{};
                if (::fstat(output.get(), &copied) != 0)
                {
                    rollbackCanBeComplete = false;
                    throw std::runtime_error("Falha registrando cópia criada.");
                }
                try
                {
                    created.push_back({relative, copied.st_dev, copied.st_ino, false});
                }
                catch (...)
                {
                    rollbackCanBeComplete = false;
                    throw;
                }
                std::array<char, 65536> buffer{};
                while (true)
                {
                    auto count = ::read(input.get(), buffer.data(), buffer.size());
                    if (count == 0)
                        break;
                    if (count < 0)
                    {
                        if (errno == EINTR)
                            continue;
                        throw std::runtime_error("Falha lendo " + relative.string());
                    }
                    ssize_t offset = 0;
                    while (offset < count)
                    {
                        auto written = ::write(output.get(), buffer.data() + offset,
                                               static_cast<std::size_t>(count - offset));
                        if (written < 0 && errno == EINTR)
                            continue;
                        if (written <= 0)
                            throw std::runtime_error("Falha gravando " + relative.string());
                        offset += written;
                    }
                }
                // Nunca publica binarios gravaveis por grupo/outros.
                if (::fchmod(output.get(), s.st_mode & 0755) != 0 || ::fsync(output.get()) != 0)
                    throw std::runtime_error("Falha finalizando " + relative.string());
                if (::fsync(parent.get()) != 0)
                    throw std::runtime_error("Falha sincronizando destino: " + relative.string());
            }
        }
        catch (...)
        {
            const bool rollbackOk = rollback(rootFd, created) && rollbackCanBeComplete;
            if (rollbackComplete)
                *rollbackComplete = rollbackOk;
            if (!rollbackOk)
                std::cerr << "Aviso: rollback incompleto; journal preservado para inspeção.\n";
            throw;
        }
        return true;
    }
    catch (const std::exception &error)
    {
        std::cerr << "Instalação interrompida: " << error.what() << '\n';
        return false;
    }
}

bool publishTree(const fs::path &stagePath, const fs::path &rootPath)
{
    try
    {
        const fs::path canonicalRoot = Blatman::Operations::resolveTargetRoot(rootPath);
        const Blatman::Operations::DestinationLock destinationLock(canonicalRoot);
        return publishTreeLocked(stagePath, destinationLock);
    }
    catch (const std::exception &error)
    {
        std::cerr << "Instalação interrompida: " << error.what() << '\n';
        return false;
    }
}

bool publishPackageWithManifestLocked(
    const fs::path &stagePath,
    const Blatman::Operations::DestinationLock &destinationLock,
    const std::string &packageName,
    const Blatman::Install::InstallOrigin &origin)
{
    const fs::path &canonicalRoot = destinationLock.canonicalRoot();
    try
    {
        Blatman::Install::recoverInterruptedJournals(canonicalRoot);
        Blatman::Install::stagePackageManifest(stagePath, packageName, origin);
        const auto plannedPaths = collectStagedPrefixArtifactPaths(stagePath, packageName);
        const fs::path stagedManifest =
            fs::canonical(stagePath) /
            Blatman::Install::getInstallPaths().PREFIX.relative_path() /
            "manifests" / (packageName + ".json");
        const std::string expectedManifestSha256 =
            Blatman::Install::computeFileSha256(stagedManifest);
        Blatman::Install::writePackageJournal(
            canonicalRoot,
            "install",
            packageName,
            plannedPaths,
            expectedManifestSha256);
    }
    catch (const std::exception &error)
    {
        std::cerr << "Falha preparando manifesto/journal do pacote '" << packageName
                  << "': " << error.what() << '\n';
        return false;
    }

    bool rollbackComplete = true;
    const bool published = publishTreeLocked(stagePath, destinationLock, &rollbackComplete);
    if (published || rollbackComplete)
    {
        // Em sucesso, o manifesto íntegro permite reconhecer uma publicação concluída.
        // Em falha com rollback confirmado, não há artefatos desta operação a recuperar.
        Blatman::Install::removePackageJournal(canonicalRoot, packageName);
    }
    else
    {
        std::cerr << "Journal de '" << packageName
                  << "' mantido porque não foi possível confirmar a limpeza do rollback.\n";
    }
    return published;
}

bool publishPackageWithManifest(
    const fs::path &stagePath,
    const fs::path &rootPath,
    const std::string &packageName,
    const Blatman::Install::InstallOrigin &origin)
{
    try
    {
        const fs::path canonicalRoot = Blatman::Operations::resolveTargetRoot(rootPath);
        const Blatman::Operations::DestinationLock destinationLock(canonicalRoot);
        return publishPackageWithManifestLocked(
            stagePath,
            destinationLock,
            packageName,
            origin);
    }
    catch (const std::exception &error)
    {
        std::cerr << "Instalação interrompida: " << error.what() << '\n';
        return false;
    }
}
