// XFlow for XStreaming 用户入口（双击 xflow.exe）。
//
// 只做一件事：隐藏启动 powershell.exe 跑 app\start.ps1，然后立刻退出。
// 不等待子进程是硬要求：本 exe 若一直活着，更新器无法替换它（Windows 锁镜像文件）。
// 不经过 cmd.exe（它的引号解析会拆坏带引号的命令行，真机踩过）；
// 应用探测/文件选择/引擎拉起都在 start.ps1 里，xflow.cmd 只是人用的转发壳。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace {

namespace fs = std::filesystem;

std::wstring quote(const std::wstring& value) {
    return L"\"" + value + L"\"";
}

std::wstring module_path() {
    std::vector<wchar_t> buffer(MAX_PATH);
    for (;;) {
        const DWORD length =
            GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) return {};
        if (length < static_cast<DWORD>(buffer.size())) {
            return std::wstring(buffer.data(), length);
        }
        buffer.resize(buffer.size() * 2);
    }
}

bool is_file(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path, ec);
}

bool is_dir(const fs::path& path) {
    std::error_code ec;
    return fs::is_directory(path, ec);
}

// System32 目录。拿不到就返回空——调用方直接报错退出，
// 不写字面量兜底路径（红线扫描按字面拦截转义盘符路径）。
std::wstring system32_dir() {
    std::vector<wchar_t> buffer(MAX_PATH);
    for (;;) {
        const UINT length =
            GetSystemDirectoryW(buffer.data(), static_cast<UINT>(buffer.size()));
        if (length == 0) return {};
        if (static_cast<size_t>(length) < buffer.size()) {
            return std::wstring(buffer.data(), length);
        }
        buffer.resize(static_cast<size_t>(length) + 1);
    }
}

fs::path log_path() {
    wchar_t value[MAX_PATH];
    const DWORD local = GetEnvironmentVariableW(L"LOCALAPPDATA", value, MAX_PATH);
    if (local > 0 && local < static_cast<DWORD>(MAX_PATH)) {
        return fs::path(std::wstring(value)) / L"xflow" / L"logs" /
               L"launcher.log";
    }
    const DWORD temp = GetEnvironmentVariableW(L"TEMP", value, MAX_PATH);
    if (temp > 0 && temp < static_cast<DWORD>(MAX_PATH)) {
        return fs::path(std::wstring(value)) / L"xflow-launcher.log";
    }
    return {};
}

SECURITY_ATTRIBUTES inheritable_attributes() {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    return sa;
}

HANDLE open_log(const fs::path& path) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    SECURITY_ATTRIBUTES sa = inheritable_attributes();
    return CreateFileW(path.c_str(), FILE_APPEND_DATA,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
                       OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

HANDLE open_nul() {
    SECURITY_ATTRIBUTES sa = inheritable_attributes();
    return CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

void show_error(const std::wstring& text) {
    (void)MessageBoxW(nullptr, text.c_str(), L"XFlow for XStreaming",
                      MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    (void)SetProcessDPIAware();

    const fs::path exe = module_path();
    if (exe.empty()) {
        show_error(L"Cannot locate xflow.exe.");
        return 1;
    }
    const fs::path dir = exe.parent_path();

    const fs::path cmd = dir / L"xflow.cmd";
    const fs::path engine = dir / L"xstreaming-engine.exe";
    const fs::path node = dir / L"runtime" / L"node.exe";
    const fs::path launch = dir / L"app" / L"launch.mjs";
    const fs::path start_ps = dir / L"app" / L"start.ps1";
    const fs::path base_dir = dir / L"XStreaming";
    const fs::path base_exe = base_dir / L"XStreaming.exe";

    std::wstring missing;
    if (!is_file(engine)) missing += L"  xstreaming-engine.exe\n";
    if (!is_file(node)) missing += L"  runtime\\node.exe\n";
    if (!is_file(launch)) missing += L"  app\\launch.mjs\n";
    if (!is_file(start_ps)) missing += L"  app\\start.ps1\n";
    if (!is_file(cmd)) missing += L"  xflow.cmd\n";
    if (!missing.empty()) {
        show_error(L"The package is incomplete. Extract the whole zip again, not just some "
                   L"files.\n\nMissing:\n" +
                   missing);
        return 2;
    }

    // 完整包：内置基座存在就直接用它，绝不弹选择框。
    // 如果 XStreaming/ 目录在但 exe 缺失，说明完整包解压不完整——报错，不退化成“选 exe”。
    if (is_dir(base_dir) && !is_file(base_exe)) {
        show_error(L"The full package is incomplete: XStreaming\\XStreaming.exe is "
                   L"missing.\n\nExtract the whole zip again.");
        return 2;
    }

    // 直接启动 PowerShell 跑 app\start.ps1（探测/选择/报错都在里面）。
    // 不经过 cmd.exe：cmd 对带引号命令行的解析会把启动链拆坏（真机踩过）。
    const std::wstring sys32 = system32_dir();
    if (sys32.empty()) {
        show_error(L"Cannot locate powershell.exe (GetSystemDirectoryW failed).");
        return 1;
    }
    const fs::path ps = fs::path(sys32) / L"WindowsPowerShell" / L"v1.0" / L"powershell.exe";
    std::wstring command_line =
        quote(ps.wstring()) +
        L" -NoProfile -STA -ExecutionPolicy Bypass -File " + quote(start_ps.wstring());
    if (is_file(base_exe)) {
        command_line += L" " + quote(base_exe.wstring());
    }

    HANDLE log = INVALID_HANDLE_VALUE;
    const fs::path lp = log_path();
    if (!lp.empty()) {
        log = open_log(lp);
        if (log != INVALID_HANDLE_VALUE) {
            const char marker[] = "\r\n--- launcher ---\r\n";
            DWORD written = 0;
            (void)WriteFile(log, marker, sizeof(marker) - 1, &written, nullptr);
        }
    }
    HANDLE nul = open_nul();

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    if (nul != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = nul;
        si.hStdOutput = (log != INVALID_HANDLE_VALUE) ? log : nul;
        si.hStdError = si.hStdOutput;
    }

    PROCESS_INFORMATION pi{};
    (void)SetEnvironmentVariableW(L"XSTREAMING_SILENT", L"1");
    const BOOL ok = CreateProcessW(
        ps.c_str(), command_line.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, nullptr, dir.c_str(), &si, &pi);
    const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);

    if (!ok) {
        show_error(L"Failed to start the launcher (error " + std::to_wstring(error) +
                   L").\n\n" + start_ps.wstring());
        return 3;
    }
    return 0;
}
