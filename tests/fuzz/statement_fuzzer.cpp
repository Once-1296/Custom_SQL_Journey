// Fuzzes the whole engine: each input is a script run on a small database made fresh for it
// (tables in different layouts, indexes, a foreign key, a view). Whatever the script does, it
// must not crash, and the only errors allowed are the ones a user can cause: an Internal or
// Corruption error means a MapSQL bug. Afterwards the database must still answer a query.
//
// Scripts that may run for as long as they like (loops) or ask for huge values are skipped, so
// the fuzzer spends its time on statements rather than timeouts.

#include "catalog/database.h"
#include "engine/session.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>

namespace
{

constexpr std::string_view kSetup =
    "CREATE TABLE t (a INTEGER PRIMARY KEY, b TEXT, c DOUBLE, d DECIMAL(10, 2), e DATE);"
    "CREATE TABLE u (x BIGINT, y INTEGER REFERENCES t (a) ON DELETE CASCADE, z TEXT) USING COLUMN;"
    "CREATE TABLE w (k TEXT UNIQUE, n BIGINT CHECK (n >= 0)) USING PAX;"
    "CREATE INDEX t_b ON t (b);"
    "CREATE INDEX u_x ON u USING hash (x);"
    "CREATE INDEX w_n ON w USING zonemap (n);"
    "INSERT INTO t VALUES (1, 'one', 1.5, 2.25, CAST('2026-01-01' AS DATE)),"
    " (2, 'two', NULL, -7.5, NULL), (3, NULL, 0.0, 0, CAST('1999-12-31' AS DATE));"
    "INSERT INTO u VALUES (10, 1, 'a'), (20, 2, NULL), (NULL, 3, 'c');"
    "INSERT INTO w VALUES ('p', 0), ('q', 5);"
    "CREATE VIEW v AS SELECT a, b FROM t WHERE a > 1";

bool Skipped(std::string_view source)
{
    std::string lower(source);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char *word : {"while", "for", "repeat", "lpad", "rpad"})
    {
        if (lower.find(word) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

void CheckStatus(const mapsql::Status &status)
{
    if (status.Code() == mapsql::ErrorCode::kInternal ||
        status.Code() == mapsql::ErrorCode::kCorruption)
    {
        std::abort(); // a MapSQL bug, not the script's fault
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    const std::string_view source(reinterpret_cast<const char *>(data), size);
    if (size > 2048 || Skipped(source))
    {
        return -1; // not added to the corpus
    }
    mapsql::DatabaseOptions options;
    options.cache_pages = 16; // pages go to the log mid-statement too
    options.checkpoint_frames = 32;
    options.password_iterations = 1;
    std::unique_ptr<mapsql::Database> database = mapsql::Database::InMemory(options).Value();
    {
        mapsql::Session session(*database);
        if (!session.Run(kSetup).IsOk())
        {
            std::abort();
        }
        CheckStatus(session.Run(source).GetStatus());
        // Whatever happened, the database still works (unless the script dropped t).
        const mapsql::Result<std::vector<mapsql::StatementResult>> after = session.Run("ROLLBACK");
        static_cast<void>(after);
        const mapsql::Status counted = session.Run("SELECT count(*) FROM t").GetStatus();
        if (counted.Code() != mapsql::ErrorCode::kNotFound)
        {
            CheckStatus(counted);
            if (!counted.IsOk() && counted.Code() != mapsql::ErrorCode::kPermissionDenied)
            {
                std::abort();
            }
        }
    }
    return 0;
}
