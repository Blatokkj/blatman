#include "operations/installation/installManifest.hpp"

#include "operations/installation/details/manifests/manifestInternal.hpp"

#include <openssl/evp.h>

#include <array>
#include <cerrno>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <system_error>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Blatman::Install {

using detail::isSafeArtifactPath;
using detail::isValidPackageName;
using detail::resolvePrefixInRoot;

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
