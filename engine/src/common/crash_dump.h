// 崩溃现场落盘（未处理异常过滤器）。
// 教训（M5 真机 resize 0xC0000005）：靠"崩在两条日志之间"的缝隙插桩，三轮没定位到行——
// 日志只给得出时间邻域，给不出线程与指令。让崩溃自己交出调用栈：
//   - minidump（全部线程栈 + 模块表）→ <dumpDir>/xs-crash-<pid>-<ms>.dmp
//   - 文本现场（异常码/访问类型/故障地址/线程名/符号化栈）→ 同名 .txt，并直写 stderr
// 符号 = exe 同目录 PDB（本地 --debug 构建）；NVIDIA 驱动帧只能给到 模块+偏移。
// 落盘后自己 TerminateProcess 硬退（不弹 WER；启动器看到退出立即重启，§6.9）。
// 全程有看门狗预算（kCrashBudgetMs）：落盘卡死也不会让僵死的覆盖层留在游戏上。
// 调试/诊断设施：正常路径零开销（启动时装一次过滤器）。
// dbghelp 全部运行时动态加载（系统目录，杜绝 DLL 搜索序劫持；构建链零改动）。
// 过滤器内只用静态缓冲 + Win32 写文件（不走堆、不走 stdio——崩溃点可能正持有 stdio 锁）。
#pragma once

#include <windows.h>
#include <dbghelp.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace xs::crash {

// 安装过滤器并建好转储目录（崩溃现场里不做目录创建/动态加载以外的任何准备）。
// dumpDir 空 = 环境变量 XS_CRASH_DIR，再退 exe 同目录 crash_dumps。
void install(const wchar_t* dumpDir = nullptr);

// 线程命名（任务管理器/调试器/崩溃现场都会显示；Win10 1607+，失败静默）。
void nameThread(const wchar_t* name);

namespace detail {

constexpr size_t kTextCap = 96 * 1024;
inline char g_text[kTextCap];
inline size_t g_textLen = 0;
inline wchar_t g_dir[MAX_PATH] = {};
inline bool g_installed = false;
// 崩溃现场落盘的总预算。MiniDumpWriteDump / dbghelp 在卡死的进程里都可能不返回
//（2026-11-29 12:50 实测卡了 15 分钟）；正常落盘只要几十到几百毫秒。
constexpr DWORD kCrashBudgetMs = 2500;
inline HANDLE g_watchWake = nullptr; // 过滤器 -> 看门狗：崩了，开始计时
inline HANDLE g_watchDone = nullptr; // 过滤器 -> 看门狗：现场写完了（随后进程自己硬退）
inline std::atomic<DWORD> g_crashCode{0};

inline void append(const char* fmt, ...)
{
    if (g_textLen + 1 >= kTextCap) return;
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(g_text + g_textLen, kTextCap - g_textLen, fmt, args);
    va_end(args);
    if (n > 0)
        g_textLen += size_t(std::min<int>(n, int(kTextCap - g_textLen - 1)));
}

// 回调参数一律 PVOID（各工具链 dbghelp.h 的回调 typedef 命名不一，ABI 相同）
using FnStackWalk64 = BOOL(WINAPI*)(DWORD, HANDLE, HANDLE, LPSTACKFRAME64, PVOID, PVOID, PVOID,
                                    PVOID, PVOID);
using FnMiniDumpWriteDump = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, const void*,
                                          const void*, const void*);

struct Api {
    DWORD (WINAPI* symSetOptions)(DWORD) = nullptr;
    BOOL (WINAPI* symInitializeW)(HANDLE, PCWSTR, BOOL) = nullptr;
    BOOL (WINAPI* symFromAddrW)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFOW) = nullptr;
    BOOL (WINAPI* symGetLineFromAddrW64)(HANDLE, DWORD64, PDWORD, PIMAGEHLP_LINEW64) = nullptr;
    PVOID (WINAPI* symFunctionTableAccess64)(HANDLE, DWORD64) = nullptr;
    DWORD64 (WINAPI* symGetModuleBase64)(HANDLE, DWORD64) = nullptr;
    FnStackWalk64 stackWalk64 = nullptr;
    FnMiniDumpWriteDump miniDumpWriteDump = nullptr;
    BOOL (WINAPI* setThreadDescription)(HANDLE, PCWSTR) = nullptr;
    HRESULT (WINAPI* getThreadDescription)(HANDLE, PWSTR*) = nullptr;
};

