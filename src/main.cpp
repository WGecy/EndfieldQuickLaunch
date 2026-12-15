// ============================================================================
//  EndfieldQuickLaunch - 免启动器快速启动器
//
//  原理（复刻 Better-Endfield 的 official_launcher 机制）：
//    1. 在本机找到真正签名过的官方启动器 Games.exe
//    2. 以 CREATE_SUSPENDED | CREATE_NO_WINDOW 启动它，并且永不恢复其主线程
//       -> 进程存在、签名可验证，但不会显示任何界面
//    3. 用 PROC_THREAD_ATTRIBUTE_PARENT_PROCESS 把这个挂起进程设成
//       Endfield.exe 的父进程，骗过 OneChannelLC/U8SDK 的父进程检查
//    4. 游戏以挂起方式创建，恢复运行后再按需注入 DLL
//    5. 游戏退出后清理自建的父进程
//
//  构建：build.bat   （需要 MinGW-w64 g++）
// ============================================================================

#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <shellapi.h>
#include <softpub.h>
#include <wintrust.h>
#include <wincrypt.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr DWORD kInjectWaitTimeoutMs = 30000;
// GameAssembly.dll 出现后，托管运行时还需要一点时间完成初始化，再 LoadLibraryW 更稳。
constexpr DWORD kInjectSettleMs = 1500;
constexpr DWORD kModulePollMs = 250;
constexpr int kMaxGameCandidates = 8;
constexpr int kBudgetPerRoot = 20000;
constexpr int kBudgetTotal = 120000;

// --------------------------------------------------- 写盘行为（只有一个构建）
//
// 默认一个字节都不写盘：没有日志，也没有 config.ini。
//   --debug   把本次输出写到 exe 同目录的 last-run.log（排查用，看完随手删）
//   --config  exe 同目录的 config.ini，缓存游戏/启动器路径（便携模式）
// 两个都是运行期开关，程序不会记住它们，也不会往别的地方写任何东西。

// ---------------------------------------------------------------- 控制台输出
//
// 本程序以 GUI 子系统编译（双击运行不会有黑框），所以输出分三种情况：
//   1. 已经连着控制台（从 cmd / PowerShell 启动）-> 直接 WriteConsoleW
//   2. 标准输出被重定向到文件 / 管道  -> 写 UTF-8 字节
//   3. 什么都没有（双击启动）        -> --debug 时缓存，退出时写到 exe 同目录的 last-run.log
static bool g_hasConsole = false;
static bool g_debugLog = false;
static std::wstring g_captured;

static fs::path ModulePath();

static std::string ToUtf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int required = WideCharToMultiByte(CP_UTF8, 0, text.data(),
        static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (required <= 0) return {};
    std::string utf8(static_cast<size_t>(required), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
        utf8.data(), required, nullptr, nullptr);
    return utf8;
}

static bool IsConsoleHandle(HANDLE handle) {
    DWORD mode = 0;
    return handle && handle != INVALID_HANDLE_VALUE && GetConsoleMode(handle, &mode);
}

static void InitOutput() {
    const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (IsConsoleHandle(output)) { g_hasConsole = true; return; }
    if (output && output != INVALID_HANDLE_VALUE) {
        const DWORD type = GetFileType(output);
        if (type == FILE_TYPE_DISK || type == FILE_TYPE_PIPE) return;
    }
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;
    const HANDLE console = CreateFileW(L"CONOUT$",
        GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, 0, nullptr);
    if (console == INVALID_HANDLE_VALUE) return;
    SetStdHandle(STD_OUTPUT_HANDLE, console);
    SetStdHandle(STD_ERROR_HANDLE, console);
    g_hasConsole = true;
}

static void Print(const std::wstring& text) {
    if (text.empty()) return;
    if (g_debugLog) g_captured += text;
    if (g_hasConsole) {
        DWORD written = 0;
        if (WriteConsoleW(GetStdHandle(STD_OUTPUT_HANDLE), text.c_str(),
                static_cast<DWORD>(text.size()), &written, nullptr))
            return;
    }
    const std::string utf8 = ToUtf8(text);
    const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!utf8.empty() && output && output != INVALID_HANDLE_VALUE &&
        GetFileType(output) != FILE_TYPE_CHAR) {
        DWORD written = 0;
        WriteFile(output, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }
}

static void PrintLine(const std::wstring& text = L"") { Print(text + L"\n"); }

static void WriteRunLog(const std::wstring& text) {
    const auto self = ModulePath();
    if (self.empty()) return;
    const fs::path file = self.parent_path() / L"last-run.log";
    FILE* stream = nullptr;
    if (_wfopen_s(&stream, file.c_str(), L"wb") != 0 || !stream) return;
    const unsigned char bom[3] = { 0xEF, 0xBB, 0xBF };
    fwrite(bom, 1, sizeof(bom), stream);
    const std::string utf8 = ToUtf8(text);
    if (!utf8.empty()) fwrite(utf8.data(), 1, utf8.size(), stream);
    fclose(stream);
}

static int Finish(int code) {
    if (g_debugLog && !g_captured.empty()) WriteRunLog(g_captured);
    return code;
}

static std::wstring WinError(const wchar_t* operation, DWORD code) {
    wchar_t* message = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                       FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<LPWSTR>(&message), 0, nullptr);
    std::wstring result = std::wstring(operation) + L" (Win32 " +
        std::to_wstring(code) + L")";
    if (message) {
        std::wstring detail(message);
        while (!detail.empty() &&
               (detail.back() == L'\r' || detail.back() == L'\n' || detail.back() == L' '))
            detail.pop_back();
        if (!detail.empty()) result += L": " + detail;
        LocalFree(message);
    }
    return result;
}

static std::wstring StatusHex(DWORD status) {
    wchar_t text[24]{};
    swprintf(text, 24, L"0x%08lX", static_cast<unsigned long>(status));
    return text;
}

// ------------------------------------------------------------------ 基础工具

static bool IEquals(const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

static bool IStartsWith(const std::wstring& text, const wchar_t* prefix) {
    return _wcsnicmp(text.c_str(), prefix, wcslen(prefix)) == 0;
}

static bool ContainsInsensitive(const std::wstring& text, const wchar_t* needle) {
    const size_t length = wcslen(needle);
    if (length == 0) return true;
    if (text.size() < length) return false;
    for (size_t index = 0; index + length <= text.size(); ++index) {
        if (_wcsnicmp(text.c_str() + index, needle, length) == 0) return true;
    }
    return false;
}

static bool ParseUnsigned(const std::wstring& text, unsigned long long& value) {
    if (text.empty()) return false;
    for (wchar_t c : text) {
        if (c < L'0' || c > L'9') return false;
    }
    errno = 0;
    wchar_t* end = nullptr;
    const unsigned long long parsed = wcstoull(text.c_str(), &end, 10);
    if (errno == ERANGE || end == text.c_str() || *end != L'\0') return false;
    value = parsed;
    return true;
}

static bool ParsePid(const wchar_t* text, DWORD& pid) {
    if (!text) return false;
    unsigned long long value = 0;
    if (!ParseUnsigned(text, value) || value == 0 || value > 0xFFFFFFFFull) return false;
    pid = static_cast<DWORD>(value);
    return true;
}

static std::wstring QuoteArg(const std::wstring& arg) {
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') { ++slashes; continue; }
        if (c == L'"') {
            out.append(slashes * 2 + 1, L'\\');
            out += c;
        } else {
            out.append(slashes, L'\\');
            out += c;
        }
        slashes = 0;
    }
    out.append(slashes * 2, L'\\');
    out += L'"';
    return out;
}

static std::wstring CommandLineFor(const fs::path& executable,
    const std::vector<std::wstring>& arguments) {
    std::wstring command = QuoteArg(executable.wstring());
    for (const auto& argument : arguments) command += L" " + QuoteArg(argument);
    return command;
}

static fs::path NormalizePath(const fs::path& path) {
    std::error_code ec;
    fs::path absolute = fs::absolute(path, ec);
    if (ec) absolute = path;
    return absolute.lexically_normal();
}

