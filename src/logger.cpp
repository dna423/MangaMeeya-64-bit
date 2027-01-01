#include "logger.h"
#include "path_sort.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace mm {

// 1. Logger State
namespace {
std::mutex g_logMutex;
HANDLE g_logHandle = INVALID_HANDLE_VALUE;
bool g_echoStderr = false;
size_t g_maxBytes = 10u * 1024u * 1024u;
size_t g_bytesWritten = 0;
std::wstring g_logPath;

const char* LevelTag(LogLevel lvl) {
    switch (lvl) {
        case LogLevel::Debug: return "DBG";
        case LogLevel::Info:  return "INF";
        case LogLevel::Warn:  return "WRN";
        case LogLevel::Error: return "ERR";
    }
    return "INF";
}

void OpenLogFileLocked() {
    if (g_logHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(g_logHandle);
        g_logHandle = INVALID_HANDLE_VALUE;
    }
    if (g_logPath.empty()) return;

    // Ensure parent dir exists (best-effort single level).
    size_t sl = g_logPath.find_last_of(L"\\/");
    if (sl != std::wstring::npos && sl > 0) {
        CreateDirectoryW(ToWin32LongPath(g_logPath.substr(0, sl)).c_str(), nullptr);
    }

    g_logHandle = CreateFileW(
        ToWin32LongPath(g_logPath).c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (g_logHandle != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz{};
        if (GetFileSizeEx(g_logHandle, &sz)) {
            g_bytesWritten = (size_t)sz.QuadPart;
        }
    }
}
} // namespace

void InitLogger(const std::wstring& logPath, bool echoToStderr, size_t maxBytes) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logPath = logPath;
    g_echoStderr = echoToStderr;
    g_maxBytes = maxBytes;
    g_bytesWritten = 0;
    OpenLogFileLocked();
}

void ShutdownLogger() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(g_logHandle);
        g_logHandle = INVALID_HANDLE_VALUE;
    }
}

void Log(LogLevel level, std::string_view msg) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char header[64];
    int hn = std::snprintf(header, sizeof(header), "[%02d:%02d:%02d.%03d] [T%lu] [%s] ",
                           st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                           (unsigned long)GetCurrentThreadId(), LevelTag(level));
    if (hn <= 0) return;

    std::string line;
    line.reserve((size_t)hn + msg.size() + 2);
    line.append(header, (size_t)hn);
    line.append(msg);
    line.append("\r\n", 2);

    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_echoStderr) {
        std::fwrite(line.data(), 1, line.size(), stderr);
        std::fflush(stderr);
    }
    if (g_logHandle != INVALID_HANDLE_VALUE) {
        if (g_maxBytes > 0 && g_bytesWritten + line.size() > g_maxBytes) {
            CloseHandle(g_logHandle);
            std::wstring prevPath = g_logPath + L".prev";
            std::wstring logLong = ToWin32LongPath(g_logPath);
            MoveFileExW(logLong.c_str(), ToWin32LongPath(prevPath).c_str(), MOVEFILE_REPLACE_EXISTING);
            g_logHandle = CreateFileW(
                logLong.c_str(),
                GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            g_bytesWritten = 0;
        }
        if (g_logHandle != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(g_logHandle, line.data(), (DWORD)line.size(), &written, nullptr);
            g_bytesWritten += written;
        }
    }
}

void LogFmt(LogLevel level, const char* fmt, ...) {
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n <= 0) return;
    size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
    Log(level, std::string_view(buf, len));
}

} // namespace mm
