#include "operations/builder/projectWorkflow.hpp"

#include "operations/builder/build.hpp"
#include "operations/builder/builderDetector.hpp"
#include "operations/builder/javaSupport.hpp"
#include "operations/installation/base/baseInstall.hpp"
#include "operations/installation/dependencies.hpp"
#include "operations/installation/install.hpp"
#include "operations/installation/installManifest.hpp"
#include "operations/installation/installTransaction.hpp"
#include "operations/installation/nativeInstall.hpp"
#include "operations/installation/requirementsParser.hpp"
#include "operations/installation/temporaryDirectory.hpp"
#include "pathSetup.hpp"
#include "shell.hpp"

#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
class ScopedBuildEnvironment
{
    struct SavedVariable
    {
        std::string name;
        std::optional<std::string> value;
    };

    std::vector<SavedVariable> saved_;

    static bool containsEntry(
        const std::string& value,
        const std::string& entry)
    {
        std::size_t begin = 0;

        while (true)
        {
            const auto end = value.find(':', begin);

            const auto current = value.substr(
                begin,
                end == std::string::npos
                    ? std::string::npos
                    : end - begin
            );

            if (current == entry)
                return true;

            if (end == std::string::npos)
                return false;

            begin = end + 1;
        }
    }

    void prepend(
        const std::string& variable,
        const std::vector<fs::path>& directories)
    {
        const char* current = std::getenv(variable.c_str());

        saved_.push_back({
            variable,
            current
                ? std::optional<std::string>(current)
                : std::nullopt
        });

        bool hasValue = current != nullptr;
        std::string value = hasValue ? current : "";

        for (auto it = directories.rbegin();
             it != directories.rend(); ++it)
        {
            if (it->empty() || !it->is_absolute())
                throw std::runtime_error(
                    "Diretório inválido para " + variable + "."
                );

            const auto entry = it->lexically_normal().string();

            // Variáveis de caminhos usam ':' como separador.
            if (entry.find(':') != std::string::npos)
                throw std::runtime_error(
                    "Caminho não representável em " + variable + ": " +
                    entry
                );

            if (containsEntry(value, entry))
                continue;

            if (hasValue)
                value = entry + ":" + value;
            else
            {
                value = entry;
                hasValue = true;
            }
        }

        if (::setenv(variable.c_str(), value.c_str(), 1) != 0)
            throw std::runtime_error(
                "Não foi possível configurar " + variable + "."
            );
    }

    void restore() noexcept
    {
        for (auto it = saved_.rbegin(); it != saved_.rend(); ++it)
        {
            if (it->value)
                ::setenv(
                    it->name.c_str(),
                    it->value->c_str(),
                    1
                );
            else
                ::unsetenv(it->name.c_str());
        }

        saved_.clear();
    }

public:
    ScopedBuildEnvironment()
    {
        try
        {
            const auto& paths =
                Blatman::Install::getInstallPaths();

            prepend("PATH", {
                paths.BIN
            });

            prepend("PKG_CONFIG_PATH", {
                paths.LIB / "pkgconfig",
                paths.SHARE / "pkgconfig"
            });

            prepend("CMAKE_PREFIX_PATH", {
                paths.PREFIX
            });
        }
        catch (...)
        {
            restore();
            throw;
        }
    }

    ~ScopedBuildEnvironment()
    {
        restore();
    }

    ScopedBuildEnvironment(const ScopedBuildEnvironment&) = delete;
    ScopedBuildEnvironment& operator=(const ScopedBuildEnvironment&) = delete;
};

std::vector<std::string> toolsFor(BuildSystem system, const fs::path &source)
{
    switch (system)
    {
        case BuildSystem::CMake:
            return {"cmake"};
        case BuildSystem::Make:
            return {"make"};
        case BuildSystem::Meson:
            return {"meson", "ninja"};
        case BuildSystem::Cargo:
            return {"cargo", "rustc"};
        case BuildSystem::Npm:
            return {"npm", "node"};
        case BuildSystem::Maven:
            return {fs::is_regular_file(source / "mvnw") ? "sh" : "mvn"};
        case BuildSystem::Gradle:
            return {fs::is_regular_file(source / "gradlew") ? "sh" : "gradle"};
        case BuildSystem::Autotools:
            return fs::is_regular_file(source / "configure")
                ? std::vector<std::string>{"make"}
                : std::vector<std::string>{"autoreconf", "make"};
        case BuildSystem::Go:
            return {"go"};
        case BuildSystem::MozillaMach:
            return {"python3"};
        case BuildSystem::Unknown:
            return {};
    }
    return {};
}

