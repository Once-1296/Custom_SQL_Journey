// mapsql: the MapSQL command-line shell.

#include "common/version.h"
#include "shell.h"

#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <io.h>
#include <stdio.h>
#else
#include <unistd.h>
#endif

namespace
{

void PrintUsage(std::ostream &out)
{
    out << "Usage:\n"
           "  mapsql [FILE]            run statements from the terminal or a pipe\n"
           "  mapsql [FILE] -c TEXT    run the statements in TEXT\n"
           "  mapsql --version         print the version\n"
           "  mapsql --help            show this help\n"
           "FILE is the database file, created if it doesn't exist. Without it, the database\n"
           "lives in memory and disappears on exit.\n";
}

bool StdinIsTerminal()
{
#ifdef _WIN32
    return _isatty(_fileno(stdin)) != 0;
#else
    return isatty(STDIN_FILENO) != 0;
#endif
}

} // namespace

int main(int argc, char **argv)
{
    const std::vector<std::string_view> args(argv + 1, argv + argc);
    if (args.size() == 1 && args[0] == "--version")
    {
        std::cout << "mapsql " << mapsql::VersionString() << '\n';
        return 0;
    }
    if (args.size() == 1 && args[0] == "--help")
    {
        PrintUsage(std::cout);
        return 0;
    }
    mapsql::ShellOptions options;
    std::size_t next = 0;
    if (next < args.size() && !args[next].starts_with('-'))
    {
        options.database_path = std::string(args[next++]);
    }
    if (next + 2 == args.size() && args[next] == "-c")
    {
        std::istringstream text{std::string(args[next + 1])};
        options.input_name = "<command line>";
        return mapsql::RunShell(text, std::cout, std::cerr, options);
    }
    if (next != args.size())
    {
        PrintUsage(std::cerr);
        return 2;
    }
    options.interactive = StdinIsTerminal();
    return mapsql::RunShell(std::cin, std::cout, std::cerr, options);
}
