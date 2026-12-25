#include "shell.h"

#include "catalog/database.h"
#include "common/diagnostic.h"
#include "common/json.h"
#include "common/sql_text.h"
#include "common/utf8.h"
#include "common/version.h"
#include "engine/session.h"
#include "parser/ast.h"
#include "parser/lexer.h"
#include "parser/parser.h"

#include <algorithm>
#include <cctype>
#include <fstream>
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
    "  .help                    show this help\n"
    "  .tables                  list the tables and views\n"
    "  .schema [NAME]           show the statements that define the tables and views\n"
    "  .mode table|csv|json     how rows are shown (table by default)\n"
    "  .nullvalue TEXT          how NULL is shown (NULL by default)\n"
    "  .read FILE               run the statements and commands in a file\n"
    "  .ast [on|off]            show each statement's syntax tree before running it\n"
    "  .version                 show the MapSQL version\n"
    "  .quit, .exit             leave the shell\n";

enum class OutputMode
{
    kTable,
    kCsv,
    kJson,
};

// A CSV field: quoted when it holds a comma, a quote or a line break (RFC 4180).
std::string CsvField(const std::string &text)
{
    if (text.find_first_of(",\"\r\n") == std::string::npos)
    {
        return text;
    }
    std::string quoted = "\"";
    for (const char c : text)
    {
        quoted += c == '"' ? std::string("\"\"") : std::string(1, c);
    }
    return quoted + "\"";
}

std::string JsonString(const std::string &text)
{
    return WriteJson(JsonValue::String(text));
}

// A value in JSON: numbers as numbers, booleans as true and false, NULL as null, the rest as
// strings.
std::string JsonCell(const Value &value)
{
    if (value.IsNull())
    {
        return "null";
    }
    switch (value.Type().Id())
    {
    case TypeId::kBoolean:
        return value.GetBoolean() ? "true" : "false";
    case TypeId::kSmallInt:
    case TypeId::kInteger:
    case TypeId::kBigInt:
    case TypeId::kDecimal:
    case TypeId::kReal:
    case TypeId::kDouble:
        return value.ToString();
    default:
        return JsonString(value.ToString());
    }
}

// The CREATE TABLE statement that defines a table as it is now.
std::string TableSql(const Table &table)
{
    std::vector<std::string> parts;
    for (const ColumnSchema &column : table.Columns())
    {
        std::string part = column.name + " " + column.type.ToString();
        if (column.not_null)
        {
            part += " NOT NULL";
        }
        if (column.default_sql)
        {
            part += " DEFAULT " + *column.default_sql;
        }
        parts.push_back(std::move(part));
    }
    const auto names =
        [&](const std::vector<std::uint32_t> &positions, const std::vector<ColumnSchema> &columns)
    {
        std::string list;
        for (std::size_t i = 0; i < positions.size(); ++i)
        {
            list += (i > 0 ? ", " : "") + columns[positions[i]].name;
        }
        return "(" + list + ")";
    };
    for (const ConstraintSchema &constraint : table.Constraints())
    {
        std::string part = "CONSTRAINT " + constraint.name + " ";
        switch (constraint.kind)
        {
        case ConstraintKind::kPrimaryKey:
            part += "PRIMARY KEY " + names(constraint.columns, table.Columns());
            break;
        case ConstraintKind::kUnique:
            part += "UNIQUE " + names(constraint.columns, table.Columns());
            break;
        case ConstraintKind::kCheck:
            part += "CHECK (" + constraint.check_sql + ")";
            break;
        case ConstraintKind::kForeignKey:
            part += "FOREIGN KEY " + names(constraint.columns, table.Columns()) + " REFERENCES " +
                    constraint.references;
            if (constraint.on_delete != ReferentialAction::kNoAction)
            {
                part += " ON DELETE " + std::string(ActionName(constraint.on_delete));
            }
            if (constraint.on_update != ReferentialAction::kNoAction)
            {
                part += " ON UPDATE " + std::string(ActionName(constraint.on_update));
            }
            break;
        }
        parts.push_back(std::move(part));
    }
    std::string sql = "CREATE TABLE " + table.Name() + " (";
    for (std::size_t i = 0; i < parts.size(); ++i)
    {
        sql += (i > 0 ? ", " : "") + parts[i];
    }
    sql += ")";
    // A built-in layout by its name; anything else as its JSON.
    const Layout &layout = table.GetLayout();
    const Result<Layout> built_in =
        BuiltInLayout(LayoutKindName(layout.kind), table.Columns().size());
    if (built_in.IsOk() && *built_in == layout)
    {
        std::string kind(LayoutKindName(layout.kind));
        std::transform(kind.begin(), kind.end(), kind.begin(), [](char c)
                       { return static_cast<char>(std::toupper(static_cast<unsigned char>(c))); });
        return sql + " USING " + kind + ";";
    }
    return sql + " WITH LAYOUT " +
           QuoteSqlString(LayoutToJsonText(layout, table.ColumnNames(), false)) + ";";
}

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
        ProcessInput(in_, options_.interactive);
        if (options_.interactive)
        {
            out_ << '\n';
        }
        return failed_ ? 1 : 0;
    }