inline std::wstring exeDir()
{
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s(path, n < MAX_PATH ? n : MAX_PATH - 1);
    const size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : s.substr(0, slash);
}

inline bool loadApi(Api& api)
{
    wchar_t sys[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    const std::wstring path = std::wstring(sys, n) + L"\\dbghelp.dll";
    const HMODULE dbg = LoadLibraryW(path.c_str());
    const HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (!dbg || !k32) return false;
    const auto pick = [](HMODULE m, const char* name) {
        return reinterpret_cast<void*>(GetProcAddress(m, name));
    };
    api.symSetOptions = reinterpret_cast<DWORD(WINAPI*)(DWORD)>(pick(dbg, "SymSetOptions"));
    api.symInitializeW =
        reinterpret_cast<BOOL(WINAPI*)(HANDLE, PCWSTR, BOOL)>(pick(dbg, "SymInitializeW"));
    api.symFromAddrW = reinterpret_cast<BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFOW)>(
        pick(dbg, "SymFromAddrW"));
    api.symGetLineFromAddrW64 =
        reinterpret_cast<BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD, PIMAGEHLP_LINEW64)>(
            pick(dbg, "SymGetLineFromAddrW64"));
    api.symFunctionTableAccess64 =
        reinterpret_cast<PVOID(WINAPI*)(HANDLE, DWORD64)>(pick(dbg, "SymFunctionTableAccess64"));
    api.symGetModuleBase64 =
        reinterpret_cast<DWORD64(WINAPI*)(HANDLE, DWORD64)>(pick(dbg, "SymGetModuleBase64"));
    api.stackWalk64 = reinterpret_cast<FnStackWalk64>(pick(dbg, "StackWalk64"));
    api.miniDumpWriteDump =
        reinterpret_cast<FnMiniDumpWriteDump>(pick(dbg, "MiniDumpWriteDump"));
    api.setThreadDescription =
        reinterpret_cast<BOOL(WINAPI*)(HANDLE, PCWSTR)>(pick(k32, "SetThreadDescription"));
    api.getThreadDescription =
        reinterpret_cast<HRESULT(WINAPI*)(HANDLE, PWSTR*)>(pick(k32, "GetThreadDescription"));
    return api.symSetOptions && api.symInitializeW && api.symFromAddrW && api.stackWalk64
        && api.symFunctionTableAccess64 && api.symGetModuleBase64 && api.miniDumpWriteDump;
}

// 线程命名用的函数表（魔静态一次性解析；过滤器不复用它——崩溃现场自带独立副本）
inline Api& sharedApi()
{
    static Api a = [] {
        Api t;
        loadApi(t);
        return t;
    }();
    return a;
}

template <class F>
inline void* asVoid(F f)
{
    return reinterpret_cast<void*>(f);
}

inline void writeAll(HANDLE h, const char* p, size_t n)
{
    while (h && h != INVALID_HANDLE_VALUE && n) {
        DWORD w = 0;
        if (!WriteFile(h, p, DWORD(std::min<size_t>(n, 1u << 20)), &w, nullptr) || !w) break;
        p += w;
        n -= w;
    }
}

// 宽 → UTF-8，写入调用方缓冲（截断安全）
inline void toUtf8(const wchar_t* w, char* out, size_t cap)
{
    if (!out || !cap) return;
    out[0] = '\0';
    if (!w) return;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out, int(cap), nullptr, nullptr);
    out[cap - 1] = '\0';
}

// 地址所在模块的文件名与基址（无模块 = "<no-module>"）
inline void moduleOf(DWORD64 addr, char* name, size_t cap, DWORD64* base)
{
    name[0] = '\0';
    *base = 0;
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                                | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(uintptr_t(addr)), &mod) || !mod)
        return;
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(mod, path, MAX_PATH);
    *base = DWORD64(reinterpret_cast<uintptr_t>(mod));
    const wchar_t* file = wcsrchr(path, L'\\');
    toUtf8(file ? file + 1 : path, name, cap);
}

