#pragma once

#include <string>
#include <string_view>

namespace mm {

// 1. Bounded Forensic Logger
enum class LogLevel { Debug, Info, Warn, Error };

void InitLogger(const std::wstring& logPath, bool echoToStderr = false, size_t maxBytes = 10u * 1024u * 1024u);
void ShutdownLogger();
void Log(LogLevel level, std::string_view msg);
void LogFmt(LogLevel level, const char* fmt, ...);

} // namespace mm
