// mapsqld: the MapSQL server. It serves one database file to clients that connect with
// mapsql://USER@HOST:PORT (the C API's mapsql_open). See docs/reference/server.md.

#include "catalog/database.h"
#include "common/scram.h"
#include "common/version.h"
#include "net/secure_channel.h"
#include "server/server.h"
#include "storage/file.h"

#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <termios.h>
#include <unistd.h>
#endif

namespace
{

std::atomic<bool> stop_requested{false};

void RequestStop(int)
{
    stop_requested = true;
}

void PrintUsage(std::ostream &out)
{
    out << "Usage:\n"
           "  mapsqld FILE [--listen ADDRESS] [--port PORT] [--statement-timeout MS]\n"
           "                                                  serve FILE\n"
           "  mapsqld FILE --add-user NAME [--superuser]       add a user (or change a password),\n"
           "                                                  reading the password from stdin;\n"
           "                                                  --superuser makes them a superuser\n"
           "  mapsqld FILE --password-iterations N            set the PBKDF2 rounds for passwords\n"
           "                                                  set from now on\n"
           "  mapsqld FILE --show-key                         print the server's key\n"
           "  mapsqld --version | --help\n"
           "ADDRESS is 127.0.0.1 (this machine only, the default), 0.0.0.0 (every address) or\n"
           "one address of this machine;\n"
           "PORT is 5480 by default. A statement that runs longer than MS milliseconds (60000\n"
           "by default; 0 for no limit) fails, so that it can't stall the other clients.\n"
           "Traffic is encrypted. Clients that pin the server's key\n"
           "(mapsql://USER@HOST?server_key=KEY) know they reach this server and no other.\n";
}

// Reads a line from stdin without echoing it when stdin is a terminal.
std::string ReadPassword()
{
#ifdef _WIN32
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    const bool terminal = GetConsoleMode(input, &mode) != 0;
    if (terminal)
    {
        std::cerr << "Password: ";
        SetConsoleMode(input, mode & ~static_cast<DWORD>(ENABLE_ECHO_INPUT));
    }
#else
    termios old_mode{};
    const bool terminal = isatty(STDIN_FILENO) != 0 && tcgetattr(STDIN_FILENO, &old_mode) == 0;
    if (terminal)
    {
        std::cerr << "Password: ";
        termios quiet = old_mode;
        quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        tcsetattr(STDIN_FILENO, TCSANOW, &quiet);
    }
#endif
    std::string password;
    std::getline(std::cin, password);
    if (!password.empty() && password.back() == '\r')
    {
        password.pop_back();
    }
    if (terminal)
    {
#ifdef _WIN32
        SetConsoleMode(input, mode);
#else
        tcsetattr(STDIN_FILENO, TCSANOW, &old_mode);
#endif
        std::cerr << '\n';
    }
    return password;
}

// CREATE USER or ALTER USER, through the catalog, so the password never appears in SQL text. An
// existing user keeps their superuser flag unless `superuser` sets it.
int AddUser(const std::string &path, const std::string &name, bool superuser)
{
    const std::string password = ReadPassword();
    if (password.empty())
    {
        std::cerr << "mapsqld: the password can't be empty\n";
        return 1;
    }
    mapsql::Result<std::unique_ptr<mapsql::Database>> database =
        mapsql::Database::OpenPath(path, {});
    if (!database.IsOk())
    {
        std::cerr << "mapsqld: " << database.GetStatus().Message() << '\n';
        return 1;
    }
    mapsql::Result<mapsql::ScramCredentials> credentials =
        mapsql::MakeScramCredentials(password, (*database)->PasswordIterations());
    if (!credentials.IsOk())
    {
        std::cerr << "mapsqld: " << credentials.GetStatus().Message() << '\n';
        return 1;
    }
    const mapsql::UserSchema *existing = (*database)->FindUser(name);
    const bool exists = existing != nullptr;
    mapsql::UserSchema user{name, *credentials,
                            superuser || (existing != nullptr && existing->superuser)};
    const mapsql::Status status =
        exists ? (*database)->ReplaceUser(user) : (*database)->CreateUser(user);
    if (status.IsOk())
    {
        const mapsql::Status flushed = (*database)->Flush();
        if (!flushed.IsOk())
        {
            std::cerr << "mapsqld: " << flushed.Message() << '\n';
            return 1;
        }
    }
    else
    {
        std::cerr << "mapsqld: " << status.Message() << '\n';
        return 1;
    }
    std::cout << (exists ? "changed the password of " : "added the user ") << name
              << (user.superuser ? ", a superuser" : "") << '\n';
    return 0;
}

// Changes the rounds and says who keeps the old count: until their passwords change, a server's
// challenges tell them apart from unknown names (docs/reference/server.md).
int SetIterations(const std::string &path, std::uint32_t iterations)
{
    mapsql::Result<std::unique_ptr<mapsql::Database>> database =
        mapsql::Database::OpenPath(path, {});
    if (!database.IsOk())
    {
        std::cerr << "mapsqld: " << database.GetStatus().Message() << '\n';
        return 1;
    }
    mapsql::Status status = (*database)->SetPasswordIterations(iterations);
    if (status.IsOk())
    {
        status = (*database)->Flush();
    }
    if (!status.IsOk())
    {
        std::cerr << "mapsqld: " << status.Message() << '\n';
        return 1;
    }
    std::cout << "passwords set from now on get " << iterations << " rounds\n";
    std::size_t behind = 0;
    for (const mapsql::UserSchema *user : (*database)->Users())
    {
        if (user->credentials && user->credentials->iterations != iterations)
        {
            ++behind;
        }
    }
    if (behind > 0)
    {
        std::cout << behind << (behind == 1 ? " user keeps" : " users keep")
                  << " the old count until their passwords change; until then a server's "
                     "challenges tell them apart from unknown names\n";
    }
    return 0;
}

// The server's key, made the first time, for clients to pin.
int ShowKey(const std::string &path)
{
    mapsql::Result<std::unique_ptr<mapsql::Database>> database =
        mapsql::Database::OpenPath(path, {});
    if (!database.IsOk())
    {
        std::cerr << "mapsqld: " << database.GetStatus().Message() << '\n';
        return 1;
    }
    const mapsql::Result<mapsql::X25519KeyPair> key = mapsql::ServerKeyOf(**database);
    const mapsql::Status flushed = key.IsOk() ? (*database)->Flush() : key.GetStatus();
    if (!flushed.IsOk())
    {
        std::cerr << "mapsqld: " << flushed.Message() << '\n';
        return 1;
    }
    std::cout << mapsql::ServerKeyText(key->public_key) << '\n';
    return 0;
}

// A database holds its users' password keys and the server's key: say so if others can read it.
void WarnIfExposed(const std::string &path)
{
    const mapsql::Result<bool> exposed = mapsql::OthersCanReachFile(path);
    if (exposed.IsOk() && *exposed)
    {
        std::cerr << "mapsqld: warning: other users of this machine can read or change " << path
                  << ", which holds the users' password keys and the server's key; make it "
                     "yours alone with: chmod 600 "
                  << path << '\n';
    }
}

int Serve(const mapsql::Server::Options &options)
{
    mapsql::Result<std::unique_ptr<mapsql::Server>> server = mapsql::Server::Start(options);
    if (!server.IsOk())
    {
        std::cerr << "mapsqld: " << server.GetStatus().Message() << '\n';
        return 1;
    }
    WarnIfExposed(options.path);
    std::signal(SIGINT, RequestStop);
    std::signal(SIGTERM, RequestStop);
    std::cout << "mapsqld " << mapsql::VersionString() << " serving " << options.path << " on "
              << options.address << ':' << (*server)->Port() << " (encrypted)\n"
              << "server key: " << mapsql::ServerKeyText((*server)->Key()) << std::endl;
    while (!stop_requested)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    (*server)->Stop();
    std::cout << "mapsqld stopped" << std::endl;
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    const std::vector<std::string_view> args(argv + 1, argv + argc);
    if (args.size() == 1 && args[0] == "--version")
    {
        std::cout << "mapsqld " << mapsql::VersionString() << '\n';
        return 0;
    }
    if (args.size() == 1 && args[0] == "--help")
    {
        PrintUsage(std::cout);
        return 0;
    }
    if (args.empty() || args[0].starts_with('-'))
    {
        PrintUsage(std::cerr);
        return 2;
    }
    mapsql::Server::Options options;
    options.path = std::string(args[0]);
    std::string add_user;
    std::optional<std::uint32_t> iterations;
    bool show_key = false;
    bool superuser = false;
    for (std::size_t i = 1; i < args.size(); ++i)
    {
        const bool has_value = i + 1 < args.size();
        if (args[i] == "--listen" && has_value)
        {
            options.address = std::string(args[++i]);
        }
        else if (args[i] == "--port" && has_value)
        {
            const std::string_view text = args[++i];
            unsigned port = 0;
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), port);
            if (error != std::errc() || end != text.data() + text.size() || port > 65535)
            {
                std::cerr << "mapsqld: " << text << " isn't a port (0 to 65535)\n";
                return 2;
            }
            options.port = static_cast<std::uint16_t>(port);
        }
        else if (args[i] == "--statement-timeout" && has_value)
        {
            const std::string_view text = args[++i];
            std::uint32_t milliseconds = 0;
            const auto [end, error] =
                std::from_chars(text.data(), text.data() + text.size(), milliseconds);
            if (error != std::errc() || end != text.data() + text.size())
            {
                std::cerr << "mapsqld: " << text
                          << " isn't a time limit in milliseconds (0 for none)\n";
                return 2;
            }
            options.limits.statement_timeout = std::chrono::milliseconds(milliseconds);
        }
        else if (args[i] == "--password-iterations" && has_value)
        {
            const std::string_view text = args[++i];
            std::uint32_t count = 0;
            const auto [end, error] =
                std::from_chars(text.data(), text.data() + text.size(), count);
            if (error != std::errc() || end != text.data() + text.size())
            {
                std::cerr << "mapsqld: " << text << " isn't a number of rounds\n";
                return 2;
            }
            iterations = count;
        }
        else if (args[i] == "--add-user" && has_value)
        {
            add_user = std::string(args[++i]);
        }
        else if (args[i] == "--show-key")
        {
            show_key = true;
        }
        else if (args[i] == "--superuser")
        {
            superuser = true;
        }
        else
        {
            PrintUsage(std::cerr);
            return 2;
        }
    }
    if (static_cast<int>(iterations.has_value()) + static_cast<int>(!add_user.empty()) +
            static_cast<int>(show_key) >
        1)
    {
        PrintUsage(std::cerr);
        return 2;
    }
    if (superuser && add_user.empty())
    {
        PrintUsage(std::cerr);
        return 2;
    }
    if (show_key)
    {
        return ShowKey(options.path);
    }
    if (iterations)
    {
        return SetIterations(options.path, *iterations);
    }
    return add_user.empty() ? Serve(options) : AddUser(options.path, add_user, superuser);
}
