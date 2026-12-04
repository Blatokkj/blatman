#include "operations/update.hpp"
#include "operations/remove.hpp"
#include "operations/builder/projectWorkflow.hpp"
#include "operations/installation/install.hpp"
#include "operations/installation/installManifest.hpp"
#include "operations/installation/temporaryDirectory.hpp"
#include "operations/installation/base/baseInstall.hpp"
#include "operations/installation/details/operationHelpers.hpp"
#include "shell.hpp"

#include <filesystem>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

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

// Atualiza o espelho em ~/.blatman-cache antes de chamar installProject,
// pois Install::clone reutiliza o checkout existente sem executar git fetch.
std::string syncCachedRepository(const std::string& originUrl, const Install& installer)
{
    const std::string identity = Blatman::Operations::normalizeRepoIdentity(originUrl);
    const fs::path cacheRoot =
        Blatman::Install::getInstallPaths().homePath / ".blatman-cache";
    fs::create_directories(cacheRoot);

    const auto cacheLock = Blatman::Operations::acquireCacheLock(cacheRoot, identity);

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
    fs::path prefixRoot_;
    fs::path backupDir_;
    Blatman::Install::InstallManifest manifest_;
    bool armed_ = false;

public:
    PackageBackup(
        const fs::path& canonicalRoot,
        const fs::path& workspaceDir,
        Blatman::Install::InstallManifest manifest)
        : prefixRoot_(Blatman::Operations::resolveTargetPrefix(canonicalRoot)),
          backupDir_(workspaceDir / "backup"),
          manifest_(std::move(manifest))
    {
        fs::create_directories(backupDir_ / "files");
        fs::copy_file(
            prefixRoot_ / "manifests" / (manifest_.packageName + ".json"),
            backupDir_ / "manifest.json",
            fs::copy_options::overwrite_existing);

        for (const auto& art : manifest_.artifacts)
        {
            const fs::path src = prefixRoot_ / art.relativePath;
            const fs::path dst = backupDir_ / "files" / art.relativePath;

            std::error_code ec;
            const auto st = fs::symlink_status(src, ec);
            if (ec || st.type() == fs::file_type::not_found)
                continue;

            fs::create_directories(dst.parent_path());
            if (st.type() == fs::file_type::symlink)
                fs::create_symlink(fs::read_symlink(src), dst);
            else if (st.type() == fs::file_type::regular)
                fs::copy_file(src, dst, fs::copy_options::overwrite_existing);
        }

        armed_ = true;
    }

    void disarm() noexcept { armed_ = false; }

    void restoreIfArmed() noexcept
    {
        if (!armed_)
            return;

        try
        {
            for (const auto& art : manifest_.artifacts)
            {
                const fs::path src = backupDir_ / "files" / art.relativePath;
                const fs::path dst = prefixRoot_ / art.relativePath;

                std::error_code ec;
                const auto srcStatus = fs::symlink_status(src, ec);
                if (ec || srcStatus.type() == fs::file_type::not_found)
                    continue;
                if (fs::symlink_status(dst, ec).type() != fs::file_type::not_found)
                    continue;

                fs::create_directories(dst.parent_path(), ec);
                if (srcStatus.type() == fs::file_type::symlink)
                    fs::create_symlink(fs::read_symlink(src, ec), dst, ec);
                else if (srcStatus.type() == fs::file_type::regular)
                    fs::copy_file(src, dst, fs::copy_options::none, ec);
            }

            const fs::path manifestDst =
                prefixRoot_ / "manifests" / (manifest_.packageName + ".json");
            std::error_code ec;
            if (fs::symlink_status(manifestDst, ec).type() == fs::file_type::not_found)
            {
                fs::create_directories(manifestDst.parent_path(), ec);
                fs::copy_file(backupDir_ / "manifest.json", manifestDst, fs::copy_options::none, ec);
            }

            std::cerr << "Versão anterior de '" << manifest_.packageName << "' restaurada.\n";
        }
        catch (...)
        {
            std::cerr << "Aviso: não foi possível concluir a restauração automática de '"
                      << manifest_.packageName << "'.\n";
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

        const Install installer(canonicalRoot);
        const std::string latestCommit = syncCachedRepository(manifest->origin.url, installer);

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
        if (!removePackageAtRoot(packageName, canonicalRoot, force))
            return false;

        std::cout << "Instalando nova versão de '" << packageName << "'...\n";
        if (!installProject(manifest->origin.url, installer))
        {
            std::cerr << "Falha ao instalar a nova versão de '" << packageName << "'.\n";
            backup.restoreIfArmed();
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
        const fs::path targetRoot = Blatman::Operations::resolveDestinationRootFromEnv();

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
