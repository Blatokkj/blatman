#include "commands.hpp"

#include <unistd.h>

#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>

namespace
{
    bool requiresUserPrivileges(Command command) noexcept
    {
        switch (command)
        {
            case Command::Install:
            case Command::Build:
            case Command::Remove:
            case Command::Update:
                return true;

            default:
                return false;
        }
    }

    bool validateExecutionEnvironment(Command command)
    {
        if (requiresUserPrivileges(command) && ::geteuid() == 0)
        {
            std::cerr
                << "Erro: execute o Blatman sem sudo.\n"
                << "As operacoes sao realizadas no contexto do usuario.\n";

            return false;
        }

        return true;
    }

    std::string getArgument(int argc, char* argv[])
    {
        if (argc < 3)
            return {};

        std::string argument = argv[2];
          if (argc == 4)
            {
              argument += ' ';
              argument += argv[3];
            }

        return argument;
    }

    bool validateArgumentCount(int argc)
    {
        if (argc > 4)
        {
            std::cerr
                << "Erro: quantidade inválida de argumentos.\n"
                << "Consulte: blatman help\n";

            return false;
        }

        return true;
    }
}

int main(int argc, char* argv[])
{
    const Command command =
        (argc >= 2) ? parseCommand(argv[1]) : Command::Help;

    if (!validateExecutionEnvironment(command))
        return EXIT_FAILURE;

    if (!validateArgumentCount(argc))
        return EXIT_FAILURE;

    const std::string argument = getArgument(argc, argv);

    try
    {
        const bool success = executeCommand(command, argument);

        return success ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    catch (const std::exception& error)
    {
        std::cerr << "Erro: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
    catch (...)
    {
        std::cerr << "Erro: ocorreu uma exceção desconhecida.\n";
        return EXIT_FAILURE;
    }
}

