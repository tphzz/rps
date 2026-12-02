# RPS C++ gRPC Example

This example auto-spawns `rps-server` unless `--server` is provided.

Database path precedence matches `rps-server`: `--db <path>` > `RPS_DB_PATH` environment variable > platform default (`%LOCALAPPDATA%\tphzz\rps\rps-plugins.db` on Windows, `~/Library/Application Support/tphzz/rps/rps-plugins.db` on macOS, `$XDG_DATA_HOME/tphzz/rps/rps-plugins.db` or `~/.local/share/tphzz/rps/rps-plugins.db` on Linux).

On Windows, auto-spawned server processes are attached to a Job Object so they are reliably cleaned up when the C++ client exits.

Set `RPS_DEBUG_PROCESS_LIFECYCLE=1` to print spawn/attach/stop lifecycle logs.