// StackWalk64 的内存读取回调：直接 ReadProcessMemory（本进程伪句柄）。
inline BOOL WINAPI readProcessMemory(HANDLE, DWORD64 addr, PVOID buf, DWORD size, LPDWORD read)
{
    SIZE_T n = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(uintptr_t(addr)), buf,
                           size, &n)) {
        if (read) *read = 0;
        return FALSE;
    }
    if (read) *read = DWORD(n);
    return TRUE;
}

inline void threadName(HANDLE thread, const Api& api, char* out, size_t cap)
{
    out[0] = '\0';
    PWSTR name = nullptr;
    if (!api.getThreadDescription || FAILED(api.getThreadDescription(thread, &name)) || !name)
        return;
    toUtf8(name, out, cap);
    LocalFree(name);
}

inline LONG WINAPI filter(EXCEPTION_POINTERS* ep)
{
    const HANDLE proc = GetCurrentProcess();
    const HANDLE thread = GetCurrentThread();
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    const DWORD code = er->ExceptionCode;
    const DWORD pid = GetCurrentProcessId();
    const ULONGLONG stampMs = GetTickCount64();
    const DWORD64 faultPc =
        DWORD64(er->ExceptionAddress ? uintptr_t(er->ExceptionAddress) : 0);

    // 先叫醒看门狗（安装时建好的线程：崩溃现场里 CreateThread/LoadLibrary 都可能卡在
    // 加载器锁上）。此后无论下面哪一步卡死，kCrashBudgetMs 后进程都会被硬杀，启动器随即重启。
    g_crashCode.store(code, std::memory_order_relaxed);
    if (g_watchWake) SetEvent(g_watchWake);
    // 自检（--crash-test hang）：模拟落盘卡死，验证看门狗硬杀
    if (GetEnvironmentVariableW(L"XS_CRASH_TEST_HANG", nullptr, 0) > 0) Sleep(60000);

    // dbghelp 入口只用安装时解析好的那份（sharedApi）：崩溃现场里不再 LoadLibrary
    const Api& api = sharedApi();
    const bool apiOk = api.symSetOptions && api.symInitializeW && api.symFromAddrW
                       && api.stackWalk64 && api.symFunctionTableAccess64
                       && api.symGetModuleBase64 && api.miniDumpWriteDump;
    wchar_t stem[64] = {};
    _snwprintf(stem, 63, L"xs-crash-%lu-%llu", pid, static_cast<unsigned long long>(stampMs));
    char stemUtf8[64] = {};
    toUtf8(stem, stemUtf8, sizeof(stemUtf8));
    const bool haveDir = g_dir[0] != L'\0';

    // ---- 1) 文本现场先落（假设最少）：哪怕后面落 minidump 卡死，日志里也有异常码/地址 ----
    g_textLen = 0;
    append("==== xs crash ====\n");
    append("exception : 0x%08lX at 0x%016llX\n", static_cast<unsigned long>(code),
           static_cast<unsigned long long>(faultPc));
    // 访问类型：ExceptionInformation[0] 0=读 1=写 8=DEP；[1] = 故障地址（区分空指针/UAF/野指针）
    if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR)
        && er->NumberParameters >= 2) {
        const ULONG_PTR kind = er->ExceptionInformation[0];
        const ULONG_PTR target = er->ExceptionInformation[1];
        const char* kindStr =
            kind == 0 ? "READ" : kind == 1 ? "WRITE" : kind == 8 ? "DEP" : "UNKNOWN";
        append("access    : %s address 0x%016llX%s\n", kindStr,
               static_cast<unsigned long long>(target),
               target < 0x10000 ? "  (near-null pointer dereference)" : "");
    }
    char tname[128] = {};
    if (apiOk) threadName(thread, api, tname, sizeof(tname));
    char dirUtf8[MAX_PATH * 3] = {};
    toUtf8(g_dir, dirUtf8, sizeof(dirUtf8));
    append("thread    : id=%lu name=%s\n", GetCurrentThreadId(), tname);
    append("files     : %s.dmp / %s.txt in %s\n", stemUtf8, stemUtf8, dirUtf8);
    const size_t headerLen = g_textLen;
    const HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    HANDLE txt = INVALID_HANDLE_VALUE;
    if (haveDir) {
        const std::wstring txtPath = std::wstring(g_dir) + L"\\" + stem + L".txt";
        txt = CreateFileW(txtPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
        writeAll(txt, g_text, g_textLen);
    }
    writeAll(err, g_text, g_textLen);

    // ---- 2) minidump（全部线程栈 + 模块表；卡死进程里这一步可能不返回——看门狗兜底）----
    bool dumpOk = false;
    if (apiOk && haveDir) {
        const std::wstring path = std::wstring(g_dir) + L"\\" + stem + L".dmp";
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            MINIDUMP_EXCEPTION_INFORMATION mei{};
            mei.ThreadId = GetCurrentThreadId();
            mei.ExceptionPointers = ep;
            mei.ClientPointers = FALSE;
            // Normal + 卸载模块表 + 线程信息(含线程名) + 间接引用内存 + 虚拟内存布局
            const MINIDUMP_TYPE type = MINIDUMP_TYPE(
                MiniDumpNormal | MiniDumpWithUnloadedModules | 0x00001000u
                /*WithThreadInfo*/ | MiniDumpWithIndirectlyReferencedMemory | 0x00000800u
                /*WithFullMemoryInfo*/);
            dumpOk = api.miniDumpWriteDump(proc, pid, file, type, &mei, nullptr, nullptr)
                     != FALSE;
            CloseHandle(file);
        }
    }

    // ---- 3) 符号化栈（exe/PDB 从磁盘读；模块表登记需要加载器锁，卡住则由看门狗兜底）----
    append("dump      : %s\n", dumpOk ? "written" : "NOT WRITTEN (writer hung/failed)");
    if (!apiOk) {
        append("symbols   : dbghelp unavailable\n");
    } else {
        api.symSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES);
        const std::wstring dir = exeDir(); // PDB 与 exe 同目录
        // fInvadeProcess=TRUE：登记进程里全部模块（驱动/D3D11 帧的展开信息要靠它们的磁盘映像）。
        // 它要拿加载器锁——若正被卡死的线程占着，这里会卡住，看门狗预算兜底（丢栈不丢恢复）。
        if (!api.symInitializeW(proc, dir.c_str(), TRUE)) {
            append("symbols   : SymInitializeW failed gle=%lu\n", GetLastError());
        } else {
            append("stack (faulting thread, newest first):\n");
            static unsigned char symBuf[sizeof(SYMBOL_INFOW) + sizeof(wchar_t) * 1024];
            auto* sym = reinterpret_cast<SYMBOL_INFOW*>(symBuf);
            CONTEXT ctx = *ep->ContextRecord;
            STACKFRAME64 sf{};
            sf.AddrPC.Offset = ctx.Rip;
            sf.AddrPC.Mode = AddrModeFlat;
            sf.AddrFrame.Offset = ctx.Rbp;
            sf.AddrFrame.Mode = AddrModeFlat;
            sf.AddrStack.Offset = ctx.Rsp;
            sf.AddrStack.Mode = AddrModeFlat;
            for (int i = 0; i < 96; ++i) {
                if (!api.stackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, thread, &sf, &ctx,
                                     asVoid(readProcessMemory),
                                     asVoid(api.symFunctionTableAccess64),
                                     asVoid(api.symGetModuleBase64), nullptr))
                    break;
                const DWORD64 pc = sf.AddrPC.Offset;
                if (!pc) break;
                DWORD64 base = 0;
                char mod[96] = {};
                moduleOf(pc, mod, sizeof(mod), &base);
                char fn[2048] = {};
                DWORD64 disp = 0;
                std::memset(symBuf, 0, sizeof(symBuf));
                sym->SizeOfStruct = sizeof(SYMBOL_INFOW);
                sym->MaxNameLen = 1023;
                if (api.symFromAddrW(proc, pc, &disp, sym)) toUtf8(sym->Name, fn, sizeof(fn));
                IMAGEHLP_LINEW64 li{};
                li.SizeOfStruct = sizeof(IMAGEHLP_LINEW64);
                DWORD lineDisp = 0;
                char src[64] = "";
                if (api.symGetLineFromAddrW64(proc, pc, &lineDisp, &li) && li.FileName) {
                    const wchar_t* file = wcsrchr(li.FileName, L'\\');
                    char f[64] = {};
                    toUtf8(file ? file + 1 : li.FileName, f, sizeof(f));
                    _snprintf(src, sizeof(src) - 1, "  [%s:%lu]", f,
                              static_cast<unsigned long>(li.LineNumber));
                }
                append("  #%02d 0x%016llX  %s+0x%llX  %s+0x%llX%s\n", i,
                       static_cast<unsigned long long>(pc), base ? mod : "<no-module>",
                       static_cast<unsigned long long>(base ? pc - base : pc), fn,
                       static_cast<unsigned long long>(disp), src);
            }
        }
    }

    // ---- 4) 补写（文件与 stderr 都只输出后半段）----
    writeAll(txt, g_text + headerLen, g_textLen - headerLen);
    if (txt != INVALID_HANDLE_VALUE) CloseHandle(txt);
    writeAll(err, g_text + headerLen, g_textLen - headerLen);

    // ---- 5) 自己硬退，不靠返回 EXCEPTION_EXECUTE_HANDLER ----
    // 返回值路径要求本线程顺利回到系统层；别的线程若正卡在驱动里（2026-11-29 12:50：呈现线程
    // 卡死在 Present，落盘又跟着卡了 15 分钟），进程就一直不退，覆盖层僵死在游戏上。
    // TerminateProcess 不需要任何锁。
    if (g_watchDone) SetEvent(g_watchDone);
    TerminateProcess(proc, code);
    return EXCEPTION_EXECUTE_HANDLER;
}

