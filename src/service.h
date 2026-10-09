// "install" / "uninstall" subcommands: register the running program as a
// per-user service that starts at login (systemd user unit on Linux,
// LaunchAgent on macOS). The program must come from a Nix profile so the
// service keeps working after the build directory or dev shell goes away.
#pragma once

// Writes the service definition with args appended to the command line,
// then enables and (re)starts it. Returns a process exit status.
int service_install(const char *name, int argc, char **argv);
int service_uninstall(const char *name);
// Show whether the service is running and the end of its log; with follow,
// keep printing new log lines. Only returns on error.
int service_status(const char *name, int follow);
int service_restart(const char *name);
