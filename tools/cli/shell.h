#pragma once

#include <iosfwd>
#include <string>

namespace mapsql
{

struct ShellOptions
{
    // Interactive shells print a banner and prompts; scripts piped in don't.
    bool interactive = false;
    // Show each statement's syntax tree (the `.ast` command toggles this).
    bool show_ast = false;
    // The name diagnostics give for the input, e.g. "<stdin>" or a file name.
    std::string input_name = "<stdin>";
    // The database file to open, created if it doesn't exist. Empty for a temporary database in
    // memory.
    std::string database_path;
};

// Reads statements from `in` and runs them against the database. A statement may span many
// lines: it is complete once the lexer and parser agree it has ended (a `;` inside a string, or
// before the END of a block, doesn't end it). Lines starting with `.` between statements are
// shell commands; see `.help`. Results go to `out`, errors to `err`.
//
// Returns the process exit code: 0 if every statement ran, 1 otherwise.
int RunShell(std::istream &in, std::ostream &out, std::ostream &err, ShellOptions options);

} // namespace mapsql