BuildResult checkedBuild(
    const Build& builder,
    const fs::path& source,
    BuildSystem system,
    const fs::path& output)
{
    try
    {
        ScopedBuildEnvironment environment;

        for (const auto& tool : toolsFor(system, source))
        {
            if (!runShell(
                    "command -v " + quoteShell(tool) +
                    " >/dev/null 2>&1",
                    false
                ).success)
            {
                std::cerr
                    << "Ferramenta necessária não encontrada: "
                    << tool << '\n';

                return {
                    false,
                    "blatman:missing-tool:" + tool,
                    {}
                };
            }
        }

        return builder.run(source, system, output);
    }
    catch (const std::exception& error)
    {
        const std::string message =
            "Falha ao preparar ambiente de build: " +
            std::string(error.what());

        std::cerr << message << '\n';

        return {
            false,
            "blatman:build-environment:" + message,
            {}
        };
    }
}

std::string localPackageName(const fs::path& source)
{
    std::string name = source.filename().string();
    for (char& character : name)
    {
        const auto value = static_cast<unsigned char>(character);
        if (!std::isalnum(value) && character != '-' &&
            character != '_' && character != '.')
            character = '-';
    }

    if (name.empty() || name == "." || name == "..")
        throw std::runtime_error("Não foi possível derivar um nome de pacote do diretório.");

    return name;
}

// Reaproveita a preparação e publicação já existentes para qualquer build concluído.
// O workspace e a trava de destino são fornecidos pelo chamador para manter exclusão mútua.
bool stageAndPublishLocked(
    const fs::path& source,
    BuildSystem system,
    const BuildResult& result,
    const fs::path& workspace,
    const Blatman::Operations::DestinationLock& destinationLock,
    const std::string& packageName,
    const std::string& identity)
{
    const auto stage = workspace / "stage";
    fs::create_directory(stage);

    bool prepared = false;
    {
        ScopedBuildEnvironment environment;

        switch (system)
        {
            case BuildSystem::CMake:
                prepared = prepareCMake(source / "build", stage);
                break;
            case BuildSystem::Meson:
                prepared = prepareMeson(source / "build", stage);
                break;
            case BuildSystem::Make:
            case BuildSystem::Autotools:
                prepared = prepareMake(source, stage);
                break;
            case BuildSystem::Npm:
                prepared = prepareNpm(source, stage);
                break;
            case BuildSystem::Cargo:
            case BuildSystem::Go:
                prepared = prepareExecutables(result.executables, stage);
                break;
            case BuildSystem::Maven:
            case BuildSystem::Gradle:
                prepared = prepareJava(source, system, stage);
                break;
            case BuildSystem::MozillaMach:
                prepared = prepareMozillaMach(source, stage);
                break;
            case BuildSystem::Unknown:
                return false;
        }
    }

    if (!prepared)
        return false;

    const Blatman::Install::InstallOrigin origin{
        identity,
        Blatman::Install::resolveGitHeadCommit(source),
        buildSystemName(system)};

    if (!publishPackageWithManifestLocked(stage, destinationLock, packageName, origin))
        return false;

    const fs::path& canonicalRoot = destinationLock.canonicalRoot();
    if (canonicalRoot == "/" &&
        !Blatman::Install::setupPath())
    {
        std::cerr
            << "Aviso: não foi possivel configurar o PATH automaticamente. "
            << "Adicione ~/.blatman/bin ao PATH manualmente.\n";
    }

    std::cout << "Instalação concluida em "
              << Blatman::Operations::resolveTargetPrefix(canonicalRoot).string()
              << "!\n";

    return true;
}

} // namespace

bool buildProject(const std::string &argument, const Build &builder)
{
    if (argument.empty() || !fs::is_directory(argument))
    {
        std::cerr << "Informe um diretorio existente.\n";
        return false;
    }

    const auto source = fs::canonical(argument);
    const auto system = BuildDetector{}.detect(source);
    if (system == BuildSystem::Unknown)
        return false;

    const auto result = checkedBuild(builder, source, system, {});
    if (!result.success)
        return false;

    std::cout << "Build concluido com sucesso!\n";
    std::cout << "Quer fazer a instalação? [s/N] " << std::flush;

    std::string answer;
    if (!std::getline(std::cin, answer) ||
        (answer != "s" && answer != "S" &&
         answer != "sim" && answer != "Sim" && answer != "SIM"))
        return true;

    try
    {
        const std::string packageName = localPackageName(source);
        const std::string identity = "local:" + source.string();
        const fs::path targetRoot = Blatman::Operations::resolveDestinationRootFromEnv(true);
        const Blatman::Operations::DestinationLock destinationLock(targetRoot);

        TemporaryDirectory workspace;
        return stageAndPublishLocked(
            source,
            system,
            result,
            workspace.path(),
            destinationLock,
            packageName,
            identity);
    }
    catch (const std::exception& error)
    {
        std::cerr << "Erro durante instalação: " << error.what() << '\n';
        return false;
    }
}

