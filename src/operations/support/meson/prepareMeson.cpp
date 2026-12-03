#include "operations/installation/nativeInstall.hpp"
#include "operations/installation/base/baseInstall.hpp"
#include "operations/installation/details/installationHelpers.hpp"

#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace meson_detail
{
    std::vector<std::string> inspectMeson(
        const fs::path& build
    );

    bool hasOptionalSystemdUnitOption(
        const fs::path& build
    );

    std::size_t validateDestinations(
        const std::vector<std::string>& destinations,
        const fs::path& prefix
    );

    bool validateStage(
        const fs::path& stage,
        const fs::path& prefix
    );

    bool configureAndCompile(
        const fs::path& build,
        const fs::path& prefix,
        const fs::path& bin,
        const fs::path& lib,
        const fs::path& include,
        const fs::path& share,
        bool disableOptionalSystemdUnit
    );

    bool installMeson(
        const fs::path& build,
        const fs::path& stage
    );
}

bool prepareMeson(
    const fs::path& buildDir,
    const fs::path& stage
)
{
    try
    {
        using namespace installation_detail;

        // 1. Validar o staging.
        if (!validStage(stage))
            return false;

        // 2. Resolver o diretório de build.
        const auto build = directory(buildDir);

        // 3. Obter os caminhos de instalação.
        const auto& paths =
            Blatman::Install::getInstallPaths();

        const auto& prefix = paths.PREFIX;

        if (!prefix.is_absolute())
            return fail(
                "o prefixo de instalação Meson precisa ser absoluto."
            );

        // 4. Examinar o plano original antes da reconfiguração. Alguns
        // projetos opcionais, como Waybar, consultam systemd.pc e recebem
        // /usr/lib/systemd/user como destino absoluto para a unidade de
        // serviço, ignorando o prefixo privado do Blatman.
        const auto originalDestinations =
            meson_detail::inspectMeson(build);

        bool hasDestinationOutsidePrefix = false;
        const auto normalizedPrefix = prefix.lexically_normal();
        for (const auto& raw : originalDestinations)
        {
            const fs::path destination(raw);
            if (!destination.is_absolute())
                continue; // validateDestinations produzirá o diagnóstico correto.

            const auto normalizedDestination = destination.lexically_normal();
            if (normalizedDestination == normalizedPrefix ||
                !installation_detail::within(normalizedDestination, normalizedPrefix))
            {
                hasDestinationOutsidePrefix = true;
                break;
            }
        }

        // A opção só é desativada quando o projeto declara explicitamente
        // uma opção Meson removível para instalar uma unidade systemd.
        // Não relaxamos a validação nem permitimos escrita em /usr/lib.
        const bool disableOptionalSystemdUnit =
            hasDestinationOutsidePrefix &&
            meson_detail::hasOptionalSystemdUnitOption(build);

        if (disableOptionalSystemdUnit)
        {
            std::cout
                << "Meson: desativando a unidade systemd opcional, "
                << "pois o destino padrão fica fora de ~/.blatman.\n";
        }

        // 5. Reconfigurar e compilar para o prefixo privado do Blatman.
        if (!meson_detail::configureAndCompile(
                build,
                prefix,
                paths.BIN,
                paths.LIB,
                paths.INCLUDE,
                paths.SHARE,
                disableOptionalSystemdUnit
            ))
        {
            return fail(
                "falha ao configurar ou compilar o projeto Meson."
            );
        }

        // 6. Inspecionar novamente e validar o plano efetivo.
        const auto destinations =
            meson_detail::inspectMeson(build);

        meson_detail::validateDestinations(
            destinations,
            prefix
        );

        // 7. Instalar dentro do staging.
        if (!meson_detail::installMeson(build, stage))
            return fail(
                "falha durante a instalação Meson no staging."
            );

        // 8. Validar o resultado.
        if (!meson_detail::validateStage(stage, prefix))
            return fail(
                "o staging Meson não passou na validação final."
            );

        return true;
    }
    catch (const std::exception& error)
    {
        return installation_detail::fail(error.what());
    }
}