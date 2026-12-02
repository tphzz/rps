#include <rps/core/AppPaths.hpp>

#include <string>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cstdlib>
#endif

namespace bfs = boost::filesystem;

namespace rps::core {

namespace {

#ifdef _WIN32
bfs::path getEnvPath(const wchar_t* name) {
    DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) {
        return {};
    }
    std::wstring buf(required, L'\0');
    DWORD written = GetEnvironmentVariableW(name, buf.data(), required);
    if (written == 0 || written >= required) {
        return {};
    }
    buf.resize(written);
    if (buf.empty()) {
        return {};
    }
    return bfs::path(buf);
}
#else
bfs::path getEnvPath(const char* name) {
    const char* val = std::getenv(name);
    if (!val || val[0] == '\0') {
        return {};
    }
    return bfs::path(val);
}
#endif

} // namespace

bfs::path defaultDataDir() {
#ifdef _WIN32
    if (auto localAppData = getEnvPath(L"LOCALAPPDATA"); !localAppData.empty()) {
        return localAppData / "tphzz" / "rps";
    }
    if (auto userProfile = getEnvPath(L"USERPROFILE"); !userProfile.empty()) {
        return userProfile / "AppData" / "Local" / "tphzz" / "rps";
    }
    if (auto appData = getEnvPath(L"APPDATA"); !appData.empty()) {
        return appData / "tphzz" / "rps";
    }
    return {};
#elif defined(__APPLE__)
    if (auto home = getEnvPath("HOME"); !home.empty()) {
        return home / "Library" / "Application Support" / "tphzz" / "rps";
    }
    return {};
#else
    if (auto xdgData = getEnvPath("XDG_DATA_HOME"); !xdgData.empty() && xdgData.is_absolute()) {
        return xdgData / "tphzz" / "rps";
    }
    if (auto home = getEnvPath("HOME"); !home.empty()) {
        return home / ".local" / "share" / "tphzz" / "rps";
    }
    return {};
#endif
}

bfs::path defaultDatabasePath() {
    auto dir = defaultDataDir();
    if (dir.empty()) {
        return bfs::path(std::string(kDefaultDbFilename));
    }
    return dir / std::string(kDefaultDbFilename);
}

bfs::path resolveDatabasePath(std::string_view cliOverride) {
    if (!cliOverride.empty()) {
        return bfs::path(std::string(cliOverride));
    }
#ifdef _WIN32
    if (auto envPath = getEnvPath(L"RPS_DB_PATH"); !envPath.empty()) {
        return envPath;
    }
#else
    if (auto envPath = getEnvPath("RPS_DB_PATH"); !envPath.empty()) {
        return envPath;
    }
#endif
    return defaultDatabasePath();
}

} // namespace rps::core
