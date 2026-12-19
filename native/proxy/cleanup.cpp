#include <windows.h>
#include <bcrypt.h>
#include <shlwapi.h>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {
using File = std::unique_ptr<void, decltype(&CloseHandle)>;

// Keep the verified files open without write/delete sharing through startup.
File OpenLocal(const std::wstring& path)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    File file(h == INVALID_HANDLE_VALUE ? nullptr : h, CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!file || !GetFileInformationByHandle(file.get(), &info) || info.nNumberOfLinks != 1 ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)))
        file.reset();
    return file;
}

std::wstring Digest(HANDLE file, std::string& bytes, DWORD limit)
{
    LARGE_INTEGER length{};
    if (!file || !GetFileSizeEx(file, &length) || length.QuadPart <= 0 || length.QuadPart > limit)
        return {};
    bytes.resize(length.LowPart);
    DWORD read{};
    auto data = reinterpret_cast<PUCHAR>(bytes.data());
    UCHAR hash[32]{};
    if (!ReadFile(file, data, length.LowPart, &read, nullptr) || read != length.LowPart ||
        BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, data, read, hash, sizeof(hash)) < 0)
        return {};
    constexpr wchar_t hex[] = L"0123456789ABCDEF";
    std::wstring result;
    for (auto byte : hash)
    {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}

// A manual install may share plugins/ with unrelated mods. Check Somnium's
// files (including .disabled and .old) instead of requiring an empty folder.
// Keep this check paired with the post-exit check in Remove-SomniumProxy.ps1.
bool NoPluginFiles(const std::wstring& folder)
{
    for (auto name : { L"Somnium.dll*", L"Somnium.Core.dll*", L"Somnium.Native.dll*", L"native\\Somnium.Native.dll*" })
    {
        WIN32_FIND_DATAW data{};
        HANDLE search = FindFirstFileW((folder + L"\\" + name).c_str(), &data);
        if (search != INVALID_HANDLE_VALUE)
        {
            FindClose(search);
            return false;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return false;
    }
    return true;
}

// Loading ignores disabled folders. Cleanup must do the opposite, including
// when a manager renamed a parent of a nested install or moved it to disabled/.
bool ProfileRemoved(const std::wstring& folder)
{
    if (!NoPluginFiles(folder) || !NoPluginFiles(folder + L".disabled") ||
        !NoPluginFiles(folder + L".old")) return false;
    const wchar_t* marker = StrStrIW(folder.c_str(), L"\\BepInEx\\plugins\\");
    if (!marker && _wcsicmp(PathFindFileNameW(folder.c_str()), L"plugins")) return true;
    std::vector<std::wstring> pending{marker ?
        folder.substr(0, marker - folder.c_str() + wcslen(L"\\BepInEx\\plugins")) : folder};
    while (!pending.empty())
    {
        auto path = std::move(pending.back());
        pending.pop_back();
        WIN32_FIND_DATAW entry{};
        HANDLE h = FindFirstFileExW((path + L"\\*").c_str(), FindExInfoBasic, &entry,
                                    FindExSearchNameMatch, nullptr, 0);
        if (h == INVALID_HANDLE_VALUE)
        {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) continue;
            return false;
        }
        std::unique_ptr<void, decltype(&FindClose)> search(h, FindClose);
        do
        {
            const auto* name = entry.cFileName;
            if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                if (wcscmp(name, L".") && wcscmp(name, L"..") && !(entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                    pending.push_back(path + L"\\" + name);
            }
            else if (!_wcsnicmp(name, L"Somnium.dll", 11) || !_wcsnicmp(name, L"Somnium.Core.dll", 16) ||
                     !_wcsnicmp(name, L"Somnium.Native.dll", 18)) return false;
        } while (FindNextFileW(h, &entry));
        if (GetLastError() != ERROR_NO_MORE_FILES) return false;
    }
    return true;
}

bool ProfilesRemoved(const std::string& bytes, const std::wstring& target, std::wstring& digest, bool& inUse)
{
    if (bytes.find('\0') != std::string::npos || !bytes.ends_with("\r\n")) return false;
    std::wstring text(bytes.size(), L'\0');
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()),
                                text.data(), static_cast<int>(text.size()));
    if (n <= 0) return false;
    text.resize(n);
    std::wistringstream lines(text);
    std::wstring line;
    auto next = [&]() {
        if (!std::getline(lines, line) || !line.ends_with(L'\r')) return false;
        line.pop_back();
        return true;
    };
    if (!next() || line != L"Somnium proxy v2 " SOMNIUM_CLEANUP_HASH || !next()) return false;
    digest = line;
    if (digest.size() != 64 || !next() || _wcsicmp(line.c_str(), target.c_str())) return false;
    // A disabled or partially updated mod still owns the component.
    do
    {
        if (!next() || line.size() < 16 || line[1] != L':' || line[2] != L'\\' ||
            GetDriveTypeW(line.substr(0, 3).c_str()) != DRIVE_FIXED ||
            _wcsicmp(PathFindFileNameW(line.c_str()), L"Somnium.dll")) return false;
        line.resize(line.rfind(L'\\'));
        if (!ProfileRemoved(line)) { inUse = true; return false; }
    } while (lines.peek() != std::wistream::traits_type::eof());
    return true;
}
} // namespace

