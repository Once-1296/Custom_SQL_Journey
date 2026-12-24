// mapsql: the MapSQL command-line shell.
//
// Placeholder until the delimiter-based shell lands later in Part 1 (see ROADMAP.md).

#include "common/version.h"

#include <iostream>
#include <string_view>

namespace
{

void PrintUsage(std::ostream &out)
{
    out << "Usage: mapsql [--version | --help]\n"
           "\n"
           "The interactive shell is not implemented yet (see ROADMAP.md, Part 1).\n";
}

} // namespace

int main(int argc, char **argv)
{
    if (argc == 2)
    {
        const std::string_view arg = argv[1];
        if (arg == "--version")
        {
            std::cout << "mapsql " << mapsql::VersionString() << '\n';
            return 0;
        }
        if (arg == "--help")
        {
            PrintUsage(std::cout);
            return 0;
        }
    }
    PrintUsage(std::cerr);
    return 2;
}