static bool ContainsPath(const std::vector<fs::path>& paths, const fs::path& path) {
    for (const auto& existing : paths) {
        if (IEquals(existing.wstring(), path.wstring())) return true;
    }
    return false;
}

static void AddUniquePath(std::vector<fs::path>& paths, const fs::path& path) {
    const fs::path normalized = NormalizePath(path);
    if (!ContainsPath(paths, normalized)) paths.push_back(normalized);
}

static bool IsAllowedParentName(const std::wstring& name) {
    return IEquals(name, L"Games.exe") || IEquals(name, L"Launcher.exe");
}

static fs::path ModulePath() {
    std::vector<wchar_t> buffer(32768);
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(),
        static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) return {};
    return fs::path(std::wstring(buffer.data(), length));
}

static bool IsElevated() {
    BOOL elevated = FALSE;
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        TOKEN_ELEVATION info{};
        DWORD size = sizeof(info);
        if (GetTokenInformation(token, TokenElevation, &info, sizeof(info), &size))
            elevated = info.TokenIsElevated;
        CloseHandle(token);
    }
    return elevated != FALSE;
}

static bool GetEnv(const wchar_t* name, std::wstring& value) {
    wchar_t buffer[32768]{};
    const DWORD length = GetEnvironmentVariableW(name, buffer,
        static_cast<DWORD>(std::size(buffer)));
    if (!length || length >= std::size(buffer)) return false;
    value.assign(buffer, length);
    return true;
}

class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE handle) { Reset(handle); }
    ~UniqueHandle() { Reset(); }
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    UniqueHandle(UniqueHandle&& other) noexcept : handle_(other.Release()) {}
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) Reset(other.Release());
        return *this;
    }
    HANDLE get() const { return handle_; }
    explicit operator bool() const { return handle_ != nullptr; }
    HANDLE Release() {
        const HANDLE handle = handle_;
        handle_ = nullptr;
        return handle;
    }
    void Reset(HANDLE handle = nullptr) {
        if (handle_ && handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
        handle_ = (handle == INVALID_HANDLE_VALUE) ? nullptr : handle;
    }
private:
    HANDLE handle_ = nullptr;
};

// -------------------------------------------------------------------- 注册表

struct RegKey {
    HKEY value = nullptr;
    RegKey() = default;
    ~RegKey() { if (value) RegCloseKey(value); }
    RegKey(const RegKey&) = delete;
    RegKey& operator=(const RegKey&) = delete;
};

static std::wstring RegRead(HKEY root, const wchar_t* key, const wchar_t* name,
    REGSAM view = 0) {
    RegKey opened;
    if (RegOpenKeyExW(root, key, 0, KEY_QUERY_VALUE | view, &opened.value) != ERROR_SUCCESS)
        return {};
    DWORD type = 0, bytes = 0;
    if (RegQueryValueExW(opened.value, name, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) || bytes > 65536)
        return {};
    std::vector<wchar_t> text(bytes / sizeof(wchar_t) + 1, L'\0');
    if (RegQueryValueExW(opened.value, name, nullptr, nullptr,
            reinterpret_cast<BYTE*>(text.data()), &bytes) != ERROR_SUCCESS)
        return {};
    if (type != REG_EXPAND_SZ) return text.data();
    const DWORD required = ExpandEnvironmentStringsW(text.data(), nullptr, 0);
    if (!required || required > 32768) return {};
    std::vector<wchar_t> expanded(required);
    if (!ExpandEnvironmentStringsW(text.data(), expanded.data(), required)) return {};
    return expanded.data();
}

static std::vector<std::wstring> RegSubkeys(HKEY root, const wchar_t* path,
    REGSAM view = 0) {
    RegKey opened;
    std::vector<std::wstring> names;
    if (RegOpenKeyExW(root, path, 0, KEY_ENUMERATE_SUB_KEYS | view, &opened.value) != ERROR_SUCCESS)
        return names;
    for (DWORD index = 0;; ++index) {
        wchar_t name[256]{};
        DWORD size = static_cast<DWORD>(std::size(name));
        const LSTATUS status = RegEnumKeyExW(opened.value, index, name, &size,
            nullptr, nullptr, nullptr, nullptr);
        if (status == ERROR_NO_MORE_ITEMS) break;
        if (status == ERROR_SUCCESS) names.emplace_back(name, size);
    }
    return names;
}

