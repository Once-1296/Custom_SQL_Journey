// mapsql: the MapSQL command-line shell.

#include "common/version.h"
#include "shell.h"

#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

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
           "  mapsql              read statements from the terminal, or from a pipe\n"
           "  mapsql -c TEXT      run the statements in TEXT\n"
           "  mapsql --version    print the version\n"
           "  mapsql --help       show this help\n";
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
    mapsql::ShellOptions options;
    if (argc == 1)
    {
        options.interactive = StdinIsTerminal();
        return mapsql::RunShell(std::cin, std::cout, std::cerr, options);
    }
    const std::string_view first = argv[1];
    if (argc == 2 && first == "--version")
    {
        std::cout << "mapsql " << mapsql::VersionString() << '\n';
        return 0;
    }
    if (argc == 2 && first == "--help")
    {
        PrintUsage(std::cout);
        return 0;
    }
    if (argc == 3 && first == "-c")
    {
        std::istringstream text(argv[2]);
        options.input_name = "<command line>";
        return mapsql::RunShell(text, std::cout, std::cerr, options);
    }
    PrintUsage(std::cerr);
    return 2;
}
