#include "operations/installation/installManifest.hpp"
#include "operations/installation/base/baseInstall.hpp"
#include "shell.hpp"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace Blatman::Install {

namespace {

bool isValidPackageName(const std::string& name) {
  if (name.empty() || name == "." || name == "..") {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](unsigned char ch) {
    return std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.';
  });
}

bool isSafeArtifactPath(const std::string& value) {
  if (value.empty() || value.find('\0') != std::string::npos) {
    return false;
  }

  const fs::path path(value);
  if (path.empty() || path.is_absolute() || path.has_root_name() ||
      path.has_root_directory() || path.filename().empty() ||
      path != path.lexically_normal()) {
    return false;
  }

  return std::none_of(path.begin(), path.end(), [](const fs::path& part) {
    return part.empty() || part == "." || part == "..";
  });
}

bool isValidSha256(const std::string& value) {
  return value.size() == 64 &&
         std::all_of(value.begin(), value.end(), [](unsigned char ch) {
           return std::isxdigit(ch) != 0;
         });
}

std::string currentIso8601Utc() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t tt = std::chrono::system_clock::to_time_t(now);
  std::tm utcTm{};
  ::gmtime_r(&tt, &utcTm);

  std::array<char, 32> buf{};
  if (std::strftime(buf.data(), buf.size(), "%Y-%m-%dT%H:%M:%SZ", &utcTm) == 0) {
    return "1970-01-01T00:00:00Z";
  }
  return std::string(buf.data());
}

fs::path resolvePrefixInRoot(const fs::path& rootPath) {
  const fs::path prefixRel = getInstallPaths().PREFIX.relative_path();
  return rootPath / prefixRel;
}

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

} // namespace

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

std::string computeFileSha256(const fs::path& filePath) {
  const int fd = ::open(filePath.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    throw std::runtime_error("Falha abrindo arquivo para SHA-256: " + filePath.string());
  }

  struct stat st{};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    ::close(fd);
    throw std::runtime_error("Caminho invalido para SHA-256: " + filePath.string());
  }

  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  if (!ctx) {
    ::close(fd);
    throw std::runtime_error("Falha alocando contexto EVP_MD_CTX.");
  }

  if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
    EVP_MD_CTX_free(ctx);
    ::close(fd);
    throw std::runtime_error("Falha inicializando SHA-256.");
  }

  std::array<unsigned char, 65536> buffer{};
  while (true) {
    const ssize_t bytesRead = ::read(fd, buffer.data(), buffer.size());
    if (bytesRead == 0) {
      break;
    }
    if (bytesRead < 0) {
      if (errno == EINTR) {
        continue;
      }
      EVP_MD_CTX_free(ctx);
      ::close(fd);
      throw std::runtime_error("Falha lendo arquivo para SHA-256: " + filePath.string());
    }
    if (EVP_DigestUpdate(ctx, buffer.data(), static_cast<std::size_t>(bytesRead)) != 1) {
      EVP_MD_CTX_free(ctx);
      ::close(fd);
      throw std::runtime_error("Falha atualizando digest SHA-256.");
    }
  }

  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int digestLen = 0;
  if (EVP_DigestFinal_ex(ctx, digest.data(), &digestLen) != 1) {
    EVP_MD_CTX_free(ctx);
    ::close(fd);
    throw std::runtime_error("Falha finalizando digest SHA-256.");
  }

  EVP_MD_CTX_free(ctx);
  ::close(fd);

  std::ostringstream hex;
  hex << std::hex << std::setfill('0');
  for (unsigned int i = 0; i < digestLen; ++i) {
    hex << std::setw(2) << static_cast<unsigned int>(digest[i]);
  }
  return hex.str();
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

bool verifyManifestIntegrity(
    const fs::path& rootPath,
    const InstallManifest& manifest,
    std::vector<std::string>* errorsOut) {
  const fs::path prefixRoot = resolvePrefixInRoot(rootPath);
  bool ok = true;

  if (errorsOut != nullptr) {
    errorsOut->clear();
  }

  auto recordError = [&](const std::string& msg) {
    ok = false;
    if (errorsOut != nullptr) {
      errorsOut->push_back(msg);
    }
  };

  if (!isValidPackageName(manifest.packageName)) {
    recordError("Nome de pacote invalido no manifesto.");
  }

  for (const auto& art : manifest.artifacts) {
    if (!isSafeArtifactPath(art.relativePath)) {
      recordError("Caminho de artefato inseguro: " + art.relativePath);
      continue;
    }

    const fs::path relative(art.relativePath);
    fs::path target = prefixRoot;
    fs::file_status status;
    bool pathError = false;

    for (auto part = relative.begin(); part != relative.end(); ++part) {
      target /= *part;
      std::error_code ec;
      status = fs::symlink_status(target, ec);
      if (ec || status.type() == fs::file_type::not_found) {
        recordError("Artefato ausente ou inacessivel: " + art.relativePath);
        pathError = true;
        break;
      }

      if (std::next(part) != relative.end() &&
          status.type() != fs::file_type::directory) {
        recordError("Diretorio pai invalido para artefato: " + art.relativePath);
        pathError = true;
        break;
      }
    }

    if (pathError) {
      continue;
    }

    if (art.isSymlink) {
      if (status.type() != fs::file_type::symlink) {
        recordError("Esperado symlink em: " + art.relativePath);
        continue;
      }
      std::error_code ec;
      const fs::path actualTarget = fs::read_symlink(target, ec);
      if (ec || actualTarget.generic_string() != art.linkTarget) {
        recordError("Alvo de symlink divergente em: " + art.relativePath);
      }
      continue;
    }

    if (status.type() != fs::file_type::regular) {
      recordError("Esperado arquivo regular em: " + art.relativePath);
      continue;
    }

    std::error_code ec;
    const auto actualSize = fs::file_size(target, ec);
    if (ec || actualSize != art.sizeBytes) {
      recordError("Tamanho divergente em: " + art.relativePath);
      continue;
    }

    try {
      const std::string actualHash = computeFileSha256(target);
      if (actualHash != art.sha256) {
        recordError("SHA-256 divergente em: " + art.relativePath);
      }
    } catch (const std::exception& ex) {
      recordError(ex.what());
    }
  }

  return ok;
}

} // namespace Blatman::Install