template <typename Callback>
static void ForEachUninstallEntry(Callback&& callback) {
    constexpr wchar_t uninstall[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall";
    for (HKEY hive : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        for (REGSAM view : {static_cast<REGSAM>(KEY_WOW64_64KEY),
                            static_cast<REGSAM>(KEY_WOW64_32KEY)}) {
            for (const auto& child : RegSubkeys(hive, uninstall, view)) {
                const std::wstring key = std::wstring(uninstall) + L"\\" + child;
                if (!callback(hive, view, key)) return;
            }
        }
    }
}

// ---------------------------------------------------------------- 版本号解析

static std::vector<unsigned long> ParseVersionName(const std::wstring& name) {
    if (name.empty()) return {};
    for (wchar_t c : name) {
        if ((c < L'0' || c > L'9') && c != L'.') return {};
    }
    std::vector<unsigned long> result;
    size_t offset = 0;
    while (offset < name.size()) {
        if (name[offset] == L'.') return {};
        unsigned long value = 0;
        while (offset < name.size() && name[offset] != L'.') {
            const unsigned long digit = static_cast<unsigned long>(name[offset] - L'0');
            if (value > (std::numeric_limits<unsigned long>::max() - digit) / 10) return {};
            value = value * 10 + digit;
            ++offset;
        }
        result.push_back(value);
        if (offset < name.size()) {
            ++offset;
            if (offset == name.size()) return {};
        }
    }
    return result;
}

static std::vector<unsigned long> ParseVersion(const fs::path& path) {
    return ParseVersionName(path.parent_path().filename().wstring());
}

struct VersionedPath {
    fs::path path;
    std::vector<unsigned long> version;
};

static void SortVersionedDesc(std::vector<VersionedPath>& items) {
    std::stable_sort(items.begin(), items.end(),
        [](const VersionedPath& left, const VersionedPath& right) {
            return left.version > right.version;
        });
}

// -------------------------------------------------------------- PE 与签名

struct PeInfo {
    bool isPe = false;
    bool is64 = false;
    WORD machine = 0;
    WORD subsystem = 0;
};

static PeInfo ReadPeInfo(const fs::path& path) {
    PeInfo info;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return info;
    IMAGE_DOS_HEADER dos{};
    DWORD bytes = 0;
    bool ok = ReadFile(file, &dos, sizeof(dos), &bytes, nullptr) &&
        bytes == sizeof(dos) && dos.e_magic == IMAGE_DOS_SIGNATURE && dos.e_lfanew > 0;
    if (ok) {
        ok = SetFilePointer(file, dos.e_lfanew, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER;
    }
    DWORD signature = 0;
    if (ok) {
        ok = ReadFile(file, &signature, sizeof(signature), &bytes, nullptr) &&
            bytes == sizeof(signature) && signature == IMAGE_NT_SIGNATURE;
    }
    IMAGE_FILE_HEADER header{};
    if (ok) {
        ok = ReadFile(file, &header, sizeof(header), &bytes, nullptr) &&
            bytes == sizeof(header);
    }
    IMAGE_OPTIONAL_HEADER64 optional{};
    if (ok) {
        const DWORD wanted = std::min<DWORD>(header.SizeOfOptionalHeader,
            static_cast<DWORD>(sizeof(optional)));
        ok = wanted >= 70 && ReadFile(file, &optional, wanted, &bytes, nullptr) && bytes >= 70;
    }
    CloseHandle(file);
    if (!ok) return info;
    if (optional.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
        optional.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC)
        return info;
    info.isPe = true;
    info.is64 = optional.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    info.machine = header.Machine;
    info.subsystem = optional.Subsystem;
    return info;
}

static bool IsPeImage(const fs::path& path) { return ReadPeInfo(path).isPe; }

static WORD PeSubsystem(const fs::path& path) { return ReadPeInfo(path).subsystem; }

static std::wstring QuerySigner(const fs::path& path) {
    HCERTSTORE store = nullptr;
    HCRYPTMSG message = nullptr;
    DWORD encoding = 0, contentType = 0, format = 0;
    if (!CryptQueryObject(CERT_QUERY_OBJECT_FILE, path.c_str(),
            CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED_EMBED,
            CERT_QUERY_FORMAT_FLAG_BINARY, 0, &encoding, &contentType, &format,
            &store, &message, nullptr))
        return {};
    std::wstring signer;
    if (message && store) {
        DWORD infoSize = 0;
        if (CryptMsgGetParam(message, CMSG_SIGNER_INFO_PARAM, 0, nullptr, &infoSize) && infoSize) {
            std::vector<BYTE> info(infoSize);
            if (CryptMsgGetParam(message, CMSG_SIGNER_INFO_PARAM, 0, info.data(), &infoSize)) {
                auto* signerInfo = reinterpret_cast<CMSG_SIGNER_INFO*>(info.data());
                CERT_INFO certInfo{};
                certInfo.Issuer = signerInfo->Issuer;
                certInfo.SerialNumber = signerInfo->SerialNumber;
                PCCERT_CONTEXT cert = CertFindCertificateInStore(store,
                    X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0,
                    CERT_FIND_SUBJECT_CERT, &certInfo, nullptr);
                if (cert) {
                    wchar_t name[512]{};
                    if (CertGetNameStringW(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr,
                            name, static_cast<DWORD>(std::size(name))))
                        signer = name;
                    CertFreeCertificateContext(cert);
                }
            }
        }
    }
    if (message) CryptMsgClose(message);
    if (store) CertCloseStore(store, 0);
    return signer;
}

static bool IsExpectedSigner(const std::wstring& signer) {
    return ContainsInsensitive(signer, L"hypergryph") ||
           ContainsInsensitive(signer, L"鹰角") ||
           ContainsInsensitive(signer, L"gryphlink") ||
           ContainsInsensitive(signer, L"gryphline");
}

struct TrustResult {
    bool trusted = false;
    bool signerExpected = false;
    LONG status = 0;
    std::wstring signer;
    bool valid() const { return trusted && signerExpected; }
};

static TrustResult VerifyAuthenticode(const fs::path& path) {
    TrustResult result;
    std::wstring file = path.wstring();
    WINTRUST_FILE_INFO fileInfo{};
    fileInfo.cbStruct = sizeof(fileInfo);
    fileInfo.pcwszFilePath = file.c_str();

    WINTRUST_DATA data{};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &fileInfo;
    data.dwStateAction = WTD_STATEACTION_VERIFY;

    GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    result.status = WinVerifyTrust(nullptr, &policy, &data);
    result.trusted = result.status == ERROR_SUCCESS;

    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &policy, &data);

    if (result.trusted) {
        result.signer = QuerySigner(path);
        result.signerExpected = IsExpectedSigner(result.signer);
    }
    return result;
}

static void PrintTrustResult(const TrustResult& trust, bool force) {
    if (trust.valid()) {
        PrintLine(L"[+] 签名验证通过" +
            (trust.signer.empty() ? std::wstring() : L"（" + trust.signer + L"）"));
        return;
    }
    if (trust.trusted) {
        PrintLine(L"[!] 签名有效，但签名者不在预期名单" +
            (trust.signer.empty() ? std::wstring() : L"（" + trust.signer + L"）") +
            L" (" + StatusHex(trust.status) + L")");
    } else {
        PrintLine(L"[!] 签名验证未通过 (" + StatusHex(trust.status) + L")");
    }
    if (force) PrintLine(L"    --force 已指定，继续执行。");
    else PrintLine(L"    正式的游戏父进程校验会失败。加 --force 可强行继续。");
}

// ------------------------------------------------------------ 官方启动器发现

static void AddRoot(std::vector<fs::path>& roots, const fs::path& path) {
    if (path.empty()) return;
    fs::path root = NormalizePath(path);
    if (root.has_extension() && IEquals(root.extension().wstring(), L".exe"))
        root = root.parent_path();
    if (root.empty()) return;
    if (!ContainsPath(roots, root)) roots.push_back(root);
}

static std::vector<fs::path> InstalledLauncherRoots() {
    std::vector<fs::path> roots;
    for (const auto& protocol : RegSubkeys(HKEY_CLASSES_ROOT, L"")) {
        if (!IStartsWith(protocol, L"hypergryphlauncher") &&
            !IStartsWith(protocol, L"gryphlinklauncher"))
            continue;
        const std::wstring command = RegRead(HKEY_CLASSES_ROOT,
            (protocol + L"\\shell\\open\\command").c_str(), nullptr);
        if (command.empty()) continue;
        int count = 0;
        wchar_t** arguments = CommandLineToArgvW(command.c_str(), &count);
        if (arguments) {
            if (count > 0) AddRoot(roots, arguments[0]);
            LocalFree(arguments);
        }
    }
    ForEachUninstallEntry([&](HKEY hive, REGSAM view, const std::wstring& key) {
        const std::wstring name = RegRead(hive, key.c_str(), L"DisplayName", view);
        if (IEquals(name, L"鹰角启动器") || IEquals(name, L"Hypergryph Launcher") ||
            IEquals(name, L"GRYPHLINK") || IEquals(name, L"Gryphlink") ||
            IEquals(name, L"Gryphline Launcher")) {
            AddRoot(roots, RegRead(hive, key.c_str(), L"InstallLocation", view));
        }
        return true;
    });
    for (const wchar_t* variable : {L"ProgramFiles", L"ProgramFiles(x86)", L"LOCALAPPDATA"}) {
        std::wstring value;
        if (GetEnv(variable, value)) {
            AddRoot(roots, fs::path(value) / L"Hypergryph Launcher");
            AddRoot(roots, fs::path(value) / L"GRYPHLINK");
        }
    }
    return roots;
}

static bool ResolveToGamesCore(const fs::path& input, fs::path& resolved) {
    std::error_code ec;
    fs::path folder = input;
    if (fs::is_regular_file(input, ec)) {
        if (IEquals(input.filename().wstring(), L"Games.exe")) {
            resolved = NormalizePath(input);
            return true;
        }
        folder = input.parent_path();
    }
    std::vector<VersionedPath> candidates;
    std::error_code dirError;
    if (fs::is_directory(folder, dirError)) {
        std::error_code directError;
        const fs::path direct = folder / L"Games.exe";
        if (fs::is_regular_file(direct, directError)) {
            candidates.push_back({ NormalizePath(direct), ParseVersion(direct) });
        }
        std::error_code iterError;
        for (fs::directory_iterator it(folder, fs::directory_options::skip_permission_denied,
                 iterError), end; !iterError && it != end; it.increment(iterError)) {
            std::error_code entryError;
            if (!it->is_directory(entryError)) continue;
            const fs::path games = it->path() / L"Games.exe";
            std::error_code fileError;
            if (!fs::is_regular_file(games, fileError)) continue;
            auto version = ParseVersion(games);
            if (version.empty()) continue;
            candidates.push_back({ NormalizePath(games), std::move(version) });
        }
    }
    if (!candidates.empty()) {
        SortVersionedDesc(candidates);
        resolved = candidates.front().path;
        return true;
    }
    std::error_code finalError;
    if (fs::is_regular_file(input, finalError) &&
        IsAllowedParentName(input.filename().wstring())) {
        resolved = NormalizePath(input);
        return true;
    }
    return false;
}

static std::vector<fs::path> CollectLauncherCandidates() {
    std::vector<VersionedPath> versioned;
    auto add = [&](const fs::path& path, bool requireVersion) {
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) return;
        auto version = ParseVersion(path);
        if (requireVersion && version.empty()) return;
        versioned.push_back({ NormalizePath(path), std::move(version) });
    };
    for (const auto& root : InstalledLauncherRoots()) {
        add(root / L"Games.exe", false);
        add(root / L"Launcher.exe", false);
        std::error_code dirError;
        for (fs::directory_iterator it(root, fs::directory_options::skip_permission_denied,
                 dirError), end; !dirError && it != end; it.increment(dirError)) {
            std::error_code entryError;
            if (!it->is_directory(entryError)) continue;
            add(it->path() / L"Games.exe", true);
            add(it->path() / L"Launcher.exe", true);
        }
    }
    SortVersionedDesc(versioned);
    std::vector<fs::path> result;
    for (auto& item : versioned) {
        if (!ContainsPath(result, item.path)) result.push_back(std::move(item.path));
    }
    return result;
}