private:
    // Reads statements and commands until the input ends or a command says to quit. Returns
    // false after a quit.
    bool ProcessInput(std::istream &in, bool interactive)
    {
        std::string buffer;
        std::string line;
        std::size_t line_number = 0;
        std::size_t first_line = 1; // where the statement in `buffer` starts
        const auto handle = [&] { Handle(buffer, static_cast<std::uint32_t>(first_line)); };
        while (Prompt(interactive, buffer.empty()) && std::getline(in, line))
        {
            ++line_number;
            if (buffer.empty())
            {
                first_line = line_number;
            }
            if (buffer.empty() && line.starts_with('.'))
            {
                if (!RunCommand(line))
                {
                    return false;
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
                handle();
                buffer.clear();
            }
        }
        // At the end of the input, whatever is left is handled as it is, so a script's last
        // statement may leave out its `;`.
        if (!IsBlank(buffer))
        {
            handle();
        }
        return true;
    }

    // Prints the prompt (interactive only). Always returns true, to chain into the read loop.
    bool Prompt(bool interactive, bool first_line)
    {
        if (interactive)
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
        else if (command == ".mode")
        {
            if (argument == "table")
            {
                mode_ = OutputMode::kTable;
            }
            else if (argument == "csv")
            {
                mode_ = OutputMode::kCsv;
            }
            else if (argument == "json")
            {
                mode_ = OutputMode::kJson;
            }
            else
            {
                err_ << "usage: .mode table|csv|json\n";
                failed_ = true;
            }
        }
        else if (command == ".nullvalue")
        {
            null_text_ = std::string(argument);
        }
        else if (command == ".tables")
        {
            std::vector<std::string> names;
            for (const Table *table : database_->Tables())
            {
                names.push_back(table->Name());
            }
            for (const ViewSchema *view : database_->Views())
            {
                names.push_back(view->name);
            }
            std::sort(names.begin(), names.end());
            for (const std::string &name : names)
            {
                out_ << name << '\n';
            }
        }
        else if (command == ".schema")
        {
            bool found = false;
            for (const Table *table : database_->Tables())
            {
                if (argument.empty() || argument == table->Name())
                {
                    out_ << TableSql(*table) << '\n';
                    found = true;
                }
            }
            for (const ViewSchema *view : database_->Views())
            {
                if (argument.empty() || argument == view->name)
                {
                    std::string columns;
                    for (std::size_t i = 0; i < view->columns.size(); ++i)
                    {
                        columns += (i > 0 ? ", " : "") + view->columns[i];
                    }
                    out_ << "CREATE VIEW " << view->name
                         << (columns.empty() ? "" : " (" + columns + ")") << " AS " << view->sql
                         << ";\n";
                    found = true;
                }
            }
            if (!found && !argument.empty())
            {
                err_ << "error: there is no table or view " << argument << '\n';
                failed_ = true;
            }
        }
        else if (command == ".read")
        {
            std::ifstream file{std::string(argument), std::ios::binary};
            if (argument.empty() || !file)
            {
                err_ << (argument.empty() ? std::string("usage: .read FILE\n")
                                          : "error: can't read " + std::string(argument) + "\n");
                failed_ = true;
            }
            else if (read_depth_ >= 16)
            {
                err_ << "error: .read is nested too deeply\n";
                failed_ = true;
            }
            else
            {
                const std::string name = std::exchange(options_.input_name, std::string(argument));
                ++read_depth_;
                const bool keep_going = ProcessInput(file, false);
                --read_depth_;
                options_.input_name = name;
                return keep_going;
            }
        }
        else
        {
            err_ << "unknown command " << command << "; type .help for the list\n";
            failed_ = true;
        }
        return true;
    }

    // Runs the statements in `text`, which starts at line `first_line` of the input (for the
    // line numbers in diagnostics).
    void Handle(std::string_view text, std::uint32_t first_line = 1)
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
                err_ << RenderDiagnostic(diagnostic, tree->Source(), options_.input_name,
                                         first_line);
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
            // Each result is printed as soon as the statement produces it, so a loop's queries
            // show up in order.
            const Status result =
                session_->Execute(statement, [&](const StatementResult &part) { Print(part); });
            if (!result.IsOk())
            {
                const Status &status = result;
                if (status.Span())
                {
                    err_ << RenderDiagnostic({*status.Span(), status.Message()}, tree->Source(),
                                             options_.input_name, first_line);
                }
                else
                {
                    err_ << "error: " << status.Message() << '\n';
                }
                failed_ = true;
                continue;
            }
        }
    }

    // A result with rows becomes a table:
    //
    //      name   | layout | rows
    //     --------+--------+------
    //      orders | column | 3
    //     (1 row)
    std::string Cell(const Value &value) const
    {
        return value.IsNull() ? null_text_ : value.ToString();
    }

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
        switch (mode_)
        {
        case OutputMode::kCsv:
            PrintCsv(result);
            return;
        case OutputMode::kJson:
            PrintJson(result);
            return;
        case OutputMode::kTable:
            PrintTable(result);
            return;
        }
    }

    void PrintCsv(const StatementResult &result)
    {
        for (std::size_t i = 0; i < result.columns.size(); ++i)
        {
            out_ << (i > 0 ? "," : "") << CsvField(result.columns[i]);
        }
        out_ << '\n';
        for (const std::vector<Value> &row : result.rows)
        {
            for (std::size_t i = 0; i < row.size(); ++i)
            {
                out_ << (i > 0 ? "," : "") << CsvField(Cell(row[i]));
            }
            out_ << '\n';
        }
    }

    // One object per row, in an array: [{"a": 1, "b": "x"}, ...]. NULL is null, whatever
    // .nullvalue says.
    void PrintJson(const StatementResult &result)
    {
        out_ << '[';
        for (std::size_t r = 0; r < result.rows.size(); ++r)
        {
            out_ << (r > 0 ? ",\n " : "") << '{';
            const std::vector<Value> &row = result.rows[r];
            for (std::size_t i = 0; i < row.size(); ++i)
            {
                out_ << (i > 0 ? ", " : "") << JsonString(result.columns[i]) << ": "
                     << JsonCell(row[i]);
            }
            out_ << '}';
        }
        out_ << "]\n";
    }

    // A result with rows becomes a table:
    //
    //      name   | layout | rows
    //     --------+--------+------
    //      orders | column | 3
    //     (1 row)
    void PrintTable(const StatementResult &result)
    {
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
                texts.push_back(Cell(row[i]));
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
    OutputMode mode_ = OutputMode::kTable;
    std::string null_text_ = "NULL";
    int read_depth_ = 0;
    bool failed_ = false;
};

} // namespace

int RunShell(std::istream &in, std::ostream &out, std::ostream &err, ShellOptions options)
{
    return Shell(in, out, err, std::move(options)).Run();
}

} // namespace mapsql
