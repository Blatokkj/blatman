#include "operations/installation/installManifest.hpp"

#include "operations/installation/base/baseInstall.hpp"
#include "operations/installation/details/manifests/manifestInternal.hpp"
#include "shell.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

namespace Blatman::Install {

using detail::currentIso8601Utc;
using detail::fromJson;
using detail::isValidPackageName;
using detail::openOrCreateDirNoFollow;
using detail::resolvePrefixInRoot;
using detail::toJson;
using detail::writeFileAtomicInDir;

std::string derivePackageNameFromUrl(const std::string& url) {
    std::string cleaned = url;
    while (!cleaned.empty() && cleaned.back() == '/') {
        cleaned.pop_back();
    }
    if (cleaned.ends_with(".git")) {
        cleaned.resize(cleaned.size() - 4);
    }
    const auto slashPos = cleaned.find_last_of('/');
    std::string candidate =
        (slashPos == std::string::npos) ? cleaned : cleaned.substr(slashPos + 1);

    if (!isValidPackageName(candidate)) {
        throw std::runtime_error("Nao foi possivel derivar nome de pacote valido da URL: " + url);
    }
    return candidate;
}

std::string resolveGitHeadCommit(const fs::path& sourceDir) {
    std::error_code ec;
    if (!fs::exists(sourceDir / ".git", ec)) {
        return "";
    }
    const CommandResult res = runShell(
        "git -C " + quoteShell(sourceDir.string()) + " rev-parse HEAD",
        false);
    if (!res.success) {
        return "";
    }
    std::string commit = res.output;
    while (!commit.empty() &&
           (commit.back() == '\n' || commit.back() == '\r' || commit.back() == ' ')) {
        commit.pop_back();
    }
    return commit;
}

fs::path stagePackageManifest(
    const fs::path& stagePath,
    const std::string& packageName,
    const InstallOrigin& origin) {
    if (!isValidPackageName(packageName)) {
        throw std::runtime_error("Nome de pacote invalido para manifesto: " + packageName);
    }

    const fs::path stageCanonical = fs::canonical(stagePath);
    const fs::path stagedPrefix = resolvePrefixInRoot(stageCanonical);
    if (!fs::exists(stagedPrefix) || !fs::is_directory(stagedPrefix)) {
        throw std::runtime_error("Staging nao contem hierarquia de prefixo ~/.blatman.");
    }

    const fs::path manifestRelDir = fs::path("manifests");
    const fs::path manifestRelFile = manifestRelDir / (packageName + ".json");
    const fs::path stagedManifestDir = stagedPrefix / manifestRelDir;
    const fs::path stagedManifestFile = stagedPrefix / manifestRelFile;

    if (fs::exists(stagedManifestFile)) {
        throw std::runtime_error("Manifesto ja existe no staging: " + stagedManifestFile.string());
    }

    InstallManifest manifest;
    manifest.schemaVersion = 1;
    manifest.packageName = packageName;
    manifest.installedAtUtc = currentIso8601Utc();
    manifest.origin = origin;

    for (const auto& entry : fs::recursive_directory_iterator(stagedPrefix)) {
        const fs::path relToPrefix = entry.path().lexically_relative(stagedPrefix);
        const auto status = entry.symlink_status();
        const auto type = status.type();

        if (type == fs::file_type::directory) {
            continue;
        }

        ArtifactRecord record;
        record.relativePath = relToPrefix.generic_string();

        if (type == fs::file_type::symlink) {
            record.isSymlink = true;
            record.linkTarget = fs::read_symlink(entry.path()).generic_string();
            record.sizeBytes = 0;
        } else if (type == fs::file_type::regular) {
            record.isSymlink = false;
            record.sizeBytes = fs::file_size(entry.path());
            record.sha256 = computeFileSha256(entry.path());
        } else {
            throw std::runtime_error("Tipo de artefato nao suportado no manifesto: " +
                                     relToPrefix.string());
        }

        manifest.artifacts.push_back(std::move(record));
    }

    std::sort(manifest.artifacts.begin(), manifest.artifacts.end(),
              [](const ArtifactRecord& a, const ArtifactRecord& b) {
                  return a.relativePath < b.relativePath;
              });

    fs::create_directories(stagedManifestDir);

    std::ofstream out(stagedManifestFile, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        throw std::runtime_error("Falha abrindo manifesto no staging: " +
                                 stagedManifestFile.string());
    }
    out << toJson(manifest).dump(2) << '\n';
    out.flush();
    if (!out.good()) {
        throw std::runtime_error("Falha gravando JSON do manifesto no staging.");
    }
    out.close();

    fs::permissions(
        stagedManifestFile,
        fs::perms::owner_read | fs::perms::owner_write |
            fs::perms::group_read | fs::perms::others_read,
        fs::perm_options::replace);

    return stagedManifestFile;
}

void writePackageManifestAtomic(
    const fs::path& rootPath,
    const InstallManifest& manifest) {
    if (!isValidPackageName(manifest.packageName)) {
        throw std::runtime_error("Nome de pacote inválido ao gravar manifesto.");
    }

    const nlohmann::json serialized = toJson(manifest);
    (void)fromJson(serialized); // Valida todas as invariantes antes de persistir.

    const fs::path manifestsRel =
        getInstallPaths().MANIFESTS.relative_path();
    const int manifestsFd = openOrCreateDirNoFollow(rootPath, manifestsRel, true);
    if (manifestsFd < 0) {
        throw std::runtime_error(
            "Não foi possível abrir o diretório de manifestos: " +
            std::string(std::strerror(errno)));
    }

    try {
        writeFileAtomicInDir(
            manifestsFd,
            manifest.packageName + ".json",
            serialized.dump(2) + "\n",
            0644);
    } catch (...) {
        ::close(manifestsFd);
        throw;
    }

    ::close(manifestsFd);
}

std::optional<InstallManifest> loadPackageManifest(
    const fs::path& rootPath,
    const std::string& packageName) {
    if (!isValidPackageName(packageName)) {
        return std::nullopt;
    }

    const fs::path manifestPath =
        resolvePrefixInRoot(rootPath) / "manifests" / (packageName + ".json");

    std::error_code ec;
    if (fs::symlink_status(manifestPath, ec).type() != fs::file_type::regular || ec) {
        return std::nullopt;
    }

    std::ifstream in(manifestPath, std::ios::binary);
    if (!in.is_open()) {
        return std::nullopt;
    }

    try {
        nlohmann::json parsed;
        in >> parsed;
        InstallManifest manifest = fromJson(parsed);
        if (manifest.packageName != packageName) {
            return std::nullopt;
        }
        return manifest;
    } catch (...) {
        return std::nullopt;
    }
}

std::vector<InstallManifest> listInstalledManifests(const fs::path& rootPath) {
    std::vector<InstallManifest> result;
    const fs::path manifestsDir = resolvePrefixInRoot(rootPath) / "manifests";

    std::error_code ec;
    if (!fs::is_directory(manifestsDir, ec)) {
        return result;
    }

    for (const auto& entry : fs::directory_iterator(manifestsDir, ec)) {
        if (ec) {
            break;
        }

        const fs::path path = entry.path();
        const std::string filename = path.filename().string();
        if (filename.starts_with('.')) {
            continue;
        }

        const auto status = entry.symlink_status(ec);
        if (ec) {
            ec.clear();
            continue;
        }
        if (status.type() != fs::file_type::regular || path.extension() != ".json") {
            continue;
        }

        std::ifstream in(path, std::ios::binary);
        if (!in.is_open()) {
            continue;
        }
        try {
            nlohmann::json parsed;
            in >> parsed;
            InstallManifest manifest = fromJson(parsed);
            if (manifest.packageName == path.stem().string()) {
                result.push_back(std::move(manifest));
            }
        } catch (...) {
            continue;
        }
    }

    std::sort(result.begin(), result.end(),
              [](const InstallManifest& a, const InstallManifest& b) {
                  return a.packageName < b.packageName;
              });
    return result;
}

} // namespace Blatman::Install