// -------------------------------------------------------------- 游戏路径发现

static bool LooksLikeSystemDir(const std::wstring& name) {
    static const wchar_t* blocked[] = {
        L"Windows", L"$Recycle.Bin", L"System Volume Information", L"Recovery",
        L"PerfLogs", L"Windows.old", L"node_modules", L".git", L"Temp", L"tmp",
        L"Microsoft", L"Packages", L"WinSxS", L"ProgramData",
        L"WindowsApps", L"SystemApps", L"$WinREAgent", L"Config.Msi"};
    for (const auto* blockedName : blocked) {
        if (IEquals(name, blockedName)) return true;
    }
    return false;
}

static void SearchDirectoryForGame(const fs::path& directory, int depth,
    int& budget, std::vector<fs::path>& found) {
    if (depth < 0 || budget <= 0) return;
    std::error_code ec;
    fs::directory_iterator it(directory, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end && budget > 0; it.increment(ec)) {
        --budget;
        const fs::path path = it->path();
        const std::wstring name = path.filename().wstring();
        std::error_code entryError;
        if (it->is_directory(entryError)) {
            if (LooksLikeSystemDir(name)) continue;
            const DWORD attributes = GetFileAttributesW(path.c_str());
            if (attributes != INVALID_FILE_ATTRIBUTES &&
                (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
                continue;
            std::error_code fileError;
            if (fs::is_regular_file(path / L"Endfield.exe", fileError))
                AddUniquePath(found, path / L"Endfield.exe");
            if (depth > 0) SearchDirectoryForGame(path, depth - 1, budget, found);
        } else if (IEquals(name, L"Endfield.exe")) {
            std::error_code fileError;
            if (fs::is_regular_file(path, fileError)) AddUniquePath(found, path);
        }
        if (found.size() >= static_cast<size_t>(kMaxGameCandidates)) return;
    }
}

static fs::path FindGameExecutable() {
    std::vector<fs::path> found;
    int budgetTotal = kBudgetTotal;
    auto scanFrom = [&](const fs::path& start, int depth) {
        if (budgetTotal <= 0 || start.empty() ||
            found.size() >= static_cast<size_t>(kMaxGameCandidates))
            return;
        int budget = std::min(kBudgetPerRoot, budgetTotal);
        const int granted = budget;
        SearchDirectoryForGame(NormalizePath(start), depth, budget, found);
        budgetTotal -= granted - budget;
    };
    auto hasPeGame = [&]() {
        for (const auto& path : found) {
            if (ReadPeInfo(path).isPe) return true;
        }
        return false;
    };
    ForEachUninstallEntry([&](HKEY hive, REGSAM view, const std::wstring& key) -> bool {
        if (budgetTotal <= 0 || found.size() >= static_cast<size_t>(kMaxGameCandidates))
            return false;
        const std::wstring name = RegRead(hive, key.c_str(), L"DisplayName", view);
        if (name.empty()) return true;
        if (!ContainsInsensitive(name, L"endfield") &&
            name.find(L"终末地") == std::wstring::npos)
            return true;
        const std::wstring location = RegRead(hive, key.c_str(), L"InstallLocation", view);
        if (location.empty()) return true;
        const fs::path directory = NormalizePath(location);
        std::error_code ec;
        if (fs::is_regular_file(directory / L"Endfield.exe", ec)) {
            AddUniquePath(found, directory / L"Endfield.exe");
        } else {
            scanFrom(directory, 3);
        }
        return budgetTotal > 0 && found.size() < static_cast<size_t>(kMaxGameCandidates);
    });
    if (!hasPeGame()) {
        std::vector<fs::path> startPoints;
        for (wchar_t drive = L'D'; drive <= L'Z'; ++drive) {
            wchar_t root[4] = { drive, L':', L'\\', L'\0' };
            if (GetDriveTypeW(root) == DRIVE_FIXED) startPoints.emplace_back(root);
        }
        for (const wchar_t* variable : {L"ProgramFiles", L"ProgramFiles(x86)", L"LOCALAPPDATA"}) {
            std::wstring value;
            if (GetEnv(variable, value)) startPoints.emplace_back(value);
        }
        std::wstring systemDrive;
        if (GetEnv(L"SystemDrive", systemDrive)) startPoints.emplace_back(systemDrive + L"\\");
        for (const auto& start : startPoints) {
            scanFrom(start, 3);
            if (hasPeGame()) break;
        }
    }
    struct FoundGame { fs::path path; fs::file_time_type modified; };
    std::vector<FoundGame> games;
    for (const auto& path : found) {
        if (!ReadPeInfo(path).isPe) continue;
        std::error_code ec;
        const auto time = fs::last_write_time(path, ec);
        games.push_back({ path, ec ? fs::file_time_type::min() : time });
    }
    if (games.empty()) return {};
    std::stable_sort(games.begin(), games.end(),
        [](const FoundGame& left, const FoundGame& right) {
            if (left.modified != right.modified) return left.modified > right.modified;
            return left.path < right.path;
        });
    return games.front().path;
}

// ---------------------------------------------------------------- 配置文件

static fs::path g_configPath;

static std::wstring ReadConfig(const wchar_t* key) {
    if (g_configPath.empty()) return {};
    wchar_t buffer[32768]{};
    GetPrivateProfileStringW(L"Launch", key, L"", buffer,
        static_cast<DWORD>(std::size(buffer)), g_configPath.c_str());
    return buffer;
}

static bool WriteConfigFile(const std::wstring& game, const std::wstring& parent) {
    if (g_configPath.empty()) return true;
    std::error_code ec;
    fs::create_directories(g_configPath.parent_path(), ec);
    const fs::path temp = fs::path(g_configPath.wstring() + L"." +
        std::to_wstring(GetCurrentProcessId()) + L".tmp");
    DeleteFileW(temp.c_str());
    bool ok = WritePrivateProfileStringW(L"Launch", L"game", game.c_str(),
        temp.c_str()) != 0;
    if (ok) {
        ok = WritePrivateProfileStringW(L"Launch", L"parent", parent.c_str(),
            temp.c_str()) != 0;
    }
    if (!ok) {
        const DWORD error = GetLastError();
        DeleteFileW(temp.c_str());
        PrintLine(L"[!] 配置写入失败 (Win32 " + std::to_wstring(error) + L")：" +
            g_configPath.wstring());
        return false;
    }
    if (!MoveFileExW(temp.c_str(), g_configPath.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD error = GetLastError();
        DeleteFileW(temp.c_str());
        PrintLine(L"[!] 配置替换失败 (Win32 " + std::to_wstring(error) + L")：" +
            g_configPath.wstring());
        return false;
    }
    return true;
}

static void InitConfig(bool portable) {
    if (!portable) return;
    const auto self = ModulePath();
    if (self.empty()) return;
    g_configPath = self.parent_path() / L"config.ini";
}

// -------------------------------------------------------------- 进程操作封装

using CreateProcessW_Fn = BOOL(WINAPI*)(LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES,
    LPSECURITY_ATTRIBUTES, BOOL, DWORD, LPVOID, LPCWSTR, LPSTARTUPINFOW,
    LPPROCESS_INFORMATION);

// 绕过 Steam overlay 对 kernel32!CreateProcessW 的内联 hook，让隐藏的父进程不被 Steam 捕获。
// 判断依据是 kernelbase!CreateProcessW 自身的首字节：没被 hook 就直连 kernelbase
// （跳过 kernel32 上的转发函数），被 hook 了才退回 kernel32 的正常导出。
static BOOL CreateProcessWithoutOverlayHook(LPCWSTR applicationName,
    LPWSTR commandLine, LPSECURITY_ATTRIBUTES processAttributes,
    LPSECURITY_ATTRIBUTES threadAttributes, BOOL inheritHandles,
    DWORD creationFlags, LPVOID environment, LPCWSTR currentDirectory,
    LPSTARTUPINFOW startupInfo, LPPROCESS_INFORMATION processInformation) {
    if (HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll")) {
        auto createProcess = reinterpret_cast<CreateProcessW_Fn>(
            reinterpret_cast<void*>(GetProcAddress(kernelbase, "CreateProcessW")));
        if (createProcess) {
            const auto bytes = reinterpret_cast<const unsigned char*>(createProcess);
            if (bytes[0] != 0xE9 && !(bytes[0] == 0xFF && bytes[1] == 0x25) &&
                bytes[0] != 0xEB)
                return createProcess(applicationName, commandLine, processAttributes,
                    threadAttributes, inheritHandles, creationFlags, environment,
                    currentDirectory, startupInfo, processInformation);
        }
    }
    return CreateProcessW(applicationName, commandLine, processAttributes,
        threadAttributes, inheritHandles, creationFlags, environment,
        currentDirectory, startupInfo, processInformation);
}

static bool CreateGameProcess(HANDLE parent, const fs::path& game,
    const std::vector<std::wstring>& arguments, DWORD creationFlags,
    PROCESS_INFORMATION& info, std::wstring& error, DWORD& lastError) {
    lastError = 0;
    std::wstring command = CommandLineFor(game, arguments);
    if (!parent) {
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        if (!CreateProcessW(game.c_str(), command.data(), nullptr, nullptr, FALSE,
                creationFlags, nullptr, game.parent_path().c_str(), &startup, &info)) {
            lastError = GetLastError();
            error = WinError(L"创建游戏进程失败", lastError);
            return false;
        }
        return true;
    }
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    if (!size) {
        lastError = GetLastError();
        error = WinError(L"初始化属性列表失败", lastError);
        return false;
    }
    const SIZE_T words = (size + sizeof(std::uintptr_t) - 1) / sizeof(std::uintptr_t);
    std::vector<std::uintptr_t> storage(words);
    auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &size)) {
        lastError = GetLastError();
        error = WinError(L"初始化属性列表失败", lastError);
        return false;
    }
    HANDLE parentHandle = parent;
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_PARENT_PROCESS,
            &parentHandle, sizeof(parentHandle), nullptr, nullptr)) {
        lastError = GetLastError();
        DeleteProcThreadAttributeList(attributes);
        error = WinError(L"设置父进程属性失败", lastError);
        return false;
    }
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESHOWWINDOW;
    startup.StartupInfo.wShowWindow = SW_SHOWNORMAL;
    startup.lpAttributeList = attributes;
    const BOOL created = CreateProcessW(game.c_str(), command.data(),
        nullptr, nullptr, FALSE, creationFlags | EXTENDED_STARTUPINFO_PRESENT,
        nullptr, game.parent_path().c_str(), &startup.StartupInfo, &info);
    lastError = GetLastError();
    DeleteProcThreadAttributeList(attributes);
    if (!created) {
        error = WinError(L"创建游戏进程失败", lastError);
        return false;
    }
    return true;
}

