#include "operations/installation/installManifest.hpp"

#include "operations/installation/base/baseInstall.hpp"
#include "operations/installation/details/manifests/manifestInternal.hpp"

#include <nlohmann/json.hpp>

#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace Blatman::Install {

using detail::currentIso8601Utc;
using detail::isSafeArtifactPath;
using detail::isValidPackageName;
using detail::isValidSha256;
using detail::openOrCreateDirNoFollow;
using detail::resolvePrefixInRoot;
using detail::writeFileAtomicInDir;

void writePackageJournal(
    const fs::path& rootPath,
    std::string_view operation,
    const std::string& packageName,
    const std::vector<std::string>& plannedRelativePaths,
    const std::string& expectedManifestSha256) {
    if (!isValidPackageName(packageName)) {
        throw std::runtime_error("Nome de pacote inválido para journal: " + packageName);
    }
    if (operation != "install") {
        throw std::runtime_error("Operação inválida para journal: " + std::string(operation));
    }
    if (!isValidSha256(expectedManifestSha256)) {
        throw std::runtime_error("Hash do manifesto esperado é inválido para journal.");
    }

    nlohmann::json pathsJson = nlohmann::json::array();
    std::set<std::string> uniquePaths;
    for (const auto& rel : plannedRelativePaths) {
        if (!isSafeArtifactPath(rel) || !uniquePaths.insert(rel).second) {
            throw std::runtime_error("Caminho inseguro ou duplicado no journal: " + rel);
        }
        pathsJson.push_back(rel);
    }

    const nlohmann::json journal = {
        {"journalVersion", 2},
        {"operation", std::string(operation)},
        {"packageName", packageName},
        {"createdAtUtc", currentIso8601Utc()},
        {"expectedManifestSha256", expectedManifestSha256},
        {"plannedPaths", std::move(pathsJson)},
    };

    const fs::path manifestsRel =
        getInstallPaths().MANIFESTS.relative_path();
    const int manifestsFd = openOrCreateDirNoFollow(rootPath, manifestsRel, true);
    if (manifestsFd < 0) {
        throw std::runtime_error(
            "Não foi possível abrir o diretório de manifestos para journal: " +
            std::string(std::strerror(errno)));
    }

    try {
        writeFileAtomicInDir(
            manifestsFd,
            ".journal-" + packageName + ".json",
            journal.dump(2) + "\n",
            0600);
    } catch (...) {
        ::close(manifestsFd);
        throw;
    }

    ::close(manifestsFd);
}

void removePackageJournal(
    const fs::path& rootPath,
    const std::string& packageName) noexcept {
    if (!isValidPackageName(packageName)) {
        return;
    }

    const fs::path manifestsRel =
        getInstallPaths().MANIFESTS.relative_path();
    const int manifestsFd = openOrCreateDirNoFollow(rootPath, manifestsRel, false);
    if (manifestsFd < 0) {
        return;
    }

    const std::string journalName = ".journal-" + packageName + ".json";
    (void)::unlinkat(manifestsFd, journalName.c_str(), 0);
    (void)::fsync(manifestsFd);
    ::close(manifestsFd);
}

