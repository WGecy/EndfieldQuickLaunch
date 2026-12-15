// test/unit.cpp
//
// 单元测试：直接包含 src/main.cpp（定义 EQL_UNIT_TEST 以排除 wWinMain），
// 覆盖参数解析、版本比较、路径解析、PE 头解析、配置原子写入等纯逻辑。
// 不启动游戏、不访问注册表、不需要管理员权限。

#define EQL_UNIT_TEST
#include "../src/main.cpp"

namespace {

int g_failures = 0;

void Check(bool condition, const wchar_t* name) {
    if (!condition) {
        std::fwprintf(stderr, L"FAIL: %ls\n", name);
        ++g_failures;
    }
}

bool ParseArgs(const std::vector<std::wstring>& args, Options& options, std::wstring& error) {
    std::vector<std::wstring> storage = args;
    std::vector<wchar_t*> argv;
    argv.reserve(storage.size());
    for (auto& arg : storage) argv.push_back(arg.data());
    return ParseOptions(static_cast<int>(argv.size()), argv.data(), options, error);
}

bool PreScanArgs(const std::vector<std::wstring>& args) {
    std::vector<std::wstring> storage = args;
    std::vector<wchar_t*> argv;
    argv.reserve(storage.size());
    for (auto& arg : storage) argv.push_back(arg.data());
    return PreScanDebug(static_cast<int>(argv.size()), argv.data());
}

void Touch(const fs::path& path) {
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"wb") == 0 && file) fclose(file);
}

void TestQuoteArg() {
    Check(QuoteArg(L"abc") == L"\"abc\"", L"QuoteArg plain");
    Check(QuoteArg(L"a b") == L"\"a b\"", L"QuoteArg space");
    Check(QuoteArg(L"a\\") == L"\"a\\\\\"", L"QuoteArg trailing slash");
    Check(CommandLineFor(fs::path(L"C:\\Program Files\\x.exe"), { L"a b", L"c" }) ==
          L"\"C:\\Program Files\\x.exe\" \"a b\" \"c\"",
          L"CommandLineFor");
}

void TestVersionParsing() {
    const auto version = ParseVersion(fs::path(L"C:\\x\\1.6.0\\Games.exe"));
    Check(version == std::vector<unsigned long>({ 1, 6, 0 }), L"ParseVersion 1.6.0");
    Check(ParseVersion(fs::path(L"C:\\x\\1..2\\Games.exe")).empty(), L"ParseVersion empty part");
    Check(ParseVersion(fs::path(L"C:\\x\\1.\\Games.exe")).empty(), L"ParseVersion trailing dot");
    Check(ParseVersion(fs::path(L"C:\\x\\abc\\Games.exe")).empty(), L"ParseVersion non-numeric");
    Check(ParseVersion(fs::path(L"C:\\x\\1.6.0-beta\\Games.exe")).empty(), L"ParseVersion suffix");
    Check(ParseVersionName(L"1.10") > ParseVersionName(L"1.9"), L"Version 1.10 > 1.9");
    Check(ParseVersionName(L"1.6") < ParseVersionName(L"1.6.0"), L"Version 1.6 < 1.6.0");
}

void TestOptions() {
    Options options;
    std::wstring error;
    Check(ParseArgs({ L"prog", L"--inject-timeout", L"0" }, options, error) &&
          options.injectTimeoutMs == 0, L"timeout 0");
    Check(ParseArgs({ L"prog", L"--inject-timeout", L"3600000" }, options, error) &&
          options.injectTimeoutMs == 3600000, L"timeout max");
    Check(!ParseArgs({ L"prog", L"--inject-timeout", L"3600001" }, options, error),
          L"timeout too large");
    Check(!ParseArgs({ L"prog", L"--inject-timeout", L"abc" }, options, error),
          L"timeout non-numeric");
    Check(!ParseArgs({ L"prog", L"--inject-timeout", L" 5" }, options, error),
          L"timeout whitespace");
    Check(!ParseArgs({ L"prog", L"--game", L"" }, options, error), L"empty value");
    Check(!ParseArgs({ L"prog", L"--unknown" }, options, error), L"unknown option");
    Options parsed;
    Check(ParseArgs({ L"prog", L"--game", L"D:\\x\\Endfield.exe", L"--no-wait",
                      L"--", L"--foo", L"bar" }, parsed, error) &&
          parsed.noWait && parsed.gameArguments.size() == 2 &&
          parsed.gameArguments[0] == L"--foo" && parsed.gameArguments[1] == L"bar",
          L"game arguments after --");
    Options debugOptions;
    Check(ParseArgs({ L"prog", L"--debug" }, debugOptions, error), L"accept --debug");
    Check(PreScanArgs({ L"prog", L"--debug", L"--game", L"x" }), L"prescan debug");
    Check(!PreScanArgs({ L"prog", L"--game", L"--debug" }), L"prescan skips option value");
    Check(!PreScanArgs({ L"prog", L"--", L"--debug" }), L"prescan stops at --");
}