class OfficialParent {
public:
    OfficialParent() = default;
    ~OfficialParent() {
        if (terminateOnDestroy_) Cleanup();
        else Detach();
    }
    OfficialParent(const OfficialParent&) = delete;
    OfficialParent& operator=(const OfficialParent&) = delete;

    bool Start(const fs::path& executable, std::wstring& error) {
        if (process_) { error = L"父进程已经启动过了。"; return false; }
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESHOWWINDOW;
        startup.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION info{};
        std::wstring command = QuoteArg(executable.wstring());
        if (!CreateProcessWithoutOverlayHook(executable.c_str(), command.data(),
                nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW,
                nullptr, executable.parent_path().c_str(), &startup, &info)) {
            error = WinError(L"创建官方启动器父进程失败", GetLastError());
            return false;
        }
        process_.Reset(info.hProcess);
        thread_.Reset(info.hThread);
        terminateOnDestroy_ = true;
        return true;
    }

    bool valid() const { return static_cast<bool>(process_); }
    HANDLE handle() const { return process_.get(); }
    void SetTerminateOnDestroy(bool value) { terminateOnDestroy_ = value; }

    void Cleanup() {
        if (process_) {
            if (WaitForSingleObject(process_.get(), 0) == WAIT_TIMEOUT)
                TerminateProcess(process_.get(), 0);
            WaitForSingleObject(process_.get(), 5000);
            process_.Reset();
        }
        thread_.Reset();
    }

    void Detach() {
        process_.Reset();
        thread_.Reset();
    }

private:
    UniqueHandle process_;
    UniqueHandle thread_;
    bool terminateOnDestroy_ = true;
};

// ------------------------------------------------------------ 远程线程注入

