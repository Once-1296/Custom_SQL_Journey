#pragma once

#include "catalog/database.h"
#include "common/status.h"
#include "parser/syntax_tree.h"

#include <string>
#include <string_view>
#include <vector>

namespace mapsql
{

// What a statement produced: rows (for SHOW TABLES, say) or a piece of text (a confirmation such
// as "CREATE TABLE", or SHOW LAYOUT's JSON).
struct StatementResult
{
    std::vector<std::string> columns; // headings; empty when there are no rows
    std::vector<std::vector<std::string>> rows;
    std::string text;
};

// Runs statements against a database. Until the query engine (Part 4) it runs the statements
// that define and inspect tables: CREATE TABLE (columns with NOT NULL and DEFAULT, and a layout),
// DROP TABLE, ALTER TABLE ... SET LAYOUT, SHOW TABLES, SHOW COLUMNS and SHOW LAYOUT. Any other
// statement fails with kNotSupported, naming the part of the roadmap that brings it.
//
// After each statement that changes the database, the session flushes it to its file.
class Session
{
public:
    explicit Session(Database &database) : database_(database) {}

    // Runs one statement of a parsed script, which must have no syntax errors.
    Result<StatementResult> Execute(const SyntaxNode *statement);

    // Parses `sql` and runs its statements in order, stopping at the first error. A syntax error
    // is kSyntaxError, its message starting with the position: "1:8: expected ...".
    Result<std::vector<StatementResult>> Run(std::string_view sql);

private:
    Database &database_;
};

} // namespace mapsql