void TestPidAndSigner() {
    DWORD pid = 0;
    Check(ParsePid(L"123", pid) && pid == 123, L"ParsePid normal");
    Check(!ParsePid(L"0", pid), L"ParsePid zero");
    Check(!ParsePid(L"-1", pid), L"ParsePid negative");
    Check(!ParsePid(L"abc", pid), L"ParsePid non-numeric");
    Check(ParsePid(L"4294967295", pid) && pid == 0xFFFFFFFFu, L"ParsePid max");
    Check(!ParsePid(L"4294967296", pid), L"ParsePid overflow");
    Check(IsExpectedSigner(L"Shanghai Hypergryph Network Technology Co., Ltd."), L"signer Hypergryph");
    Check(IsExpectedSigner(L"上海鹰角网络科技有限公司"), L"signer Chinese");
    Check(!IsExpectedSigner(L"Contoso Ltd."), L"signer unrelated");
    Check(!IsExpectedSigner(L""), L"signer empty");
}

void TestPeInfo() {
    const PeInfo self = ReadPeInfo(ModulePath());
    Check(self.isPe, L"ReadPeInfo self is PE");
    Check(self.subsystem == IMAGE_SUBSYSTEM_WINDOWS_CUI, L"ReadPeInfo self subsystem");
    std::error_code ec;
    const fs::path missing = fs::temp_directory_path(ec) / L"eql_missing_pe_file.exe";
    Check(!ReadPeInfo(missing).isPe, L"ReadPeInfo missing");
}

void TestResolveAndConfig() {
    std::error_code ec;
    const fs::path base = fs::temp_directory_path(ec) /
        (L"eql_unit_" + std::to_wstring(GetCurrentProcessId()));
    fs::remove_all(base, ec);
    fs::create_directories(base / L"1.6.0", ec);
    fs::create_directories(base / L"1.9.0", ec);
    fs::create_directories(base / L"other", ec);
    Touch(base / L"1.6.0" / L"Games.exe");
    Touch(base / L"1.9.0" / L"Games.exe");
    Touch(base / L"other" / L"Games.exe");
    fs::path resolved;
    Check(ResolveToGamesCore(base, resolved) &&
          IEquals(resolved.filename().wstring(), L"Games.exe") &&
          resolved.parent_path().filename().wstring() == L"1.9.0",
          L"ResolveToGamesCore highest version");

    const fs::path single = base / L"single";
    fs::create_directories(single, ec);
    Touch(single / L"other.exe");
    fs::path rejected;
    Check(!ResolveToGamesCore(single / L"other.exe", rejected),
          L"ResolveToGamesCore reject non-parent executable");
    Touch(single / L"Launcher.exe");
    Check(ResolveToGamesCore(single / L"Launcher.exe", rejected) &&
          IEquals(rejected.filename().wstring(), L"Launcher.exe"),
          L"ResolveToGamesCore allow Launcher fallback");

    g_configPath = base / L"config.ini";
    Check(WriteConfigFile(L"D:\\Games\\Endfield\\Endfield.exe",
                          L"C:\\Program Files\\Hypergryph Launcher\\1.6.0\\Games.exe"),
          L"WriteConfigFile atomic");
    Check(ReadConfig(L"game") == L"D:\\Games\\Endfield\\Endfield.exe", L"ReadConfig game");
    Check(ReadConfig(L"parent") ==
          L"C:\\Program Files\\Hypergryph Launcher\\1.6.0\\Games.exe", L"ReadConfig parent");
    g_configPath.clear();
    fs::remove_all(base, ec);
}

}  // namespace

int wmain() {
    TestQuoteArg();
    TestVersionParsing();
    TestOptions();
    TestPidAndSigner();
    TestPeInfo();
    TestResolveAndConfig();
    if (g_failures == 0) {
        std::fwprintf(stdout, L"All unit tests passed.\n");
        return 0;
    }
    std::fwprintf(stderr, L"%d unit test(s) failed.\n", g_failures);
    return 1;
}
