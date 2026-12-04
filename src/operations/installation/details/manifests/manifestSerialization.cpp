#include "operations/installation/details/manifests/manifestInternal.hpp"

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Blatman::Install::detail {

nlohmann::json toJson(const InstallManifest& m) {
    nlohmann::json artifactsJson = nlohmann::json::array();
    for (const auto& art : m.artifacts) {
        nlohmann::json item = {
            {"relativePath", art.relativePath},
            {"sha256", art.sha256},
            {"sizeBytes", art.sizeBytes},
            {"isSymlink", art.isSymlink},
        };
        if (art.isSymlink) {
            item["linkTarget"] = art.linkTarget;
        }
        artifactsJson.push_back(std::move(item));
    }

    return nlohmann::json{
        {"schemaVersion", m.schemaVersion},
        {"packageName", m.packageName},
        {"installedAtUtc", m.installedAtUtc},
        {"origin",
         {
             {"url", m.origin.url},
             {"commit", m.origin.commit},
             {"buildSystem", m.origin.buildSystem},
         }},
        {"artifacts", std::move(artifactsJson)},
    };
}

InstallManifest fromJson(const nlohmann::json& j) {
    if (!j.is_object()) {
        throw std::runtime_error("Manifesto precisa ser um objeto JSON.");
    }

    InstallManifest m;
    m.schemaVersion = j.at("schemaVersion").get<int>();
    if (m.schemaVersion != 1) {
        throw std::runtime_error("Versao de manifesto nao suportada.");
    }

    m.packageName = j.at("packageName").get<std::string>();
    if (!isValidPackageName(m.packageName)) {
        throw std::runtime_error("Nome de pacote invalido no manifesto.");
    }

    m.installedAtUtc = j.at("installedAtUtc").get<std::string>();

    const auto& origin = j.at("origin");
    if (!origin.is_object()) {
        throw std::runtime_error("Origem invalida no manifesto.");
    }
    m.origin.url = origin.at("url").get<std::string>();
    m.origin.commit = origin.at("commit").get<std::string>();
    m.origin.buildSystem = origin.at("buildSystem").get<std::string>();

    const auto& artifacts = j.at("artifacts");
    if (!artifacts.is_array()) {
        throw std::runtime_error("Lista de artefatos invalida no manifesto.");
    }

    std::vector<std::string> seenPaths;
    for (const auto& item : artifacts) {
        if (!item.is_object()) {
            throw std::runtime_error("Registro de artefato invalido no manifesto.");
        }

        ArtifactRecord art;
        art.relativePath = item.at("relativePath").get<std::string>();
        if (!isSafeArtifactPath(art.relativePath)) {
            throw std::runtime_error("Caminho de artefato inseguro no manifesto: " +
                                     art.relativePath);
        }
        if (std::find(seenPaths.begin(), seenPaths.end(), art.relativePath) !=
            seenPaths.end()) {
            throw std::runtime_error("Caminho de artefato duplicado no manifesto: " +
                                     art.relativePath);
        }
        seenPaths.push_back(art.relativePath);

        art.isSymlink = item.at("isSymlink").get<bool>();
        art.sizeBytes = item.at("sizeBytes").get<std::uintmax_t>();
        art.sha256 = item.value("sha256", "");
        art.linkTarget = item.value("linkTarget", "");

        if (art.isSymlink) {
            if (art.linkTarget.empty() ||
                art.linkTarget.find('\0') != std::string::npos ||
                art.sizeBytes != 0 || !art.sha256.empty()) {
                throw std::runtime_error("Metadados de symlink invalidos no manifesto.");
            }
        } else if (!isValidSha256(art.sha256) || !art.linkTarget.empty()) {
            throw std::runtime_error("Hash ou alvo invalido no manifesto: " +
                                     art.relativePath);
        }

        m.artifacts.push_back(std::move(art));
    }

    return m;
}

} // namespace Blatman::Install::detail
