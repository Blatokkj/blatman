#include "operations/update.hpp"

#include "operations/builder/projectWorkflow.hpp"
#include "operations/installation/base/baseInstall.hpp"
#include "operations/installation/details/operationHelpers.hpp"
#include "operations/installation/install.hpp"
#include "operations/installation/installManifest.hpp"
#include "operations/installation/temporaryDirectory.hpp"
#include "operations/remove.hpp"
#include "shell.hpp"

#include <exception>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <unistd.h>

namespace fs = std::filesystem;

namespace
{

struct ParsedUpdateArgs
{
    std::string packageName;
    bool all = false;
    bool force = false;
};

ParsedUpdateArgs parseUpdateArguments(const std::string& raw)
{
    std::istringstream stream(raw);
    std::vector<std::string> tokens;
    std::string token;
    while (stream >> token)
        tokens.push_back(std::move(token));

    ParsedUpdateArgs parsed;
    for (const auto& item : tokens)
    {
        if (item == "--force" || item == "-f")
        {
            if (parsed.force)
                throw std::runtime_error("Opção --force duplicada.");
            parsed.force = true;
            continue;
        }

        if (item == "--all" || item == "-a")
        {
            if (parsed.all)
                throw std::runtime_error("Opção --all duplicada.");
            parsed.all = true;
            continue;
        }

        if (!item.empty() && item.front() == '-')
            throw std::runtime_error("Opção inválida para update: " + item);

        if (!parsed.packageName.empty())
            throw std::runtime_error("Informe apenas um pacote por vez ou use --all.");

        parsed.packageName = item;
    }

    if (parsed.all && !parsed.packageName.empty())
        throw std::runtime_error("Não combine --all com o nome de um pacote específico.");

    if (!parsed.all && parsed.packageName.empty())
        throw std::runtime_error("Informe o pacote a atualizar ou --all. Ex.: blatman update <pacote>");

    if (!parsed.all)
    {
        if (parsed.packageName.find('/') != std::string::npos ||
            parsed.packageName.find(':') != std::string::npos)
        {
            throw std::runtime_error(
                "Informe o nome do pacote instalado (ex.: repo), não a URL: " + parsed.packageName);
        }

        if (!Blatman::Operations::isValidPackageName(parsed.packageName))
            throw std::runtime_error("Nome de pacote inválido: " + parsed.packageName);
    }

    return parsed;
}

std::string trimLine(std::string value)
{
    while (!value.empty() &&
           (value.back() == '\n' || value.back() == '\r' ||
            value.back() == ' ' || value.back() == '\t'))
    {
        value.pop_back();
    }
    return value;
}

// Atualiza o espelho em ~/.blatman-cache sob a CacheLock já adquirida pela transação de update.
std::string syncCachedRepositoryLocked(
    const std::string& originUrl,
    const Install& installer,
    const fs::path& cacheRoot,
    const Blatman::Operations::CacheLock& cacheLock)
{
    if (cacheLock.fd() < 0)
        throw std::runtime_error("Trava do cache inválida.");

    const auto cloned = installer.clone(originUrl, cacheRoot);
    if (!cloned)
        throw std::runtime_error("Não foi possível preparar o cache de " + originUrl);

    const fs::path repoDir = fs::canonical(*cloned);
    const std::string gitCmd = "git -C " + quoteShell(repoDir.string());

    runShell(gitCmd + " worktree prune", false);

    std::cout << "Verificando atualizações em " << originUrl << "...\n";
    if (!runShell(gitCmd + " fetch --force --prune --tags origin", false).success)
        throw std::runtime_error("Falha ao buscar atualizações remotas de " + originUrl);

    std::string targetRef;
    const CommandResult symRef =
        runShell(gitCmd + " symbolic-ref --quiet --short refs/remotes/origin/HEAD", false);
    if (symRef.success)
    {
        targetRef = trimLine(symRef.output);
    }
    else
    {
        for (const char* candidate : {"refs/remotes/origin/main", "refs/remotes/origin/master"})
        {
            if (runShell(gitCmd + " rev-parse --verify --quiet " + std::string(candidate), false).success)
            {
                targetRef = candidate;
                break;
            }
        }
    }

    if (targetRef.empty())
    {
        const CommandResult upstream =
            runShell(gitCmd + " rev-parse --abbrev-ref --symbolic-full-name @{u}", false);
        if (upstream.success)
            targetRef = trimLine(upstream.output);
    }

    if (targetRef.empty())
        throw std::runtime_error("Não foi possível determinar a branch remota padrão em " + repoDir.string());

    if (!runShell(gitCmd + " reset --hard " + quoteShell(targetRef), false).success)
        throw std::runtime_error("Falha ao atualizar o cache local para " + targetRef);

    std::error_code ec;
    if (fs::is_regular_file(repoDir / ".gitmodules", ec))
    {
        runShell(gitCmd + " submodule sync --recursive", false);
        if (!runShell(gitCmd + " submodule update --init --recursive", false).success)
            throw std::runtime_error("Falha ao atualizar submódulos do repositório em cache.");
    }

    return Blatman::Install::resolveGitHeadCommit(repoDir);
}

class PackageBackup
{
    fs::path canonicalRoot_;
    fs::path prefixRoot_;
    fs::path backupDir_;
    Blatman::Install::InstallManifest manifest_;
    bool armed_ = false;
    bool restoreAttempted_ = false;