void recoverInterruptedJournals(const fs::path& rootPath) {
    const fs::path manifestsDir = resolvePrefixInRoot(rootPath) / "manifests";
    std::error_code ec;
    const auto manifestsStatus = fs::symlink_status(manifestsDir, ec);
    if (ec == std::errc::no_such_file_or_directory ||
        manifestsStatus.type() == fs::file_type::not_found) {
        return;
    }
    if (ec || manifestsStatus.type() != fs::file_type::directory) {
        throw std::runtime_error(
            "Diretório de manifestos inválido durante a recuperação de journals.");
    }

    std::vector<fs::path> journalFiles;
    for (const auto& entry : fs::directory_iterator(manifestsDir)) {
        const auto status = entry.symlink_status();
        const std::string name = entry.path().filename().string();
        if (name.starts_with(".journal-") && name.ends_with(".json")) {
            if (status.type() != fs::file_type::regular) {
                throw std::runtime_error(
                    "Journal não é um arquivo regular; preservado para inspeção: " +
                    entry.path().string());
            }
            journalFiles.push_back(entry.path());
        }
    }

    for (const auto& journalPath : journalFiles) {
        std::string packageName;
        std::string expectedManifestSha256;
        std::vector<std::string> plannedPaths;

        try {
            std::ifstream in(journalPath, std::ios::binary);
            if (!in.is_open()) {
                throw std::runtime_error("não foi possível abrir o arquivo");
            }

            nlohmann::json parsed;
            in >> parsed;
            if (!parsed.is_object() || parsed.value("journalVersion", 0) != 2) {
                throw std::runtime_error("versão ou estrutura do journal inválida");
            }

            expectedManifestSha256 =
                parsed.at("expectedManifestSha256").get<std::string>();
            if (!isValidSha256(expectedManifestSha256)) {
                throw std::runtime_error("hash esperado do manifesto é inválido");
            }

            const std::string operation = parsed.at("operation").get<std::string>();
            if (operation != "install") {
                throw std::runtime_error("operação desconhecida no journal");
            }

            packageName = parsed.at("packageName").get<std::string>();
            if (!isValidPackageName(packageName) ||
                journalPath.filename() != ".journal-" + packageName + ".json") {
                throw std::runtime_error("nome de pacote não corresponde ao arquivo journal");
            }

            const auto& paths = parsed.at("plannedPaths");
            if (!paths.is_array()) {
                throw std::runtime_error("plannedPaths não é uma lista");
            }

            std::set<std::string> uniquePaths;
            for (const auto& item : paths) {
                const std::string rel = item.get<std::string>();
                if (!isSafeArtifactPath(rel) || !uniquePaths.insert(rel).second) {
                    throw std::runtime_error("caminho inseguro ou duplicado: " + rel);
                }
                plannedPaths.push_back(rel);
            }
        } catch (const std::exception& error) {
            throw std::runtime_error(
                "Journal pendente inválido em '" + journalPath.string() + "': " +
                error.what() + ". O arquivo foi preservado; nenhuma remoção automática foi feita.");
        }

        // Um manifesto íntegro prova que a publicação terminou. Nesse caso, o journal
        // é apenas resíduo da interrupção ocorrida antes de sua remoção.
        const auto existingManifest = loadPackageManifest(rootPath, packageName);
        bool finalPublicationMatches = false;
        if (existingManifest &&
            verifyManifestIntegrity(rootPath, *existingManifest, nullptr)) {
            try {
                const fs::path manifestPath = manifestsDir / (packageName + ".json");
                finalPublicationMatches =
                    computeFileSha256(manifestPath) == expectedManifestSha256;
            } catch (...) {
                finalPublicationMatches = false;
            }
        }
        if (finalPublicationMatches) {
            removePackageJournal(rootPath, packageName);
            continue;
        }

        // plannedPaths registra intenção, não propriedade. Sem identidade persistida
        // (device/inode) de cada artefato efetivamente criado, apagar esses caminhos
        // poderia destruir arquivos preexistentes ou criados por terceiros após a queda.
        // Portanto, a recuperação falha de forma conservadora e mantém o journal para
        // inspeção manual, em vez de tentar um rollback destrutivo baseado em suposição.
        throw std::runtime_error(
            "Foi encontrada uma publicação interrompida do pacote '" + packageName +
            "' (" + std::to_string(plannedPaths.size()) +
            " caminho(s) planejado(s)). O manifesto final não está íntegro. "
            "Nenhum arquivo foi removido automaticamente para evitar apagar dados que "
            "não pertencem à operação. Journal preservado em: " + journalPath.string());
    }
}

} // namespace Blatman::Install
