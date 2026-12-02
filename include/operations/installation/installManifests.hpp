#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace Blatman::Install {
  namespace fs = std::filesystem;

struct InstallEntry {
    std::string path;  // Caminho relativo ao PREFIX
    std::string type;  // "regular" ou "symlink"
    std::string linkTarget;  // Preenchido apenas se type == "symlink"
    std:: string mode;  // Permissões octais
    std::uintmax_t size = 0;  // Tamanho em bytes (0 para symlinks)
  };

  struct InstallOrigin {
    std::string url;
    fs::path cachePath;
    std::string commitHas;
    std::string buildSystem;
    bool direct = true;
  };

  struct InstallManifest {
    int schemaVersion = 1;
    std::string id;
    std::string name;
    std::string installeedAt;
    fs::path prefix;
    fs::path destinationRoot;
    InstallOrigin origin;
    std::vector<std::string> directories;
    std::vector<InstalledEntry> entries;
  };

  std::string deriveManifestId(const std::string& repoUrl);
  std::string derivePackageName(const std::string& repoUrl);
  std::string resolveGitHeadCommit(const fs::path& repoPath);

  InstallManifest buildInstallManifest(
      const fs::path& stage,
      const fs::path& destinationRoot,
      const InstallOrigin& origin
      );

  bool writeManifestToStage(
      const fs::path& stage,
      const InstallManifest& manifest
      );

  std::optional<InstallManifest> readInstallManifest(const fs::path& manifestPath);
  std::vector<InstallManifest> listInstalledManifests(const fs::path& destinationRoot = "/");
}
