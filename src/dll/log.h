#pragma once

// Tiny file logger: %LOCALAPPDATA%\TAShonored\TAShonored.log, rewritten on every load.
// Inside a game there's no console to print to, so a log file is how we see
// what happened (which version was detected, whether hooks were installed, ...).
namespace tas::log {
void Init();
void Write(const char* fmt, ...);
void Shutdown();
}  // namespace tas::log

#define LOG(...) ::tas::log::Write(__VA_ARGS__)
