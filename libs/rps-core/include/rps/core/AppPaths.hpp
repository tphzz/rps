#pragma once

#include <boost/filesystem/path.hpp>
#include <string_view>

namespace rps::core {

/// Environment variable that overrides the default SQLite database path.
inline constexpr std::string_view kDbPathEnvVar = "RPS_DB_PATH";

/// Default filename for the shared RPS plugin database.
inline constexpr std::string_view kDefaultDbFilename = "rps-plugins.db";

/// Return the platform-specific user data directory for RPS:
/// - Windows: %LOCALAPPDATA%\tphzz\rps (fallbacks: %USERPROFILE%\AppData\Local\tphzz\rps, %APPDATA%\tphzz\rps, current dir)
/// - macOS:   $HOME/Library/Application Support/tphzz/rps (fallback: current dir)
/// - Linux:   $XDG_DATA_HOME/tphzz/rps if set and absolute, else $HOME/.local/share/tphzz/rps (fallback: current dir)
boost::filesystem::path defaultDataDir();

/// Return the platform-specific default SQLite database path
/// (defaultDataDir() / "rps-plugins.db").
boost::filesystem::path defaultDatabasePath();

/// Resolve the active SQLite database path using strict precedence:
///   1. Non-empty cliOverride (e.g. explicit --db argument)
///   2. Non-empty RPS_DB_PATH environment variable
///   3. defaultDatabasePath()
boost::filesystem::path resolveDatabasePath(std::string_view cliOverride = {});

} // namespace rps::core