bool installProjectLocked(
    const std::string &argument,
    const Install &installer,
    const Blatman::Operations::DestinationLock &destinationLock,
    const Blatman::Operations::CacheLock *existingCacheLock)
{
    if (argument.empty())
    {
        std::cerr << "Informe a URL HTTPS do repositorio.\n";
        return false;
    }
    const std::string identity = Blatman::Operations::normalizeRepoIdentity(argument);
    static thread_local std::set<std::string> active;
    if (active.size() >= 16 || !active.insert(identity).second)
    {
        std::cerr << "Ciclo ou limite de profundidade nas dependencias por URL.\n";
        return false;
    }
    struct Guard
    {
        std::set<std::string> &set;
        std::string url;
        ~Guard()
        {
            set.erase(url);
        }
    } guard{active, identity};
    try
    {
        const fs::path cacheRoot =
            Blatman::Install::getInstallPaths().homePath / ".blatman-cache";
        fs::create_directories(cacheRoot);

        std::optional<Blatman::Operations::CacheLock> ownedCacheLock;
        if (existingCacheLock == nullptr)
        {
            ownedCacheLock.emplace(
                Blatman::Operations::acquireCacheLock(cacheRoot, identity));
        }

        std::cout << "Clonando: " << argument << '\n';
        const auto cloned = installer.clone(argument, cacheRoot);
        if (!cloned)
            return false;

        // O clone persistente serve apenas como cache de fontes. O build acontece
        // em um worktree temporário para não deixar binários/artefatos no cache.
        const auto cachedSource = fs::canonical(*cloned);
        const auto system = BuildDetector{}.detect(cachedSource, active.size() == 1);
        if (system == BuildSystem::Unknown)
            return false;
        std::cout << "Sistema detectado: " << buildSystemName(system) << '\n';

        TemporaryDirectory workspace;
        const fs::path source = workspace.path() / "source";
        const auto worktree = runShell(
            "git -C " + quoteShell(cachedSource.string()) +
                " worktree add --detach " + quoteShell(source.string()) + " HEAD",
            false);
        if (!worktree.success)
        {
            std::cerr << "Não foi possível preparar uma cópia temporária do repositório.\n";
            return false;
        }

        struct WorktreeCleanup
        {
            fs::path repository;
            fs::path path;
            ~WorktreeCleanup()
            {
                runShell(
                    "git -C " + quoteShell(repository.string()) +
                        " worktree remove --force " + quoteShell(path.string()),
                    false);
            }
        } cleanup{cachedSource, source};

        if (fs::is_regular_file(cachedSource / ".gitmodules") &&
            !runShell(
                "git -C " + quoteShell(source.string()) +
                    " submodule update --init --recursive",
                false).success)
        {
            std::cerr << "Não foi possível preparar os submódulos do repositório.\n";
            return false;
        }

        Build builder;
        BuildResult result{false, {}, {}};
        std::set<std::vector<std::string>> attempted;
        const fs::path distributionDir = workspace.path() / "artifacts";
        for (unsigned count = 0;; ++count)
        {
            result = checkedBuild(builder, source, system, distributionDir);
            if (result.success)
                break;
            const auto missing = findMissingRequirements(result.output);
            if (missing.empty())
            {
                std::cerr << "Compilação interrompida. Confira o diagnóstico acima.\n";
                return false;
            }
            if (count >= 8 || !attempted.insert(missing).second)
            {
                std::cerr << "Requisitos continuam ausentes após a tentativa de resolução.\n";
                return false;
            }
            for (const auto &dependency : missing)
                if (!resolveDependency(dependency, [&](const std::string &url)
                                       { return installProjectLocked(url, installer, destinationLock, nullptr); }))
                    return false;
        }
        std::cout << "Compilação concluída!\n";

        const std::string packageName =
            Blatman::Install::derivePackageNameFromUrl(argument);

        return stageAndPublishLocked(
            source,
            system,
            result,
            workspace.path(),
            destinationLock,
            packageName,
            identity);
    }
    catch (const std::exception &e)
    {
        std::cerr << "Erro durante instalação: " << e.what() << '\n';
        return false;
    }
}

bool installProject(const std::string &argument, const Install &installer)
{
    try
    {
        const fs::path canonicalRoot =
            Blatman::Operations::resolveTargetRoot(installer.destinationRoot());
        const Blatman::Operations::DestinationLock destinationLock(canonicalRoot);
        return installProjectLocked(argument, installer, destinationLock, nullptr);
    }
    catch (const std::exception &e)
    {
        std::cerr << "Erro durante instalação: " << e.what() << '\n';
        return false;
    }
}
