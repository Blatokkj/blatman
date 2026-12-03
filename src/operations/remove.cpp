#include "operations/remove.hpp"
#include "operations/installation/base/baseInstall.hpp"
#include "operations/installation/installManifest.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

class Descriptor {
    int fd_;

public:
    explicit Descriptor(int fd) : fd_(fd) {
        if (fd_ < 0) {
            throw std::runtime_error(std::strerror(errno));
        }
    }

    ~Descriptor() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;

    int get() const noexcept {
        return fd_;
    }
};

struct PlannedArtifact {
    std::string relativePath;
    dev_t device = 0;
    ino_t inode = 0;
};

struct ParsedRemoveArgs {
    std::string packageName;
    bool force = false;
};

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

std::size_t pathDepth(const fs::path& p) {
    std::size_t count = 0;
    for (const auto& part : p) {
        if (!part.empty() && part != ".") {
            ++count;
        }
    }
    return count;
}

// Abre subdiretorios componente por componente sem seguir symlinks (O_NOFOLLOW).
int openDirectoryNoFollow(int baseFd, const fs::path& relativePath, int& outErrno) {
    outErrno = 0;
    int current = ::dup(baseFd);
    if (current < 0) {
        outErrno = errno;
        return -1;
    }

    for (const auto& part : relativePath) {
        if (part.empty() || part == ".") {
            continue;
        }
        if (part == "..") {
            ::close(current);
            outErrno = EINVAL;
            return -1;
        }

        const int next = ::openat(
            current,
            part.c_str(),
            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const int saved = errno;
        ::close(current);
        if (next < 0) {
            outErrno = saved;
            return -1;
        }
        current = next;
    }

    return current;
}

bool hasDirectoryWriteAccess(int dirFd) {
    return ::faccessat(dirFd, ".", W_OK | X_OK, AT_EACCESS) == 0;
}

bool isProtectedTopDir(const fs::path& relToPrefix) {
    const fs::path norm = relToPrefix.lexically_normal();
    if (norm.empty() || norm == ".") {
        return true;
    }
    const std::string top = norm.generic_string();
    return top == "bin" || top == "lib" || top == "include" ||
           top == "share" || top == "manifests";
}

ParsedRemoveArgs parseRemoveArguments(const std::string& raw) {
    std::istringstream stream(raw);
    std::vector<std::string> tokens;
    std::string token;
    while (stream >> token) {
        tokens.push_back(std::move(token));
    }

    ParsedRemoveArgs parsed;
    for (const auto& item : tokens) {
        if (item == "--force" || item == "-f") {
            if (parsed.force) {
                throw std::runtime_error("Opção --force duplicada.");
            }
            parsed.force = true;
            continue;
        }

        if (!item.empty() && item.front() == '-') {
            throw std::runtime_error("Opção inválida para remove: " + item);
        }

        if (!parsed.packageName.empty()) {
            throw std::runtime_error("Informe apenas um pacote por vez.");
        }

        parsed.packageName = item;
    }

    if (parsed.packageName.empty()) {
        throw std::runtime_error("Informe o nome do pacote a remover. Ex.: blatman remove <pacote>");
    }

    if (parsed.packageName.find('/') != std::string::npos ||
        parsed.packageName.find(':') != std::string::npos) {
        throw std::runtime_error(
            "Informe o nome do pacote instalado (ex.: repo), não a URL: " + parsed.packageName);
    }

    if (!isValidPackageName(parsed.packageName)) {
        throw std::runtime_error("Nome de pacote inválido: " + parsed.packageName);
    }

    return parsed;
}

fs::path resolveTargetRoot(const fs::path& rootPath) {
    if (rootPath.empty() || !rootPath.is_absolute()) {
        throw std::runtime_error("A raíz de destino precisa ser um caminho absoluto.");
    }

    std::error_code ec;
    const auto status = fs::symlink_status(rootPath, ec);
    if (ec || status.type() == fs::file_type::not_found) {
        throw std::runtime_error("Raíz de destino inexistente: " + rootPath.string());
    }

    const fs::path canonicalRoot = fs::canonical(rootPath, ec);
    if (ec || !fs::is_directory(canonicalRoot, ec)) {
        throw std::runtime_error("Raiz de destino inválida: " + rootPath.string());
    }

    return canonicalRoot;
}

std::set<std::string> collectSharedArtifactsFromOtherManifests(
    const fs::path& canonicalRoot,
    const std::string& targetPackage,
    bool force) {
    std::set<std::string> sharedPaths;
    const fs::path manifestsDir =
        canonicalRoot / Blatman::Install::getInstallPaths().MANIFESTS.relative_path();

    std::error_code ec;
    if (!fs::is_directory(manifestsDir, ec)) {
        return sharedPaths;
    }

    for (const auto& entry : fs::directory_iterator(manifestsDir, ec)) {
        if (ec) {
            throw std::runtime_error("Falha ao listar manifestos instalados.");
        }

        std::error_code entryEc;
        const auto status = entry.symlink_status(entryEc);
        if (entryEc) {
            if (!force) {
                throw std::runtime_error("Falha inspecionando manifesto: " + entry.path().string());
            }
            continue;
        }

        const fs::path filePath = entry.path();
        if (filePath.extension() != ".json") {
            continue;
        }

        const std::string stem = filePath.stem().string();
        if (stem == targetPackage) {
            continue;
        }

        if (status.type() != fs::file_type::regular || !isValidPackageName(stem)) {
            if (!force) {
                throw std::runtime_error(
                    "Manifesto externo suspeito ou inválido impede verificar conflitos: " +
                    filePath.filename().string());
            }
            continue;
        }

        const auto otherManifest = Blatman::Install::loadPackageManifest(canonicalRoot, stem);
        if (!otherManifest) {
            if (!force) {
                throw std::runtime_error(
                    "Manifesto externo corrompido impede verificar artefatos compartilhados: " +
                    filePath.filename().string());
            }
            continue;
        }

        for (const auto& art : otherManifest->artifacts) {
            sharedPaths.insert(art.relativePath);
        }
    }

    return sharedPaths;
}

void pruneEmptyDirectories(int prefixFd, const std::set<fs::path>& candidateDirs) {
    std::vector<fs::path> sorted(candidateDirs.begin(), candidateDirs.end());
    std::sort(sorted.begin(), sorted.end(), [](const fs::path& a, const fs::path& b) {
        const std::size_t da = pathDepth(a);
        const std::size_t db = pathDepth(b);
        if (da != db) {
            return da > db;
        }
        return a.generic_string() > b.generic_string();
    });

    for (const auto& relDir : sorted) {
        const fs::path norm = relDir.lexically_normal();
        if (isProtectedTopDir(norm)) {
            continue;
        }

        int openErr = 0;
        const int rawParent = openDirectoryNoFollow(prefixFd, norm.parent_path(), openErr);
        if (rawParent < 0) {
            continue;
        }
        Descriptor parentFd(rawParent);

        const std::string dirName = norm.filename().string();
        if (dirName.empty() || dirName == "." || dirName == "..") {
            continue;
        }

        struct stat st {};
        if (::fstatat(parentFd.get(), dirName.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
            continue;
        }

        // Nunca remove symlinks durante a poda de diretorios.
        if (!S_ISDIR(st.st_mode)) {
            continue;
        }

        // O kernel so remove se estiver realmente vazio (caso contrario retorna ENOTEMPTY).
        if (::unlinkat(parentFd.get(), dirName.c_str(), AT_REMOVEDIR) != 0) {
            if (errno != ENOTEMPTY && errno != EEXIST && errno != ENOENT) {
                std::cerr << "Aviso: não foi possivel podar diretório vazio '"
                          << norm.generic_string() << "': " << std::strerror(errno) << '\n';
            }
        }
    }
}

} // namespace

bool removePackageAtRoot(
    const std::string& packageName,
    const fs::path& rootPath,
    bool force) {
    try {
        if (::geteuid() == 0) {
            std::cerr << "Execute sem sudo: a remoção ocorre no diretório do usuário.\n";
            return false;
        }

        if (!isValidPackageName(packageName)) {
            std::cerr << "Nome de pacote invalido: " << packageName << '\n';
            return false;
        }

        const fs::path canonicalRoot = resolveTargetRoot(rootPath);

        // 1. Adquire trava exclusiva no MESMO rootPath usado por publishTree().
        Descriptor rootFd(::open(
            canonicalRoot.c_str(),
            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (::flock(rootFd.get(), LOCK_EX | LOCK_NB) != 0) {
            throw std::runtime_error(
                "Outra operação de instalação ou remoção esta em andamento neste destino.");
        }

        // 2. Abre PREFIX (~/.blatman) e manifests/ sem seguir symlinks.
        const fs::path prefixRel =
            Blatman::Install::getInstallPaths().PREFIX.relative_path();

        int openErr = 0;
        const int rawPrefixFd = openDirectoryNoFollow(rootFd.get(), prefixRel, openErr);
        if (rawPrefixFd < 0) {
            if (openErr == ENOENT) {
                throw std::runtime_error("Diretório de instalação do Blatman não encontrado.");
            }
            throw std::runtime_error(
                "Prefixo de instalacao inválido ou contém link simbólico (" +
                std::string(std::strerror(openErr)) + ").");
        }
        Descriptor prefixFd(rawPrefixFd);

        const int rawManifestsFd = openDirectoryNoFollow(prefixFd.get(), "manifests", openErr);
        if (rawManifestsFd < 0) {
            if (openErr == ENOENT) {
                throw std::runtime_error("Pacote '" + packageName + "' não está instalado.");
            }
            throw std::runtime_error(
                "Diretório de manifestos inválido ou contém link simbólico (" +
                std::string(std::strerror(openErr)) + ").");
        }
        Descriptor manifestsFd(rawManifestsFd);

        // 3. Carrega e valida o schema do manifesto do pacote alvo.
        const std::string manifestFileName = packageName + ".json";
        struct stat manifestStat {};
        if (::fstatat(manifestsFd.get(), manifestFileName.c_str(), &manifestStat, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) {
                throw std::runtime_error("Pacote '" + packageName + "' não está instalado.");
            }
            throw std::runtime_error("Falha acessando manifesto do pacote '" + packageName + "'.");
        }
        if (!S_ISREG(manifestStat.st_mode)) {
            throw std::runtime_error(
                "Manifesto de '" + packageName + "' não é um arquivo regular (possível symlink).");
        }
        if (!hasDirectoryWriteAccess(manifestsFd.get())) {
            throw std::runtime_error("Sem permissão de escrita no diretório de manifestos.");
        }

        const auto manifest = Blatman::Install::loadPackageManifest(canonicalRoot, packageName);
        if (!manifest) {
            throw std::runtime_error(
                "Manifesto do pacote '" + packageName + "' está corrompido ou fora do padrão.");
        }

        // 4. Verifica integridade SHA-256 / linkTarget antes de mutar qualquer arquivo.
        std::vector<std::string> integrityErrors;
        if (!Blatman::Install::verifyManifestIntegrity(canonicalRoot, *manifest, &integrityErrors)) {
            std::cerr << "Falha na verificação de integridade de '" << packageName << "':\n";
            for (const auto& err : integrityErrors) {
                std::cerr << "  - " << err << '\n';
            }
            if (!force) {
                std::cerr << "Remoção abortada para evitar perda de arquivos modificados ou corrompidos. "
                          << "Use --force para forcar a remoção.\n";
                return false;
            }
            std::cerr << "Aviso: prosseguindo com --force mantendo travas de segurança de caminho.\n";
        }

        // 5. Identifica artefatos tambem declarados por outros pacotes instalados.
        const std::set<std::string> sharedByOthers =
            collectSharedArtifactsFromOtherManifests(canonicalRoot, packageName, force);

        // 6. Pre-flight completo de todos os artefatos planejados antes de desvincular qualquer item.
        std::vector<PlannedArtifact> plan;
        plan.reserve(manifest->artifacts.size());
        std::vector<std::string> preservedShared;
        std::size_t missingIgnored = 0;

        for (const auto& art : manifest->artifacts) {
            if (!isSafeArtifactPath(art.relativePath)) {
                throw std::runtime_error("Caminho inseguro no manifesto: " + art.relativePath);
            }

            if (sharedByOthers.contains(art.relativePath)) {
                preservedShared.push_back(art.relativePath);
                continue;
            }

            const fs::path rel(art.relativePath);
            const int rawParentFd =
                openDirectoryNoFollow(prefixFd.get(), rel.parent_path(), openErr);
            if (rawParentFd < 0) {
                if (force && openErr == ENOENT) {
                    ++missingIgnored;
                    continue;
                }
                throw std::runtime_error(
                    "Diretório pai inválido ou contém symlink para '" + art.relativePath +
                    "': " + std::strerror(openErr));
            }
            Descriptor parentFd(rawParentFd);

            if (!hasDirectoryWriteAccess(parentFd.get())) {
                throw std::runtime_error(
                    "Sem permissão de escrita no diretório pai de: " + art.relativePath);
            }

            const std::string leafName = rel.filename().string();
            struct stat st {};
            if (::fstatat(parentFd.get(), leafName.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
                if (force && errno == ENOENT) {
                    ++missingIgnored;
                    continue;
                }
                throw std::runtime_error(
                    "Artefato ausente ou inacessível: " + art.relativePath);
            }

            // Nunca permite unlink de diretorios ou arquivos especiais (FIFO, socket, device).
            if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) {
                throw std::runtime_error(
                    "Entrada não suportada para remoção (não e arquivo regular nem symlink): " +
                    art.relativePath);
            }

            if (!force) {
                const bool expectedType = art.isSymlink ? S_ISLNK(st.st_mode) : S_ISREG(st.st_mode);
                if (!expectedType) {
                    throw std::runtime_error(
                        "Tipo de arquivo divergente do manifesto em: " + art.relativePath);
                }
            }

            plan.push_back(PlannedArtifact{art.relativePath, st.st_dev, st.st_ino});
        }

        // Ordena do mais profundo para o mais raso.
        std::sort(plan.begin(), plan.end(), [](const PlannedArtifact& a, const PlannedArtifact& b) {
            const std::size_t da = pathDepth(a.relativePath);
            const std::size_t db = pathDepth(b.relativePath);
            if (da != db) {
                return da > db;
            }
            return a.relativePath > b.relativePath;
        });

        // 7. Fase destrutiva (crash-safe): remove o manifesto PRIMEIRO.
        struct stat currentManifestStat {};
        if (::fstatat(manifestsFd.get(), manifestFileName.c_str(), &currentManifestStat, AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISREG(currentManifestStat.st_mode) ||
            currentManifestStat.st_dev != manifestStat.st_dev ||
            currentManifestStat.st_ino != manifestStat.st_ino) {
            throw std::runtime_error("Manifesto mudou durante a preparação da remoção.");
        }

        if (::unlinkat(manifestsFd.get(), manifestFileName.c_str(), 0) != 0) {
            throw std::runtime_error(
                "Falha ao remover manifesto de '" + packageName + "': " + std::strerror(errno));
        }

        // 8. Remove cada artefato validado conferindo o inode exato antes do unlinkat.
        std::set<fs::path> candidateDirs;
        std::size_t removedCount = 0;

        for (const auto& item : plan) {
            const fs::path rel(item.relativePath);
            const int rawParentFd =
                openDirectoryNoFollow(prefixFd.get(), rel.parent_path(), openErr);
            if (rawParentFd < 0) {
                std::cerr << "Aviso: diretório pai inacessível ao remover '"
                          << item.relativePath << "': " << std::strerror(openErr) << '\n';
                continue;
            }
            Descriptor parentFd(rawParentFd);

            const std::string leafName = rel.filename().string();
            struct stat nowStat {};
            if (::fstatat(parentFd.get(), leafName.c_str(), &nowStat, AT_SYMLINK_NOFOLLOW) != 0) {
                std::cerr << "Aviso: artefato desapareceu antes da remoção: "
                          << item.relativePath << '\n';
                continue;
            }

            if ((!S_ISREG(nowStat.st_mode) && !S_ISLNK(nowStat.st_mode)) ||
                nowStat.st_dev != item.device ||
                nowStat.st_ino != item.inode) {
                std::cerr << "Aviso: inode alterado durante remoção; preservando: "
                          << item.relativePath << '\n';
                continue;
            }

            if (::unlinkat(parentFd.get(), leafName.c_str(), 0) != 0) {
                std::cerr << "Aviso: falha ao remover '" << item.relativePath
                          << "': " << std::strerror(errno) << '\n';
                continue;
            }

            ++removedCount;

            for (fs::path dir = rel.parent_path();
                 !dir.empty() && dir != "." && !isProtectedTopDir(dir);
                 dir = dir.parent_path()) {
                candidateDirs.insert(dir);
            }
        }

        // 9. Poda subdiretorios vazios criados pelo pacote (sem tocar em bin/lib/include/share/manifests).
        pruneEmptyDirectories(prefixFd.get(), candidateDirs);

        for (const auto& shared : preservedShared) {
            std::cout << "Preservado (compartilhado com outro pacote): " << shared << '\n';
        }

        std::cout << "Pacote '" << packageName << "' removido (" << removedCount
                  << " artefato(s) removido(s)";
        if (!preservedShared.empty()) {
            std::cout << ", " << preservedShared.size() << " compartilhado(s) preservado(s)";
        }
        if (missingIgnored > 0) {
            std::cout << ", " << missingIgnored << " ja ausente(s)";
        }
        std::cout << ").\n";

        return true;
    } catch (const std::exception& error) {
        std::cerr << "Remoção interrompida: " << error.what() << '\n';
        return false;
    }
}

bool removeCommand(const std::string& argument) {
    try {
        const ParsedRemoveArgs parsed = parseRemoveArguments(argument);

        fs::path targetRoot = "/";
        if (const char* destination = std::getenv("BLATMAN_DESTDIR"); destination && *destination) {
            targetRoot = fs::path(destination);
        }

        return removePackageAtRoot(parsed.packageName, targetRoot, parsed.force);
    } catch (const std::exception& error) {
        std::cerr << "Erro: " << error.what() << '\n';
        return false;
    }
}
