#include "somnium_internal.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

namespace somnium {

namespace {
std::mutex g_logMutex;
std::ofstream g_logFile;
std::string g_lastMessage = "Somnium native engine not yet initialized";
bool g_logOpened = false;

void WriteLine(const char* level, const char* msg)
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char prefix[64];
    std::snprintf(prefix, sizeof(prefix), "[%02u:%02u:%02u.%03u][%s] ",
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, level);

    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logOpened && g_logFile.is_open())
    {
        g_logFile << prefix << msg << "\n";
        g_logFile.flush();
    }

    std::string dbg = std::string("[Somnium] ") + prefix + msg + "\n";
    OutputDebugStringA(dbg.c_str());
}
} // namespace

std::wstring GetNativeModuleDirectory()
{
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&GetNativeModuleDirectory),
        &self))
    {
        return L".";
    }

    wchar_t path[MAX_PATH * 2]{};
    DWORD len = GetModuleFileNameW(self, path, static_cast<DWORD>(std::size(path)));
    if (len == 0 || len >= std::size(path))
    {
        return L".";
    }

    std::wstring full(path, len);
    size_t slash = full.find_last_of(L"\\/");
    return (slash != std::wstring::npos) ? full.substr(0, slash) : L".";
}

void InitLogging(const std::wstring& nativeDir)
{
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logOpened)
        return;

    std::wstring logPath = nativeDir + L"\\Somnium.Native.log";
    g_logFile.open(logPath, std::ios::out | std::ios::trunc);
    g_logOpened = g_logFile.is_open();
}

void LogInfo(const char* fmt, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    WriteLine("INFO", buf);
}

void LogWarn(const char* fmt, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    WriteLine("WARN", buf);
}

void LogError(const char* fmt, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    WriteLine("ERROR", buf);
    SetLastMessage("%s", buf);
}

void SetLastMessage(const char* fmt, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_lastMessage = buf;
}

int32_t CopyLastMessage(char* buffer, uint32_t bufferSize)
{
    if (!buffer || bufferSize == 0)
        return -1;
    std::lock_guard<std::mutex> lock(g_logMutex);
    size_t copyLen = std::min<size_t>(g_lastMessage.size(), bufferSize - 1);
    std::memcpy(buffer, g_lastMessage.data(), copyLen);
    buffer[copyLen] = '\0';
    return static_cast<int32_t>(copyLen);
}

} // namespace somnium