    static bool artifactMatches(
        const fs::path& path,
        const Blatman::Install::ArtifactRecord& artifact)
    {
        std::error_code ec;
        const auto status = fs::symlink_status(path, ec);
        if (ec == std::errc::no_such_file_or_directory ||
            status.type() == fs::file_type::not_found)
            return false;
        if (ec)
            throw fs::filesystem_error("Falha verificando artefato restaurado", path, ec);

        if (artifact.isSymlink)
        {
            if (status.type() != fs::file_type::symlink)
                return false;
            const fs::path target = fs::read_symlink(path, ec);
            return !ec && target.generic_string() == artifact.linkTarget;
        }

        if (status.type() != fs::file_type::regular)
            return false;
        const auto size = fs::file_size(path, ec);
        if (ec || size != artifact.sizeBytes)
            return false;
        return Blatman::Install::computeFileSha256(path) == artifact.sha256;
    }

    bool validateBackupSourceParents(const fs::path& relative) const
    {
        fs::path current = prefixRoot_;
        std::error_code ec;
        auto status = fs::symlink_status(current, ec);
        if (ec || status.type() != fs::file_type::directory)
            throw std::runtime_error("Prefixo de instalação inválido durante o backup.");

        for (const auto& part : relative.parent_path())
        {
            current /= part;
            ec.clear();
            status = fs::symlink_status(current, ec);
            if (ec == std::errc::no_such_file_or_directory ||
                status.type() == fs::file_type::not_found)
                return false;
            if (ec || status.type() != fs::file_type::directory)
                throw std::runtime_error(
                    "Diretório pai inseguro durante o backup: " + current.string());
        }
        return true;
    }

