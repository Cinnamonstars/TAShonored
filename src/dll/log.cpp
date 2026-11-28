#include "log.h"

#include <windows.h>

#include <share.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>

#include "paths.h"

namespace tas::log {
namespace {
FILE* g_file = nullptr;
std::mutex g_mutex;
}  // namespace

void Init() {
    std::wstring path = paths::DataFile(L"TAShonored.log");
    std::lock_guard lock(g_mutex);
    // Fresh log on every load. _SH_DENYNO lets other programs read it while the game runs.
    g_file = _wfsopen(path.c_str(), L"w", _SH_DENYNO);
}

void Write(const char* fmt, ...) {
    std::lock_guard lock(g_mutex);
    if (!g_file) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_file, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list args;
    va_start(args, fmt);
    vfprintf(g_file, fmt, args);
    va_end(args);
    fputc('\n', g_file);
    fflush(g_file);  // flush every line so the log survives a crash
}

void Shutdown() {
    std::lock_guard lock(g_mutex);
    if (g_file) {
        fclose(g_file);
        g_file = nullptr;
    }
}
}  // namespace tas::log
