#include "shell.h"

#include "common/diagnostic.h"
#include "common/version.h"
#include "parser/ast.h"
#include "parser/lexer.h"
#include "parser/parser.h"

#include <istream>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>

namespace mapsql
{
namespace
{

constexpr std::string_view kPrompt = "mapsql> ";
constexpr std::string_view kContinuation = "   ...> ";

constexpr std::string_view kHelp = "Statements end with ';' and may span several lines.\n"
                                   "Commands:\n"
                                   "  .help          show this help\n"
                                   "  .ast [on|off]  show each statement's syntax tree\n"
                                   "  .version       show the MapSQL version\n"
                                   "  .quit, .exit   leave the shell\n";

bool IsBlank(std::string_view text)
{
    return text.find_first_not_of(" \t\r\n") == std::string_view::npos;
}

// True once `text` holds whole statements: its last token is a `;`, and parsing it doesn't run
// out of text mid-statement (an open block, parenthesis or string).
bool IsComplete(std::string_view text)
{
    const Result<LexedSource> lexed = Lex(text);
    if (!lexed.IsOk())
    {
        return true; // too big to lex: hand it over, and let the error be reported
    }
    TokenKind last = TokenKind::kEndOfInput;
    for (const Token &token : lexed->tokens)
    {
        if (!IsTrivia(token.kind) && token.kind != TokenKind::kEndOfInput &&
            token.kind != TokenKind::kError)
        {
            last = token.kind;
        }
    }
    if (last != TokenKind::kSemicolon)
    {
        return false;
    }
    const Result<SyntaxTree> tree = ParseScript(text);
    return !tree.IsOk() || !tree->EndedEarly();
}

class Shell
{
public:
    Shell(std::istream &in, std::ostream &out, std::ostream &err, ShellOptions options)
        : in_(in), out_(out), err_(err), options_(std::move(options))
    {
    }

    int Run()
    {
        if (options_.interactive)
        {
            out_ << "MapSQL " << VersionString()
                 << ". Statements end with ';'. Type .help for help.\n";
        }
        std::string buffer;
        std::string line;
        while (Prompt(buffer.empty()) && std::getline(in_, line))
        {
            if (buffer.empty() && line.starts_with('.'))
            {
                if (!RunCommand(line))
                {
                    break;
                }
                continue;
            }
            buffer += line;
            buffer += '\n';
            if (IsBlank(buffer))
            {
                buffer.clear();
            }
            else if (IsComplete(buffer))
            {
                Handle(buffer);
                buffer.clear();
            }
        }
        // At the end of the input, whatever is left is handled as it is, so a script's last
        // statement may leave out its `;`.
        if (!IsBlank(buffer))
        {
            Handle(buffer);
        }
        if (options_.interactive)
        {
            out_ << '\n';
        }
        return failed_ ? 1 : 0;
    }

private:
    // Prints the prompt (interactive only). Always returns true, to chain into the read loop.
    bool Prompt(bool first_line)
    {
        if (options_.interactive)
        {
            out_ << (first_line ? kPrompt : kContinuation) << std::flush;
        }
        return true;
    }

    // Returns false when the shell should stop.
    bool RunCommand(std::string_view line)
    {
        const std::size_t end = line.find_first_of(" \t");
        const std::string_view command = line.substr(0, end);
        std::string_view argument =
            end == std::string_view::npos ? std::string_view() : line.substr(end + 1);
        while (!argument.empty() && (argument.back() == ' ' || argument.back() == '\r'))
        {
            argument.remove_suffix(1);
        }
        if (command == ".quit" || command == ".exit")
        {
            return false;
        }
        if (command == ".help")
        {
            out_ << kHelp;
        }
        else if (command == ".version")
        {
            out_ << "MapSQL " << VersionString() << '\n';
        }
        else if (command == ".ast")
        {
            if (argument.empty() || argument == "on")
            {
                options_.show_ast = true;
            }
            else if (argument == "off")
            {
                options_.show_ast = false;
            }
            else
            {
                err_ << "usage: .ast [on|off]\n";
                failed_ = true;
            }
        }
        else
        {
            err_ << "unknown command " << command << "; type .help for the list\n";
            failed_ = true;
        }
        return true;
    }

    void Handle(std::string_view text)
    {
        const Result<SyntaxTree> tree = ParseScript(text);
        if (!tree.IsOk())
        {
            err_ << "error: " << tree.GetStatus().Message() << '\n';
            failed_ = true;
            return;
        }
        if (tree->HasErrors())
        {
            for (const Diagnostic &diagnostic : tree->Diagnostics())
            {
                err_ << RenderDiagnostic(diagnostic, tree->Source(), options_.input_name);
            }
            failed_ = true;
            return;
        }
        for (const SyntaxNode *statement : ast::Script(tree->Root()).Statements())
        {
            if (options_.show_ast)
            {
                out_ << DumpTree(statement);
            }
            else
            {
                out_ << "parsed " << NodeKindName(statement->Kind())
                     << " (statements run from Part 4 of the roadmap)\n";
            }
        }
    }

    std::istream &in_;
    std::ostream &out_;
    std::ostream &err_;
    ShellOptions options_;
    bool failed_ = false;
};

} // namespace

int RunShell(std::istream &in, std::ostream &out, std::ostream &err, ShellOptions options)
{
    return Shell(in, out, err, std::move(options)).Run();
}

} // namespace mapsql