    void ensureSafeParentDirectories(const fs::path& relative) const
    {
        fs::path current = prefixRoot_;
        std::error_code ec;
        const auto rootStatus = fs::symlink_status(current, ec);
        if (ec || rootStatus.type() != fs::file_type::directory)
            throw std::runtime_error("Prefixo de instalação inválido durante restauração.");

        for (const auto& part : relative.parent_path())
        {
            current /= part;
            ec.clear();
            auto status = fs::symlink_status(current, ec);
            if (ec == std::errc::no_such_file_or_directory ||
                status.type() == fs::file_type::not_found)
            {
                ec.clear();
                if (!fs::create_directory(current, ec) && ec)
                    throw fs::filesystem_error("Falha criando diretório de restauração", current, ec);
                ec.clear();
                status = fs::symlink_status(current, ec);
            }
            if (ec || status.type() != fs::file_type::directory)
                throw std::runtime_error(
                    "Diretório pai inseguro durante restauração: " + current.string());
        }
    }

public:
    PackageBackup(
        const fs::path& canonicalRoot,
        const fs::path& workspaceDir,
        Blatman::Install::InstallManifest manifest)
        : canonicalRoot_(canonicalRoot),
          prefixRoot_(Blatman::Operations::resolveTargetPrefix(canonicalRoot)),
          backupDir_(workspaceDir / "backup"),
          manifest_(std::move(manifest))
    {
        fs::create_directories(backupDir_ / "files");

        // O backup representa o estado REAL encontrado no disco. Isso também torna
        // --force reversível quando o usuário modificou ou removeu artefatos.
        std::vector<Blatman::Install::ArtifactRecord> snapshotArtifacts;
        snapshotArtifacts.reserve(manifest_.artifacts.size());

        for (auto artifact : manifest_.artifacts)
        {
            const fs::path src = prefixRoot_ / artifact.relativePath;
            const fs::path dst = backupDir_ / "files" / artifact.relativePath;

            if (!validateBackupSourceParents(fs::path(artifact.relativePath)))
                continue;

            std::error_code ec;
            const auto status = fs::symlink_status(src, ec);
            if (ec == std::errc::no_such_file_or_directory ||
                status.type() == fs::file_type::not_found)
            {
                continue;
            }
            if (ec)
                throw fs::filesystem_error("Falha inspecionando artefato para backup", src, ec);

            fs::create_directories(dst.parent_path());
            if (status.type() == fs::file_type::symlink)
            {
                if (!artifact.isSymlink)
                    throw std::runtime_error(
                        "Tipo do artefato mudou para symlink; backup recusado: " + src.string());
                const fs::path target = fs::read_symlink(src);
                if (target.generic_string() != artifact.linkTarget)
                    throw std::runtime_error(
                        "Alvo de symlink foi alterado; backup recusado: " + src.string());
                fs::create_symlink(target, dst);
                artifact.isSymlink = true;
                artifact.sizeBytes = 0;
                artifact.sha256.clear();
                artifact.linkTarget = target.generic_string();
            }
            else if (status.type() == fs::file_type::regular)
            {
                if (artifact.isSymlink)
                    throw std::runtime_error(
                        "Tipo do artefato mudou de symlink para arquivo; backup recusado: " +
                        src.string());
                if ((status.permissions() & (fs::perms::set_uid | fs::perms::set_gid)) !=
                    fs::perms::none)
                    throw std::runtime_error(
                        "Permissão setuid/setgid encontrada; backup recusado: " + src.string());
                fs::copy_file(src, dst, fs::copy_options::none);
                constexpr fs::perms safePermissionMask =
                    fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec |
                    fs::perms::group_read | fs::perms::group_exec |
                    fs::perms::others_read | fs::perms::others_exec;
                fs::permissions(
                    dst, status.permissions() & safePermissionMask,
                    fs::perm_options::replace);
                artifact.isSymlink = false;
                artifact.sizeBytes = fs::file_size(dst);
                artifact.sha256 = Blatman::Install::computeFileSha256(dst);
                artifact.linkTarget.clear();
            }
            else
            {
                throw std::runtime_error(
                    "Tipo de artefato não suportado no backup: " + src.string());
            }

            snapshotArtifacts.push_back(std::move(artifact));
        }

        manifest_.artifacts = std::move(snapshotArtifacts);
        armed_ = true;
    }

    ~PackageBackup()
    {
        // Garante tentativa de restauração também quando uma exceção escapar do fluxo
        // principal depois que a versão antiga já tiver sido removida.
        if (armed_ && !restoreAttempted_)
            (void)restoreIfArmed();
    }

    PackageBackup(const PackageBackup&) = delete;
    PackageBackup& operator=(const PackageBackup&) = delete;

    void disarm() noexcept { armed_ = false; }

