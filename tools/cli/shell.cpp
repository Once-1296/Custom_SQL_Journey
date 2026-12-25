#include "shell.h"

#include "catalog/database.h"
#include "common/diagnostic.h"
#include "common/utf8.h"
#include "common/version.h"
#include "engine/session.h"
#include "parser/ast.h"
#include "parser/lexer.h"
#include "parser/parser.h"

#include <algorithm>
#include <istream>
#include <memory>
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

constexpr std::string_view kHelp =
    "Statements end with ';' and may span several lines.\n"
    "Commands:\n"
    "  .help          show this help\n"
    "  .ast [on|off]  show each statement's syntax tree before running it\n"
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
        Result<std::unique_ptr<Database>> database =
            options_.database_path.empty() ? Database::InMemory()
                                           : Database::OpenPath(options_.database_path);
        if (!database.IsOk())
        {
            err_ << "error: " << database.GetStatus().Message() << '\n';
            return 1;
        }
        database_ = std::move(database).Value();
        session_ = std::make_unique<Session>(*database_);
        if (options_.interactive)
        {
            out_ << "MapSQL " << VersionString()
                 << ". Statements end with ';'. Type .help for help.\n";
            if (options_.database_path.empty())
            {
                out_ << "This database is in memory and disappears on exit; "
                        "run `mapsql FILE` to keep one.\n";
            }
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
            const Result<StatementResult> result = session_->Execute(statement);
            if (!result.IsOk())
            {
                const Status &status = result.GetStatus();
                if (status.Span())
                {
                    err_ << RenderDiagnostic({*status.Span(), status.Message()}, tree->Source(),
                                             options_.input_name);
                }
                else
                {
                    err_ << "error: " << status.Message() << '\n';
                }
                failed_ = true;
                continue;
            }
            Print(*result);
        }
    }

    // A result with rows becomes a table:
    //
    //      name   | layout | rows
    //     --------+--------+------
    //      orders | column | 3
    //     (1 row)
    void Print(const StatementResult &result)
    {
        if (!result.text.empty())
        {
            out_ << result.text << '\n';
        }
        if (result.columns.empty())
        {
            return;
        }
        const auto width = [](std::string_view text)
        {
            std::size_t characters = 0;
            for (std::size_t i = 0; i < text.size(); i += DecodeUtf8(text, i).length)
            {
                ++characters;
            }
            return characters;
        };
        std::vector<std::size_t> widths;
        for (const std::string &heading : result.columns)
        {
            widths.push_back(width(heading));
        }
        std::vector<std::vector<std::string>> table;
        for (const std::vector<Value> &row : result.rows)
        {
            std::vector<std::string> texts;
            for (std::size_t i = 0; i < row.size(); ++i)
            {
                texts.push_back(row[i].ToString());
                widths[i] = std::max(widths[i], width(texts.back()));
            }
            table.push_back(std::move(texts));
        }
        const auto line = [&](const std::vector<std::string> &cells)
        {
            std::string text;
            for (std::size_t i = 0; i < cells.size(); ++i)
            {
                text += (i == 0 ? " " : " | ") + cells[i];
                if (i + 1 < cells.size())
                {
                    text.append(widths[i] - width(cells[i]), ' ');
                }
            }
            while (text.ends_with(' '))
            {
                text.pop_back();
            }
            out_ << text << '\n';
        };
        line(result.columns);
        std::string rule;
        for (std::size_t i = 0; i < widths.size(); ++i)
        {
            rule += (i == 0 ? "" : "+") + std::string(widths[i] + 2, '-');
        }
        out_ << rule << '\n';
        for (const std::vector<std::string> &row : table)
        {
            line(row);
        }
        out_ << '(' << result.rows.size() << (result.rows.size() == 1 ? " row)\n" : " rows)\n");
    }

    std::istream &in_;
    std::ostream &out_;
    std::ostream &err_;
    ShellOptions options_;
    std::unique_ptr<Database> database_;
    std::unique_ptr<Session> session_;
    bool failed_ = false;
};

} // namespace

int RunShell(std::istream &in, std::ostream &out, std::ostream &err, ShellOptions options)
{
    return Shell(in, out, err, std::move(options)).Run();
}

} // namespace mapsql
