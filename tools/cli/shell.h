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
};

// Reads statements from `in` and handles them. A statement may span many lines: it is complete
// once the lexer and parser agree it has ended (a `;` inside a string, or before the END of a
// block, doesn't end it). Lines starting with `.` between statements are shell commands; see
// `.help`. Until Part 4 brings execution, handling a statement means parsing it and reporting
// what it is, or its syntax errors.
//
// Returns the process exit code: 0 if every statement was valid, 1 otherwise.
int RunShell(std::istream &in, std::ostream &out, std::ostream &err, ShellOptions options);

} // namespace mapsql
