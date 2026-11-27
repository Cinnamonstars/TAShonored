#include "log.h"

#include <windows.h>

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
    _wfopen_s(&g_file, path.c_str(), L"w");  // fresh log on every load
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
