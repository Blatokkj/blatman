#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace Blatman::Install {

namespace fs = std::filesystem;

struct InstallOrigin {
  std::string url;
  std::string commit;
  std::string buildSystem;
};

struct ArtifactRecord {
  std::string relativePath; // Relativo ao PREFIX (~/.blatman), ex.: "bin/app"
  std::string sha256;
  std::uintmax_t sizeBytes = 0;
  bool isSymlink = false;
  std::string linkTarget;
};

struct InstallManifest {
  int schemaVersion = 1;
  std::string packageName;
  std::string installedAtUtc;
  InstallOrigin origin;
  std::vector<ArtifactRecord> artifacts;
};

// Extrai o nome do pacote a partir de uma URL HTTPS (ex.: https://github.com/user/repo.git -> repo).
std::string derivePackageNameFromUrl(const std::string& url);

// Obtém o commit HEAD de um clone Git local (ou string vazia se indisponível).
std::string resolveGitHeadCommit(const fs::path& sourceDir);

// Calcula SHA-256 em hexadecimal minúsculo de um arquivo regular sem seguir symlinks.
std::string computeFileSha256(const fs::path& filePath);

// Varre os arquivos já preparados dentro de stage / PREFIX.relative_path()
// e escreve o JSON do manifesto em stage / PREFIX.relative_path() / "manifests/<packageName>.json"
// para que publishTree publique binários e manifesto na mesma transação atômica.
fs::path stagePackageManifest(
    const fs::path& stagePath,
    const std::string& packageName,
    const InstallOrigin& origin);

// Lê e valida um manifesto já publicado (ex.: <root>/<PREFIX>/manifests/<packageName>.json).
std::optional<InstallManifest> loadPackageManifest(
    const fs::path& rootPath,
    const std::string& packageName);

// Lista todos os manifestos instalados sob <root>/<PREFIX>/manifests.
std::vector<InstallManifest> listInstalledManifests(const fs::path& rootPath);

// Verifica se os artefatos registrados no manifesto existem e batem com o SHA-256.
bool verifyManifestIntegrity(
    const fs::path& rootPath,
    const InstallManifest& manifest,
    std::vector<std::string>* errorsOut = nullptr);

} // namespace Blatman::Install
