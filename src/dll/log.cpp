#include "log.h"

#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace tas::log {
namespace {
FILE* g_file = nullptr;
std::mutex g_mutex;
}  // namespace

void Init(HMODULE self) {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(self, path, MAX_PATH);
    // Replace "TAShonored.dll" with "TAShonored.log".
    wchar_t* slash = wcsrchr(path, L'\\');
    if (slash) {
        wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), L"TAShonored.log");
    }
    std::lock_guard lock(g_mutex);
    _wfopen_s(&g_file, path, L"w");  // fresh log on every load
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