    bool restoreIfArmed() noexcept
    {
        if (!armed_)
            return true;
        if (restoreAttempted_)
            return false;
        restoreAttempted_ = true;

        bool complete = true;
        try
        {
            for (const auto& artifact : manifest_.artifacts)
            {
                const fs::path backupPath = backupDir_ / "files" / artifact.relativePath;
                const fs::path destination = prefixRoot_ / artifact.relativePath;

                try
                {
                    std::error_code ec;
                    const auto backupStatus = fs::symlink_status(backupPath, ec);
                    if (ec || (backupStatus.type() != fs::file_type::regular &&
                               backupStatus.type() != fs::file_type::symlink))
                    {
                        throw std::runtime_error(
                            "Cópia de segurança ausente ou inválida: " + artifact.relativePath);
                    }

                    const bool destinationParentsExist =
                        validateBackupSourceParents(fs::path(artifact.relativePath));
                    if (destinationParentsExist)
                    {
                        const auto destinationStatus = fs::symlink_status(destination, ec);
                        if (!ec && destinationStatus.type() != fs::file_type::not_found)
                        {
                            if (!artifactMatches(destination, artifact))
                            {
                                throw std::runtime_error(
                                    "Destino ocupado por conteúdo diferente; preservado: " +
                                    artifact.relativePath);
                            }
                            continue;
                        }
                        if (ec && ec != std::errc::no_such_file_or_directory)
                            throw fs::filesystem_error(
                                "Falha verificando destino da restauração", destination, ec);
                    }

                    ensureSafeParentDirectories(fs::path(artifact.relativePath));
                    if (artifact.isSymlink)
                    {
                        fs::create_symlink(artifact.linkTarget, destination);
                    }
                    else
                    {
                        fs::copy_file(backupPath, destination, fs::copy_options::none);
                    }

                    if (!artifactMatches(destination, artifact))
                        throw std::runtime_error(
                            "Verificação posterior à restauração falhou: " +
                            artifact.relativePath);
                }
                catch (const std::exception& error)
                {
                    complete = false;
                    std::cerr << "Falha restaurando '" << artifact.relativePath
                              << "': " << error.what() << '\n';
                }
            }

            if (!complete)
            {
                std::cerr << "A restauração de '" << manifest_.packageName
                          << "' ficou incompleta. O manifesto anterior não foi publicado.\n";
                return false;
            }

            // Sempre substitui o manifesto atual (inclusive um manifesto reduzido deixado
            // por remove parcial) pelo snapshot correspondente aos arquivos restaurados.
            Blatman::Install::writePackageManifestAtomic(canonicalRoot_, manifest_);

            std::vector<std::string> integrityErrors;
            if (!Blatman::Install::verifyManifestIntegrity(
                    canonicalRoot_, manifest_, &integrityErrors))
            {
                std::cerr << "Manifesto restaurado, mas a verificação encontrou problemas:\n";
                for (const auto& error : integrityErrors)
                    std::cerr << " - " << error << '\n';
                return false;
            }

            armed_ = false;
            std::cerr << "Versão anterior de '" << manifest_.packageName
                      << "' restaurada e verificada.\n";
            return true;
        }
        catch (const std::exception& error)
        {
            std::cerr << "Aviso: não foi possível concluir a restauração automática de '"
                      << manifest_.packageName << "': " << error.what() << '\n';
            return false;
        }
        catch (...)
        {
            std::cerr << "Aviso: erro inesperado ao restaurar '"
                      << manifest_.packageName << "'.\n";
            return false;
        }
    }
};
} // namespace