// 看门狗（安装时创建，常驻）：被过滤器叫醒后，预算内没等到"现场写完"就硬杀进程。
inline DWORD WINAPI watchProc(void*)
{
    for (;;) {
        if (WaitForSingleObject(g_watchWake, INFINITE) != WAIT_OBJECT_0) return 0;
        if (WaitForSingleObject(g_watchDone, kCrashBudgetMs) != WAIT_OBJECT_0)
            TerminateProcess(GetCurrentProcess(), g_crashCode.load(std::memory_order_relaxed));
    }
}

} // namespace detail

inline void install(const wchar_t* dumpDir)
{
    if (detail::g_installed) return;
    std::wstring dir;
    if (dumpDir && dumpDir[0]) {
        dir = dumpDir;
    } else {
        wchar_t env[MAX_PATH] = {};
        const DWORD n = GetEnvironmentVariableW(L"XS_CRASH_DIR", env, MAX_PATH);
        dir = (n && n < MAX_PATH) ? std::wstring(env, n) : detail::exeDir() + L"\\crash_dumps";
    }
    // 路径预算：目录 + "\xs-crash-<pid>-<ms>.dmp" 必须放得进 MAX_PATH，否则宁可不装
    if (dir.size() + 64 >= MAX_PATH) return;
    CreateDirectoryW(dir.c_str(), nullptr); // 已存在 = 正常
    lstrcpynW(detail::g_dir, dir.c_str(), MAX_PATH);
    // 看门狗必须先于过滤器就位：崩溃里再建线程、再 LoadLibrary 都会卡在加载器锁上
    detail::sharedApi(); // dbghelp 入口现在就解析好
    detail::g_watchWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    detail::g_watchDone = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE watch = nullptr;
    if (detail::g_watchWake && detail::g_watchDone) {
        watch = CreateThread(nullptr, 0, detail::watchProc, nullptr, 0, nullptr);
        if (watch) CloseHandle(watch);
    }
    if (!SetUnhandledExceptionFilter(detail::filter)) {
        detail::g_dir[0] = L'\0';
        return;
    }
    detail::g_installed = true;
}

inline void nameThread(const wchar_t* name)
{
    detail::Api& a = detail::sharedApi();
    if (a.setThreadDescription) a.setThreadDescription(GetCurrentThread(), name);
}

} // namespace xs::crash
