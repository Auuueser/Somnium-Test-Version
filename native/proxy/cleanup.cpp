#include <windows.h>
#include <bcrypt.h>
#include <shlwapi.h>
#include <memory>
#include <sstream>
#include <string>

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

bool ProfilesRemoved(const std::string& bytes, const std::wstring& target, std::wstring& digest)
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
        if (!NoPluginFiles(line)) return false;
    } while (lines.peek() != std::wistream::traits_type::eof());
    return true;
}
} // namespace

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
    auto record = OpenLocal(root + L"Somnium.d3d11.install");
    std::string bytes;
    auto receipt = Digest(record.get(), bytes, 65536);
    std::wstring expected;
    if (receipt.empty() || !ProfilesRemoved(bytes, dll, expected)) return;
    auto proxy = OpenLocal(dll);
    if (Digest(proxy.get(), bytes, 4194304) != expected) return;
    auto script = root + L"Somnium.Uninstall.ps1";
    auto helper = OpenLocal(script);
    if (Digest(helper.get(), bytes, 65536) != SOMNIUM_CLEANUP_HASH) return;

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
}
catch (...) { /* Cleanup must never prevent normal Direct3D startup. */ }