bool updatePackageAtRoot(
    const std::string& packageName,
    const fs::path& rootPath,
    bool force)
{
    try
    {
        if (::geteuid() == 0)
        {
            std::cerr << "Execute sem sudo: a atualização ocorre no diretório do usuário.\n";
            return false;
        }

        if (!Blatman::Operations::isValidPackageName(packageName))
        {
            std::cerr << "Nome de pacote inválido: " << packageName << '\n';
            return false;
        }

        const fs::path canonicalRoot = Blatman::Operations::resolveTargetRoot(rootPath);

        // Ciclo coordenado de atualização: mantém a trava exclusiva do destino durante toda
        // a sincronização, remoção, instalação e eventual restauração em falhas detectadas.
        const Blatman::Operations::DestinationLock destinationLock(canonicalRoot);
        Blatman::Install::recoverInterruptedJournals(canonicalRoot);

        const auto manifest = Blatman::Install::loadPackageManifest(canonicalRoot, packageName);
        if (!manifest)
        {
            std::cerr << "Pacote '" << packageName << "' não está instalado.\n";
            return false;
        }

        if (manifest->origin.url.empty())
        {
            std::cerr << "Manifesto de '" << packageName << "' não possui origem registrada.\n";
            return false;
        }

        if (manifest->origin.url.starts_with("local:"))
        {
            std::cerr << "Pacote '" << packageName << "' foi instalado localmente ("
                      << manifest->origin.url.substr(6)
                      << "). Para atualizar, remova com 'blatman remove " << packageName
                      << "' e compile novamente com 'blatman build'.\n";
            return false;
        }

        if (!manifest->origin.url.starts_with("https://"))
        {
            std::cerr << "Origem não suportada para atualização automática: "
                      << manifest->origin.url << '\n';
            return false;
        }

        std::vector<std::string> integrityErrors;
        if (!Blatman::Install::verifyManifestIntegrity(canonicalRoot, *manifest, &integrityErrors) &&
            !force)
        {
            std::cerr << "Falha na verificação de integridade de '" << packageName << "':\n";
            for (const auto& err : integrityErrors)
                std::cerr << " - " << err << '\n';
            std::cerr << "Use --force para forçar a atualização.\n";
            return false;
        }

        const std::string identity = Blatman::Operations::normalizeRepoIdentity(manifest->origin.url);
        const fs::path cacheRoot =
            Blatman::Install::getInstallPaths().homePath / ".blatman-cache";
        fs::create_directories(cacheRoot);
        const auto cacheLock = Blatman::Operations::acquireCacheLock(cacheRoot, identity);

        const Install installer(canonicalRoot);
        const std::string latestCommit =
            syncCachedRepositoryLocked(manifest->origin.url, installer, cacheRoot, cacheLock);

        if (!force && !latestCommit.empty() &&
            !manifest->origin.commit.empty() && latestCommit == manifest->origin.commit)
        {
            std::cout << "Pacote '" << packageName << "' já está atualizado ("
                      << latestCommit.substr(0, 12) << ").\n";
            return true;
        }

        TemporaryDirectory backupWorkspace;
        PackageBackup backup(canonicalRoot, backupWorkspace.path(), *manifest);

        std::cout << "Removendo versão anterior de '" << packageName << "'...\n";
        if (!removePackageLocked(packageName, destinationLock, force))
        {
            if (!backup.restoreIfArmed())
                std::cerr << "Atenção: a versão anterior não pôde ser totalmente restaurada. "
                             "Verifique o manifesto e os artefatos de '"
                          << packageName << "'.\n";
            return false;
        }

        std::cout << "Instalando nova versão de '" << packageName << "'...\n";
        if (!installProjectLocked(manifest->origin.url, installer, destinationLock, &cacheLock))
        {
            std::cerr << "Falha ao instalar a nova versão de '" << packageName << "'.\n";
            if (!backup.restoreIfArmed())
                std::cerr << "Atenção: a versão anterior não pôde ser totalmente restaurada. "
                             "Verifique o manifesto e os artefatos de '"
                          << packageName << "'.\n";
            return false;
        }

        backup.disarm();
        std::cout << "Pacote '" << packageName << "' atualizado com sucesso!\n";
        return true;
    }
    catch (const std::exception& error)
    {
        std::cerr << "Atualização interrompida: " << error.what() << '\n';
        return false;
    }
}

bool updateCommand(const std::string& argument)
{
    try
    {
        const ParsedUpdateArgs parsed = parseUpdateArguments(argument);
        const fs::path targetRoot = Blatman::Operations::resolveDestinationRootFromEnv(false);

        if (!parsed.all)
            return updatePackageAtRoot(parsed.packageName, targetRoot, parsed.force);

        const auto manifests = Blatman::Install::listInstalledManifests(targetRoot);
        if (manifests.empty())
        {
            std::cout << "Nenhum pacote instalado para atualizar.\n";
            return true;
        }

        bool allSucceeded = true;
        for (const auto& manifest : manifests)
        {
            if (manifest.origin.url.starts_with("local:"))
            {
                std::cout << "Ignorando pacote local '" << manifest.packageName << "'.\n";
                continue;
            }

            if (!updatePackageAtRoot(manifest.packageName, targetRoot, parsed.force))
                allSucceeded = false;
        }

        return allSucceeded;
    }
    catch (const std::exception& error)
    {
        std::cerr << "Erro: " << error.what() << '\n';
        return false;
    }
}
