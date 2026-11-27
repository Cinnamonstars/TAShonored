#pragma once
#include <windows.h>

// Tiny file logger. Writes TAShonored.log next to TAShonored.dll.
// Inside a game there's no console to print to, so a log file is how we see
// what happened (which version was detected, whether hooks were installed, ...).
namespace tas::log {
void Init(HMODULE self);
void Write(const char* fmt, ...);
void Shutdown();
}  // namespace tas::log

#define LOG(...) ::tas::log::Write(__VA_ARGS__)