// Only used for failures outside BepInEx's lifetime. Never create a file on
// an ordinary start or when the profile simply has Somnium disabled.
void LogSetupFailure(const char* reason, DWORD error) noexcept
try
{
    wchar_t local[MAX_PATH]{};
    DWORD size = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    if (!size || size >= MAX_PATH) return;
    std::wstring folder = std::wstring(local) + L"\\Somnium";
    if (!CreateDirectoryW(folder.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return;
    if (GetFileAttributesW(folder.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) return;
    HANDLE h = CreateFileW((folder + L"\\Setup.log").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ,
                            nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    File file(h, CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info) || info.nNumberOfLinks != 1 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return;
    SYSTEMTIME time{};
    GetLocalTime(&time);
    char message[512]{};
    int n = sprintf_s(message, "%04d-%02d-%02d %02d:%02d:%02d [Somnium.FG.Setup] %s (Win32=%lu)\r\n",
        time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond, reason, error);
    DWORD written{};
    if (n > 0) WriteFile(h, message, static_cast<DWORD>(n), &written, nullptr);
}
catch (...) { /* Diagnostics are optional. */ }

// Called once, outside DllMain, only when this launch has no usable Somnium plugin.
void ScheduleSomniumCleanup() noexcept
try
{
    wchar_t exe[MAX_PATH]{}, dll[MAX_PATH]{}, system[MAX_PATH]{};
    HMODULE self{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&ScheduleSomniumCleanup), &self)) return;
    DWORD a = GetModuleFileNameW(nullptr, exe, MAX_PATH), b = GetModuleFileNameW(self, dll, MAX_PATH);
    UINT c = GetSystemDirectoryW(system, MAX_PATH);
    if (!a || !b || !c || a >= MAX_PATH || b >= MAX_PATH || c >= MAX_PATH ||
        _wcsicmp(PathFindFileNameW(exe), L"Lethal Company.exe")) return;
    std::wstring root(exe, PathFindFileNameW(exe) - exe);
    if (_wcsicmp((root + L"d3d11.dll").c_str(), dll)) return;
    const auto marker = root + L"Somnium.d3d11.install";
    auto record = OpenLocal(marker);
    if (!record && GetFileAttributesW(marker.c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetLastError() == ERROR_FILE_NOT_FOUND) return; // manual install
    std::string bytes;
    auto receipt = Digest(record.get(), bytes, 65536);
    std::wstring expected;
    bool inUse = false;
    if (receipt.empty() || !ProfilesRemoved(bytes, dll, expected, inUse))
    {
        if (!inUse) LogSetupFailure("Cleanup blocked: invalid or unreadable Somnium.d3d11.install", 0);
        return;
    }
    auto proxy = OpenLocal(dll);
    if (Digest(proxy.get(), bytes, 4194304) != expected)
        return LogSetupFailure("Cleanup blocked: cannot verify d3d11.dll", 0);
    auto script = root + L"Somnium.Uninstall.ps1";
    auto helper = OpenLocal(script);
    if (Digest(helper.get(), bytes, 65536) != SOMNIUM_CLEANUP_HASH)
        return LogSetupFailure("Cleanup blocked: cannot verify Somnium.Uninstall.ps1", 0);

    // The executable and script paths are fixed. No paths from the receipt are executed.
    std::wstring shell = std::wstring(system) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    std::wstring args = L"\"" + shell + L"\" -NoProfile -NonInteractive -File \"" + script +
        L"\" -WaitForGameId " + std::to_wstring(GetCurrentProcessId()) + L" -RecordHash " + receipt;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    if (CreateProcessW(shell.c_str(), args.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                       nullptr, system, &startup, &child))
    {
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
        // Hold the script read lock until the OS closes this game's handles.
        helper.release();
    }
    else LogSetupFailure("Cannot start Windows PowerShell for cleanup", GetLastError());
}
catch (...) { LogSetupFailure("Unexpected cleanup check failure", 0); }