static void* RemoteModuleBaseOnce(DWORD processId, const wchar_t* moduleName) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
        processId);
    if (snapshot == INVALID_HANDLE_VALUE) return nullptr;
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    void* base = nullptr;
    if (Module32FirstW(snapshot, &entry)) {
        do {
            if (IEquals(entry.szModule, moduleName)) { base = entry.modBaseAddr; break; }
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return base;
}

static void* RemoteModuleBase(DWORD processId, const wchar_t* moduleName,
    HANDLE cancelProcess, DWORD timeoutMs) {
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    for (;;) {
        if (cancelProcess && WaitForSingleObject(cancelProcess, 0) == WAIT_OBJECT_0)
            return nullptr;
        if (void* base = RemoteModuleBaseOnce(processId, moduleName)) return base;
        if (GetTickCount64() >= deadline) return nullptr;
        Sleep(kModulePollMs);
    }
}

static bool CheckArchitecture(HANDLE process, std::wstring& error) {
    BOOL targetWow64 = FALSE, selfWow64 = FALSE;
    if (!IsWow64Process(process, &targetWow64) ||
        !IsWow64Process(GetCurrentProcess(), &selfWow64)) {
        error = WinError(L"检测进程位数失败", GetLastError());
        return false;
    }
    if (targetWow64 != selfWow64) {
        error = L"目标进程与本程序位数不一致（32/64 位），无法注入 DLL。";
        return false;
    }
    return true;
}

static bool InjectLibrary(HANDLE process, DWORD processId, const fs::path& dll,
    std::wstring& error) {
    const std::wstring path = dll.wstring();
    const SIZE_T bytes = (path.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes,
        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) {
        error = WinError(L"在目标进程中分配内存失败", GetLastError());
        return false;
    }
    bool ok = WriteProcessMemory(process, remote, path.c_str(), bytes, nullptr) != FALSE;
    bool freeRemote = true;
    if (ok) {
        HMODULE localKernel32 = GetModuleHandleW(L"kernel32.dll");
        auto localLoadLibrary = localKernel32 ? reinterpret_cast<BYTE*>(
            GetProcAddress(localKernel32, "LoadLibraryW")) : nullptr;
        auto remoteKernel32 = static_cast<BYTE*>(
            RemoteModuleBase(processId, L"kernel32.dll", process, 5000));
        if (!localLoadLibrary || !remoteKernel32) {
            error = std::wstring(L"无法定位 LoadLibraryW（本进程 kernel32=") +
                (localLoadLibrary ? L"ok" : L"失败") + L"，目标进程 kernel32=" +
                (remoteKernel32 ? L"ok" : L"失败") + L"）";
            ok = false;
        } else {
            auto remoteLoadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(
                remoteKernel32 + (localLoadLibrary - reinterpret_cast<BYTE*>(localKernel32)));
            HANDLE thread = CreateRemoteThread(process, nullptr, 0, remoteLoadLibrary,
                remote, 0, nullptr);
            if (!thread) {
                error = WinError(L"创建远程线程失败", GetLastError());
                ok = false;
            } else {
                const DWORD wait = WaitForSingleObject(thread, kInjectWaitTimeoutMs);
                DWORD exitCode = 0;
                BOOL gotExit = FALSE;
                DWORD waitError = 0;
                if (wait == WAIT_OBJECT_0) {
                    gotExit = GetExitCodeThread(thread, &exitCode);
                    if (!gotExit) waitError = GetLastError();
                } else if (wait == WAIT_FAILED) {
                    waitError = GetLastError();
                }
                CloseHandle(thread);
                if (wait == WAIT_TIMEOUT) {
                    error = L"注入线程等待超时（DLL 可能仍在加载）；为避免破坏目标进程，保留远程内存。";
                    ok = false;
                    freeRemote = false;
                } else if (wait == WAIT_FAILED) {
                    error = WinError(L"等待注入线程失败", waitError);
                    ok = false;
                } else if (!gotExit) {
                    error = WinError(L"读取注入线程退出码失败", waitError);
                    ok = false;
                } else if (exitCode == 0) {
                    error = L"目标进程 LoadLibraryW 返回失败（DLL 可能不兼容或路径不可访问）。";
                    ok = false;
                }
            }
        }
    } else {
        error = WinError(L"写入远程内存失败", GetLastError());
    }
    if (freeRemote) VirtualFreeEx(process, remote, 0, MEM_RELEASE);
    return ok;
}

// ------------------------------------------------------------------ 选项解析

struct Options {
    fs::path game;
    fs::path parent;
    fs::path injectDll;
    std::vector<std::wstring> gameArguments;
    bool noParent = false;
    bool dryRun = false;
    bool diagnose = false;
    bool steam = false;
    bool noWait = false;
    bool force = false;
    bool help = false;
    bool config = false;
    DWORD injectTimeoutMs = 90000;
};

static void PrintUsage() {
    PrintLine(L"EndfieldQuickLaunch - 免启动器快速启动器");
    PrintLine();
    PrintLine(L"用法: EndfieldQuickLaunch.exe [选项] [-- 游戏参数...]");
    PrintLine();
    PrintLine(L"  --game <路径>      Endfield.exe 完整路径（缺省自动查找/读取配置）");
    PrintLine(L"  --parent <路径>    官方启动器 Games.exe 路径（缺省自动查找）");
    PrintLine(L"  --no-parent        不伪造父进程，直接启动（仅适用于不校验的版本）");
    PrintLine(L"  --inject <dll>     启动后向游戏注入指定 DLL（可选）");
    PrintLine(L"  --inject-timeout <毫秒>  等待 GameAssembly.dll 的最长时间，默认 90000");
    PrintLine(L"  --config           读写 exe 同目录的 config.ini，缓存游戏/启动器路径");
    PrintLine(L"  --debug            把本次输出写到 exe 同目录的 last-run.log");
    PrintLine(L"  --steam            设置 Steam 环境变量（覆盖层需自行处理）");
    PrintLine(L"  --diagnose         只诊断：列出找到的启动器、签名、游戏路径，不启动");
    PrintLine(L"  --dry-run          打印将要执行的命令行，不实际启动");
    PrintLine(L"  --no-wait          启动后立即返回，不等游戏退出");
    PrintLine(L"  --force            即使签名验证失败也继续");
    PrintLine(L"  -h, --help         显示本帮助");
    PrintLine();
    PrintLine(L"示例:");
    PrintLine(L"  EndfieldQuickLaunch.exe");
    PrintLine(L"  EndfieldQuickLaunch.exe --game \"D:\\Games\\Endfield\\Endfield.exe\"");
    PrintLine(L"  EndfieldQuickLaunch.exe --dry-run");
    PrintLine();
    PrintLine(L"默认不写任何文件；--debug 生成 last-run.log，--config 生成 config.ini，"
              L"都放在 exe 同目录。");
}

static bool ParseOptions(int argc, wchar_t** argv, Options& options,
    std::wstring& error) {
    bool gameArguments = false;
    for (int index = 1; index < argc; ++index) {
        const std::wstring option = argv[index];
        if (gameArguments) { options.gameArguments.push_back(option); continue; }
        if (option == L"--") { gameArguments = true; continue; }
        if (option == L"--game" || option == L"--parent" || option == L"--inject" ||
            option == L"--inject-timeout") {
            if (index + 1 >= argc) { error = L"参数 " + option + L" 缺少取值。"; return false; }
            const std::wstring value = argv[++index];
            if (value.empty()) { error = L"参数 " + option + L" 的取值为空。"; return false; }
            if (option == L"--game") {
                options.game = value;
            } else if (option == L"--parent") {
                options.parent = value;
            } else if (option == L"--inject") {
                options.injectDll = value;
            } else {
                unsigned long long ms = 0;
                if (!ParseUnsigned(value, ms) || ms > 3600000ull) {
                    error = L"--inject-timeout 需要 0..3600000 的整数（毫秒），收到: " + value;
                    return false;
                }
                options.injectTimeoutMs = static_cast<DWORD>(ms);
            }
            continue;
        }
        if (option == L"--no-parent" || option == L"--direct-launch") options.noParent = true;
        else if (option == L"--steam") options.steam = true;
        else if (option == L"--dry-run") options.dryRun = true;
        else if (option == L"--diagnose") options.diagnose = true;
        else if (option == L"--no-wait") options.noWait = true;
        else if (option == L"--force") options.force = true;
        else if (option == L"--config") options.config = true;
        else if (option == L"--debug") continue;
        else if (option == L"-h" || option == L"--help" || option == L"/?") options.help = true;
        else { error = L"未知参数: " + option; return false; }
    }
    return true;
}

static bool PreScanDebug(int argc, wchar_t** argv) {
    if (!argv) return false;
    for (int index = 1; index < argc; ++index) {
        const std::wstring argument = argv[index];
        if (argument == L"--") break;
        if (argument == L"--debug") return true;
        if (argument == L"--game" || argument == L"--parent" ||
            argument == L"--inject" || argument == L"--inject-timeout")
            ++index;
    }
    return false;
}

// ------------------------------------------------------- --no-wait 的看护进程

static HANDLE g_activeParentHandle = nullptr;
static bool g_gameResumed = false;

static BOOL WINAPI ConsoleCtrlHandler(DWORD type) {
    if (!g_gameResumed && g_activeParentHandle &&
        (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT ||
         type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT ||
         type == CTRL_SHUTDOWN_EVENT)) {
        TerminateProcess(g_activeParentHandle, 0);
    }
    return FALSE;
}

static bool IsAllowedParentProcess(HANDLE process) {
    wchar_t path[32768]{};
    DWORD size = static_cast<DWORD>(std::size(path));
    if (!QueryFullProcessImageNameW(process, 0, path, &size)) return false;
    return IsAllowedParentName(fs::path(std::wstring(path, size)).filename().wstring());
}

static bool SpawnKeeper(DWORD parentPid, DWORD gamePid) {
    const auto self = ModulePath();
    if (self.empty()) return false;
    const std::wstring command = CommandLineFor(self,
        { L"--keeper", std::to_wstring(parentPid), std::to_wstring(gamePid) });
    for (int attempt = 0; attempt < 3; ++attempt) {
        std::wstring mutableCommand = command;
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION info{};
        if (CreateProcessW(self.c_str(), mutableCommand.data(), nullptr, nullptr, FALSE,
                DETACHED_PROCESS | CREATE_UNICODE_ENVIRONMENT, nullptr,
                self.parent_path().c_str(), &startup, &info)) {
            CloseHandle(info.hThread);
            CloseHandle(info.hProcess);
            return true;
        }
        Sleep(50);
    }
    return false;
}

static int RunKeeper(DWORD parentPid, DWORD gamePid) {
    if (!parentPid || !gamePid) return 0;
    UniqueHandle game;
    for (int attempt = 0; attempt < 20; ++attempt) {
        game.Reset(OpenProcess(SYNCHRONIZE, FALSE, gamePid));
        if (game) break;
        if (GetLastError() == ERROR_INVALID_PARAMETER) {
            UniqueHandle parent(OpenProcess(
                PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE,
                FALSE, parentPid));
            if (parent && IsAllowedParentProcess(parent.get())) {
                if (WaitForSingleObject(parent.get(), 0) == WAIT_TIMEOUT)
                    TerminateProcess(parent.get(), 0);
            }
            return 0;
        }
        Sleep(50);
    }
    if (!game) return 0;
    UniqueHandle parent(OpenProcess(
        PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE,
        FALSE, parentPid));
    if (!parent || !IsAllowedParentProcess(parent.get())) return 0;
    if (WaitForSingleObject(game.get(), INFINITE) != WAIT_OBJECT_0) return 0;
    if (WaitForSingleObject(parent.get(), 0) == WAIT_TIMEOUT)
        TerminateProcess(parent.get(), 0);
    return 0;
}

// ---------------------------------------------------------------------- main

static int RunMain(int argc, wchar_t** argv) {
    Options options;
    std::wstring error;
    if (!ParseOptions(argc, argv, options, error)) {
        PrintLine(L"[错误] " + error);
        PrintLine();
        PrintUsage();
        return 2;
    }
    if (options.help) { PrintUsage(); return 0; }

    InitConfig(options.config);
    const std::wstring configuredGame = ReadConfig(L"game");
    const std::wstring configuredParent = ReadConfig(L"parent");

    PrintLine(L"=== Endfield Quick Launch ===");
    PrintLine(std::wstring(L"当前权限: ") + (IsElevated() ? L"管理员" : L"普通用户"));
    if (!g_configPath.empty()) PrintLine(L"配置文件: " + g_configPath.wstring());
    if (g_debugLog) {
        const auto self = ModulePath();
        if (!self.empty()) PrintLine(L"日志文件: " + (self.parent_path() / L"last-run.log").wstring());
    }
    PrintLine();

    // ---- 1. 找游戏
    fs::path game = options.game;
    if (game.empty() && !configuredGame.empty()) game = configuredGame;
    if (game.empty()) {
        PrintLine(L"[*] 未指定 --game，正在自动查找 Endfield.exe ...");
        game = FindGameExecutable();
        if (game.empty()) {
            PrintLine(L"[错误] 没有自动找到 Endfield.exe。");
            PrintLine(L"       请用 --game 指定，例如：");
            PrintLine(L"       EndfieldQuickLaunch.exe --game \"D:\\Games\\Endfield\\Endfield.exe\"");
            return 3;
        }
        PrintLine(L"[+] 自动找到: " + game.wstring());
    }
    std::error_code gameError;
    if (!fs::is_regular_file(game, gameError)) {
        PrintLine(L"[错误] 游戏文件不存在: " + game.wstring());
        return 3;
    }
    if (!IEquals(game.filename().wstring(), L"Endfield.exe")) {
        PrintLine(L"[错误] --game 必须指向 Endfield.exe，当前是: " + game.filename().wstring());
        return 2;
    }
    game = NormalizePath(game);
    if (!IsPeImage(game)) {
        PrintLine(L"[错误] 游戏文件不是有效的 PE 映像: " + game.wstring());
        return 3;
    }

    // ---- 2. 找官方启动器
    fs::path parentPath;
    if (options.noParent) {
        PrintLine(L"[*] --no-parent：跳过官方启动器父进程（直启模式）");
    } else {
        bool needAutoScan = true;
        if (!options.parent.empty()) {
            parentPath = options.parent;
            needAutoScan = false;
        } else if (!configuredParent.empty()) {
            parentPath = configuredParent;
            needAutoScan = false;
        }
        if (!needAutoScan) {
            const bool explicitParent = !options.parent.empty();
            fs::path resolved;
            bool resolvedOk = ResolveToGamesCore(parentPath, resolved);
            if (resolvedOk) {
                resolved = NormalizePath(resolved);
                resolvedOk = IsAllowedParentName(resolved.filename().wstring()) &&
                    IsPeImage(resolved);
            }
            if (!resolvedOk) {
                if (explicitParent) {
                    PrintLine(L"[错误] 无法从指定路径解析出有效的 Games.exe: " +
                        parentPath.wstring());
                    return 6;
                }
                PrintLine(L"[!] 配置中的父进程路径不可用，重新自动扫描: " +
                    parentPath.wstring());
                parentPath.clear();
                needAutoScan = true;
            } else {
                parentPath = resolved;
                PrintLine(L"[+] 使用指定的官方启动器: " + parentPath.wstring());
                const TrustResult trust = VerifyAuthenticode(parentPath);
                PrintTrustResult(trust, options.force);
                if (!trust.valid() && !options.force) return 6;
            }
        }
        if (needAutoScan) {
            PrintLine(L"[*] 正在扫描本机官方启动器 ...");
            const std::vector<fs::path> launcherCandidates = CollectLauncherCandidates();
            std::vector<TrustResult> trusts(launcherCandidates.size());
            std::vector<bool> verified(launcherCandidates.size(), false);
            auto ensureTrust = [&](size_t index) -> const TrustResult& {
                if (!verified[index]) {
                    trusts[index] = VerifyAuthenticode(launcherCandidates[index]);
                    verified[index] = true;
                }
                return trusts[index];
            };
            if (options.diagnose) {
                if (launcherCandidates.empty()) PrintLine(L"    （没有找到任何候选）");
                for (size_t index = 0; index < launcherCandidates.size(); ++index) {
                    const TrustResult& trust = ensureTrust(index);
                    PrintLine(L"    - " + launcherCandidates[index].wstring());
                    PrintLine(std::wstring(L"        签名: ") +
                        (trust.valid() ? L"有效" :
                         (trust.trusted ? L"签名有效但签名者不符" : L"无效")) +
                        (trust.signer.empty() ? L"" : L" / " + trust.signer) +
                        L"  (status=" + StatusHex(trust.status) + L")");
                }
            }
            size_t chosen = launcherCandidates.size();
            size_t firstPe = launcherCandidates.size();
            for (size_t index = 0; index < launcherCandidates.size(); ++index) {
                if (!IsPeImage(launcherCandidates[index])) continue;
                if (firstPe == launcherCandidates.size()) firstPe = index;
                const TrustResult& trust = ensureTrust(index);
                if (trust.valid() || options.force) { chosen = index; break; }
            }
            if (chosen == launcherCandidates.size()) {
                if (firstPe != launcherCandidates.size()) {
                    PrintLine(L"[!] 所有候选的签名都不可用 (" +
                        StatusHex(trusts[firstPe].status) + L")");
                    PrintLine(L"    正式的游戏父进程校验会失败。加 --force 可强行继续。");
                } else if (launcherCandidates.empty()) {
                    PrintLine(L"[错误] 没有找到官方启动器 Games.exe。");
                    PrintLine(L"       请确认已安装鹰角/GRYPHLINK 启动器，或用 --parent 指定，");
                    PrintLine(L"       或加 --no-parent 直接启动（若该版本不做父进程校验）。");
                } else {
                    PrintLine(L"[错误] 找到的候选都不是 PE 映像，可能已损坏。");
                }
                return 6;
            }
            parentPath = launcherCandidates[chosen];
            PrintLine(L"[+] 选中官方启动器: " + parentPath.wstring());
            PrintTrustResult(trusts[chosen], options.force);
        }
    }
    if (!options.dryRun && !options.diagnose && !g_configPath.empty()) {
        WriteConfigFile(game.wstring(), options.noParent ? configuredParent : parentPath.wstring());
    }

    // ---- 3. 诊断模式
    if (options.diagnose) {
        PrintLine();
        PrintLine(L"--- 诊断结果 ---");
        PrintLine(L"游戏:   " + game.wstring());
        PrintLine(L"父进程: " + (options.noParent ? std::wstring(L"(直启，无父进程)") : parentPath.wstring()));
        PrintLine(L"注入:   " + (options.injectDll.empty() ? std::wstring(L"(无)") : options.injectDll.wstring()));
        PrintLine(L"Steam:  " + std::wstring(options.steam ? L"启用" : L"关闭"));
        return 0;
    }

    // ---- 4. dry-run
    if (options.dryRun) {
        PrintLine();
        PrintLine(L"--- 将要执行 ---");
        PrintLine(L"1. 以 CREATE_SUSPENDED|CREATE_NO_WINDOW|SW_HIDE 启动:");
        PrintLine(L"   " + (options.noParent ? std::wstring(L"(跳过)") : parentPath.wstring()));
        PrintLine(L"2. 以该暂停进程为父进程启动:");
        PrintLine(L"   " + CommandLineFor(game, options.gameArguments));
        PrintLine(L"   工作目录: " + game.parent_path().wstring());
        PrintLine(L"3. 恢复游戏主线程，等待退出，然后清理父进程。");
        return 0;
    }

    // ---- 5. 启动
    if (options.steam) {
        const BOOL overlay = SetEnvironmentVariableW(L"SteamOverlayGameId", L"4732690");
        const BOOL app = SetEnvironmentVariableW(L"SteamAppId", L"4732690");
        const BOOL gameId = SetEnvironmentVariableW(L"SteamGameId", L"4732690");
        if (overlay && app && gameId) {
            PrintLine(L"[*] 已设置 Steam 环境变量 (AppID 4732690)");
        } else {
            PrintLine(L"[!] 设置 Steam 环境变量失败 (Win32 " +
                std::to_wstring(GetLastError()) + L")");
        }
    }
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
    OfficialParent parent;
    if (!options.noParent) {
        if (!parent.Start(parentPath, error)) {
            PrintLine(L"[错误] " + error);
            return 6;
        }
        g_activeParentHandle = parent.handle();
        PrintLine(L"[+] 已创建隐藏的官方启动器父进程 (PID " +
            std::to_wstring(GetProcessId(parent.handle())) + L")");
    }

    PROCESS_INFORMATION gameInfo{};
    DWORD creationFlags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT;
    if (!options.noParent && PeSubsystem(game) == IMAGE_SUBSYSTEM_WINDOWS_CUI)
        creationFlags |= CREATE_NEW_CONSOLE;
    DWORD createError = 0;
    if (!CreateGameProcess(options.noParent ? nullptr : parent.handle(), game,
            options.gameArguments, creationFlags, gameInfo, error, createError)) {
        PrintLine(L"[错误] " + error);
        if (createError == ERROR_ELEVATION_REQUIRED)
            PrintLine(L"       游戏要求管理员权限，请以管理员身份运行本程序重试。");
        else
            PrintLine(L"       若提示拒绝访问/需要提升，请以管理员身份运行本程序重试。");
        return 4;
    }
    UniqueHandle gameProcess(gameInfo.hProcess);
    UniqueHandle gameThread(gameInfo.hThread);
    PrintLine(L"[+] 已创建游戏进程 (PID " + std::to_wstring(gameInfo.dwProcessId) + L")");
    if (ResumeThread(gameThread.get()) == static_cast<DWORD>(-1)) {
        const DWORD resumeError = GetLastError();
        PrintLine(L"[错误] " + WinError(L"恢复游戏主线程失败", resumeError));
        TerminateProcess(gameProcess.get(), 0);
        return 5;
    }
    gameThread.Reset();
    g_gameResumed = true;
    if (!options.noParent) parent.SetTerminateOnDestroy(false);
    PrintLine(L"[+] 游戏已启动");

    bool keeperStarted = false;
    if (!options.noParent && parent.valid()) {
        keeperStarted = SpawnKeeper(GetProcessId(parent.handle()), gameInfo.dwProcessId);
        if (keeperStarted) {
            g_activeParentHandle = nullptr;
            if (options.noWait) PrintLine(L"[+] 已启动看护进程，游戏退出后自动清理隐藏父进程");
        } else {
            PrintLine(L"[!] 看护进程创建失败" +
                std::wstring(options.noWait ? L"，隐藏父进程可能残留到重启"
                                           : L"，将由本进程在游戏退出后清理"));
        }
    }

    // ---- 6. 可选注入
    if (!options.injectDll.empty()) {
        std::error_code injectError;
        fs::path injectPath = fs::absolute(options.injectDll, injectError);
        if (!injectError) injectPath = injectPath.lexically_normal();
        std::error_code injectStat;
        if (injectError || !fs::is_regular_file(injectPath, injectStat)) {
            PrintLine(L"[!] 注入目标不可用，跳过: " + options.injectDll.wstring());
        } else {
            std::wstring archError;
            if (!CheckArchitecture(gameProcess.get(), archError)) {
                PrintLine(L"[!] 注入失败: " + archError);
            } else {
                bool alive = WaitForSingleObject(gameProcess.get(), 0) != WAIT_OBJECT_0;
                if (!alive) {
                    PrintLine(L"[!] 游戏进程已退出，跳过注入。");
                } else {
                    if (options.injectTimeoutMs > 0) {
                        PrintLine(L"[*] 等待 GameAssembly.dll 就绪后注入 ...");
                        if (!RemoteModuleBase(gameInfo.dwProcessId, L"GameAssembly.dll",
                                gameProcess.get(), options.injectTimeoutMs)) {
                            if (WaitForSingleObject(gameProcess.get(), 0) == WAIT_OBJECT_0) {
                                alive = false;
                                PrintLine(L"[!] 游戏进程已退出，跳过注入。");
                            } else {
                                PrintLine(L"[!] 等待 GameAssembly.dll 超时，仍然尝试注入。");
                            }
                        }
                    }
                    if (alive) {
                        if (options.injectTimeoutMs > 0) Sleep(kInjectSettleMs);
                        if (InjectLibrary(gameProcess.get(), gameInfo.dwProcessId,
                                injectPath, error))
                            PrintLine(L"[+] 注入完成: " + injectPath.filename().wstring());
                        else
                            PrintLine(L"[!] 注入失败: " + error);
                    }
                }
            }
        }
    }

    if (options.noWait) {
        PrintLine(L"[*] --no-wait：不等待游戏退出。");
        if (!options.noParent && parent.valid()) parent.Detach();
        g_activeParentHandle = nullptr;
        return 0;
    }

    PrintLine(L"[*] 等待游戏退出 ...");
    const DWORD waitResult = WaitForSingleObject(gameProcess.get(), INFINITE);
    if (waitResult != WAIT_OBJECT_0) {
        const DWORD waitError = GetLastError();
        PrintLine(L"[!] 等待游戏退出失败: " + WinError(L"等待游戏进程失败", waitError));
        if (!options.noParent) parent.Cleanup();
        g_activeParentHandle = nullptr;
        return 1;
    }
    DWORD exitCode = 0;
    if (GetExitCodeProcess(gameProcess.get(), &exitCode)) {
        PrintLine(L"[+] 游戏已退出，退出码 " + std::to_wstring(exitCode));
    } else {
        PrintLine(L"[!] 读取游戏退出码失败: " + WinError(L"GetExitCodeProcess", GetLastError()));
    }
    if (!options.noParent) {
        parent.Cleanup();
        PrintLine(L"[+] 已清理隐藏的官方启动器父进程");
    }
    g_activeParentHandle = nullptr;
    return 0;
}

}  // namespace

// ------------------------------------------------------------------ 程序入口
#ifndef EQL_UNIT_TEST
int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc == 4 && std::wstring(argv[1]) == L"--keeper") {
        DWORD parentPid = 0, gamePid = 0;
        int code = 0;
        if (ParsePid(argv[2], parentPid) && ParsePid(argv[3], gamePid))
            code = RunKeeper(parentPid, gamePid);
        LocalFree(argv);
        return code;
    }
    g_debugLog = PreScanDebug(argc, argv);
    InitOutput();
    int code = 1;
    if (!argv) {
        PrintLine(L"[错误] 无法解析命令行。");
        code = 2;
    } else {
        try {
            code = RunMain(argc, argv);
        } catch (...) {
            PrintLine(L"[错误] 程序遇到未预期的异常，已中止。");
            code = 1;
        }
        LocalFree(argv);
    }
    return Finish(code);
}
#endif
