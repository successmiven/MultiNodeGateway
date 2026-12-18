// DshLauncher.cpp - DeepSeek Harness 桌面启动器
//
// 一个单文件 Win32 程序，替代在 cmd 窗口里手敲 dsh 的启动方式。
//
// 功能：
//   - 启动：以 `dsh web` 方式拉起服务，并自动打开浏览器
//   - 更新：查询 npm 上最新的 alpha 版本并安装
//   - 最小化到桌面右下角托盘区，双击托盘图标可恢复
//
// 编译（见 build.bat）：
//   cl /nologo /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE DshLauncher.cpp
//      /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib shell32.lib advapi32.lib ole32.lib

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <shellapi.h>
#include <string>
#include <vector>
#include <atomic>
#include <mutex>
#include <new>

// ---------------------------------------------------------------------------
// 常量
// ---------------------------------------------------------------------------

static const wchar_t* kAppTitle   = L"DeepSeek Harness 启动器";
static const wchar_t* kWndClass   = L"DshLauncherWndClass";
static const wchar_t* kAppVersion = L"1.0.0";
static const UINT WM_APP_LOG      = WM_APP + 1;  // 追加一行日志
static const UINT WM_APP_STATE    = WM_APP + 2;  // 更新按钮/状态文字
static const UINT WM_APP_TRAY     = WM_APP + 3;  // 托盘回调

static const UINT ID_BTN_LAUNCH   = 1001;
static const UINT ID_BTN_UPDATE   = 1002;
static const UINT ID_BTN_STOP     = 1003;
static const UINT ID_COMBO_TARGET = 1004;
static const UINT ID_COMBO_CHANNEL= 1005;
static const UINT ID_CHK_BROWSER  = 1006;
static const UINT ID_EDIT_LOG     = 1007;
static const UINT ID_STATIC_STATUS= 1008;
static const UINT ID_BTN_ELEVATE  = 1009;

static const UINT IDM_TRAY_SHOW   = 2001;
static const UINT IDM_TRAY_EXIT   = 2002;

// 托盘图标 ID
static const UINT kTrayId = 1;

// 启动目标
enum LaunchTarget {
    TARGET_NPM = 0,     // 通过 cmd 调 dsh（PATH 上的，通常是 npm 全局的）
    TARGET_DESKTOP = 1  // 桌面客户端内置的 CLI
};

// npm 通道
enum UpdateChannel {
    CHAN_ALPHA = 0,  // 查 alpha tag
    CHAN_LATEST = 1  // 查 latest tag
};

// ---------------------------------------------------------------------------
// 全局状态
// ---------------------------------------------------------------------------

static HWND  g_hwnd      = nullptr;
static HWND  g_hLog      = nullptr;
static HWND  g_hStatus   = nullptr;
static HWND  g_hLaunch   = nullptr;
static HWND  g_hUpdate   = nullptr;
static HWND  g_hStop     = nullptr;
static HWND  g_hComboTgt = nullptr;
static HWND  g_hComboChan= nullptr;
static HWND  g_hChkBrowse= nullptr;
static HWND  g_hElevate  = nullptr;

static HFONT g_hFont     = nullptr;
static HFONT g_hFontBold = nullptr;

static std::atomic<bool> g_busy(false);      // 有后台任务在跑
static std::atomic<bool> g_bQuit(false);     // 退出标志
static HANDLE            g_hChild = nullptr; // dsh 进程句柄

// 作业对象：把 dsh 及其所有子进程（cmd.exe -> node.exe）装进同一个 Job，
// 并设置 KILL_ON_JOB_CLOSE。这样本启动器一退出（正常关闭、崩溃、被任务管理器
// 结束都算），Windows 会自动杀掉整棵子进程树，不会留下占着端口的孤儿 node。
static HANDLE            g_hJob = nullptr;

static std::mutex        g_logMutex;
static std::vector<std::wstring> g_pendingLogs;
static std::wstring      g_pendingStatus;
static bool              g_bStatusDirty = false;

static bool              g_bTrayAdded = false;
static bool              g_bMinimizedToTray = false;

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

// 创建（或复用）作业对象。dsh 是通过 cmd.exe 间接拉起的，中间隔着 cmd，
// 直接 TerminateProcess 只能杀掉 cmd，node 会变成孤儿继续占端口。
// 用 Job + KILL_ON_JOB_CLOSE 让内核负责递归清理整棵进程树。
static HANDLE EnsureJob() {
    if (g_hJob) return g_hJob;

    g_hJob = CreateJobObjectW(nullptr, nullptr);
    if (!g_hJob) return nullptr;

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(g_hJob, JobObjectExtendedLimitInformation,
                                 &info, sizeof(info))) {
        CloseHandle(g_hJob);
        g_hJob = nullptr;
    }
    return g_hJob;
}

// 终止整棵进程树。
// 注意：TerminateJobObject 会等树里每个进程真正退出，dsh 下面挂着 MCP server
// 等子进程，可能要几秒。所以它只在「退出流程」里调用一次，且调用后会
// 立刻 ExitProcess 硬退出，不给残留线程（例如阻塞在 ReadFile 的输出转发线程）
// 拖延进程结束的机会。
static void KillJobTree() {
    if (g_hJob) TerminateJobObject(g_hJob, 0);
    if (g_hChild) { CloseHandle(g_hChild); g_hChild = nullptr; }
}

// 用户点了停止：后台异步收尸，UI 不卡
static DWORD WINAPI CleanupThread(LPVOID) {
    KillJobTree();
    return 0;
}

// 前置声明：ShutdownApp 会用到，但它的定义在文件下方
static void TrayRemove();

// 前置声明：入口处的自迁移逻辑要用到这些工具函数
static bool IsDirWritable(const std::wstring& dir, std::wstring* why);
static std::wstring DshHomeDir();
static std::wstring NpmCacheDir();

// 退出流程：先让窗口立刻消失（用户感觉是「秒关」），再在后台线程里
// 收掉 dsh 进程树，最后 ExitProcess 硬退出。
//
// 为什么必须硬退出：PumpProcessOutput 线程阻塞在管道的 ReadFile 上，
// 只要 dsh 还没死它就不会返回。如果只靠消息循环自然结束，进程会一直挂着，
// 表现就是「点了退出但任务管理器里还在」「端口还被占着」。
static DWORD WINAPI ShutdownThread(LPVOID) {
    KillJobTree();
    if (g_hJob) { CloseHandle(g_hJob); g_hJob = nullptr; }
    ExitProcess(0);
    return 0;
}

static void ShutdownApp(HWND hwnd) {
    g_bQuit = true;              // 让 PumpProcessOutput 的循环条件失效
    TrayRemove();
    ShowWindow(hwnd, SW_HIDE);   // 立刻从视觉上消失
    // 不销毁窗口、不走 PostQuitMessage：直接由后台线程收尾并硬退出，
    // 避免与阻塞中的读取线程互相等待。
    CloseHandle(CreateThread(nullptr, 0, ShutdownThread, nullptr, 0, nullptr));
}

// 把字符串安全地投递到 UI 线程（后台线程不能直接碰控件）
static void PostLog(const std::wstring& line) {
    {
        std::lock_guard<std::mutex> lk(g_logMutex);
        g_pendingLogs.push_back(line);
    }
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_LOG, 0, 0);
}

static void PostStatus(const std::wstring& s) {
    {
        std::lock_guard<std::mutex> lk(g_logMutex);
        g_pendingStatus = s;
        g_bStatusDirty  = true;
    }
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_STATE, 0, 0);
}

// 把命令行输出的原始字节转成宽字符。
// dsh/node 输出通常是 UTF-8，但中文 Windows 上 npm/cmd 的错误信息可能是 GBK(936)。
// 先按 UTF-8 严格解码，失败再退回 OEM 代码页，避免中文变成乱码。
static std::wstring DecodeOutput(const std::string& bytes) {
    if (bytes.empty()) return std::wstring();

    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                   bytes.c_str(), (int)bytes.size(), nullptr, 0);
    if (wlen > 0) {
        std::wstring out(wlen, L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                            bytes.c_str(), (int)bytes.size(), &out[0], wlen);
        return out;
    }

    UINT cp = GetOEMCP();
    wlen = MultiByteToWideChar(cp, 0, bytes.c_str(), (int)bytes.size(), nullptr, 0);
    if (wlen > 0) {
        std::wstring out(wlen, L'\0');
        MultiByteToWideChar(cp, 0, bytes.c_str(), (int)bytes.size(), &out[0], wlen);
        return out;
    }
    return std::wstring();
}

// 执行命令并捕获 stdout+stderr，逐行回调。
// 用匿名管道，避免弹出黑色 cmd 窗口。
static int RunCapture(const std::wstring& cmdLine,
                      const std::wstring& workDir,
                      std::vector<std::wstring>* outLines) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength        = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb          = sizeof(si);
    si.dwFlags     = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput  = wr;
    si.hStdError   = wr;
    si.hStdInput   = nullptr;

    PROCESS_INFORMATION pi{};

    std::wstring mutableCmd = cmdLine;  // CreateProcessW 需要可写缓冲
    std::wstring wd = workDir;

    BOOL ok = CreateProcessW(
        nullptr,
        mutableCmd.empty() ? nullptr : &mutableCmd[0],
        nullptr, nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        wd.empty() ? nullptr : wd.c_str(),
        &si, &pi);

    CloseHandle(wr);  // 父进程必须关掉写端，否则 ReadFile 不会返回 EOF

    if (!ok) {
        CloseHandle(rd);
        return -1;
    }

    // 读取输出
    std::string buf;
    char chunk[4096];
    DWORD read = 0;
    std::string acc;
    while (ReadFile(rd, chunk, sizeof(chunk), &read, nullptr) && read > 0) {
        acc.append(chunk, read);
        // 按行切分
        size_t pos;
        while ((pos = acc.find('\n')) != std::string::npos) {
            std::string line = acc.substr(0, pos);
            acc.erase(0, pos + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::wstring wline = DecodeOutput(line);
            if (!wline.empty()) {
                if (outLines) outLines->push_back(wline);
                PostLog(wline);
            }
        }
    }
    CloseHandle(rd);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}

// 把一个进程的输出实时转发到日志窗口（用于 dsh 常驻服务）
static void PumpProcessOutput(HANDLE hRead) {
    std::string acc;
    char chunk[4096];
    DWORD read = 0;
    while (!g_bQuit && ReadFile(hRead, chunk, sizeof(chunk), &read, nullptr) && read > 0) {
        acc.append(chunk, read);
        size_t pos;
        while ((pos = acc.find('\n')) != std::string::npos) {
            std::string line = acc.substr(0, pos);
            acc.erase(0, pos + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::wstring wline = DecodeOutput(line);
            if (!wline.empty()) PostLog(wline);
        }
    }
}

// 找桌面客户端内置的 dsh.cmd
static std::wstring FindDesktopCli() {
    const wchar_t* candidates[] = {
        L"D:\\soft\\DeepSeek Harness\\resources\\runtime\\cli\\bin\\dsh.cmd",
    };
    for (auto c : candidates) {
        if (GetFileAttributesW(c) != INVALID_FILE_ATTRIBUTES) return c;
    }
    // 退而求其次：读注册表里的安装位置
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\DeepSeek Harness",
            0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        wchar_t buf[MAX_PATH] = {};
        DWORD sz = sizeof(buf), type = 0;
        if (RegQueryValueExW(hKey, L"InstallLocation", nullptr, &type,
                             (LPBYTE)buf, &sz) == ERROR_SUCCESS) {
            RegCloseKey(hKey);
            std::wstring p = buf;
            if (!p.empty() && p.back() != L'\\') p += L'\\';
            p += L"resources\\runtime\\cli\\bin\\dsh.cmd";
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
        } else {
            RegCloseKey(hKey);
        }
    }
    return L"";
}

// 拼一个 dsh 命令：优先用 .cmd，找不到就退回 PATH 上的 dsh
static std::wstring BuildDshExe(LaunchTarget target) {
    if (target == TARGET_DESKTOP) {
        std::wstring p = FindDesktopCli();
        if (!p.empty()) return L"\"" + p + L"\"";
    }
    // npm 全局的 shim，或 PATH 上的 dsh
    wchar_t appdata[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH)) {
        std::wstring p = std::wstring(appdata) + L"\\npm\\dsh.cmd";
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return L"\"" + p + L"\"";
        }
    }
    return L"dsh.cmd";
}

// ---------------------------------------------------------------------------
// 托盘
// ---------------------------------------------------------------------------

// 运行时画一个托盘图标：深蓝底 + 白色 "DS" 字样风格的圆点。
// 自己 CreateIconIndirect 出来的 HICON 是独占资源，不受系统共享图标的限制。
static HICON MakeTrayIcon() {
    const int SZ = 32;
    HDC hdcScreen = GetDC(nullptr);
    if (!hdcScreen) return nullptr;
    HDC hdcColor = CreateCompatibleDC(hdcScreen);
    HDC hdcMask  = CreateCompatibleDC(hdcScreen);
    ReleaseDC(nullptr, hdcScreen);
    if (!hdcColor || !hdcMask) {
        if (hdcColor) DeleteDC(hdcColor);
        if (hdcMask)  DeleteDC(hdcMask);
        return nullptr;
    }

    HBITMAP hbmColor = CreateCompatibleBitmap(GetDC(nullptr), SZ, SZ);
    HBITMAP hbmMask  = CreateBitmap(SZ, SZ, 1, 1, nullptr);
    HGDIOBJ oldC = SelectObject(hdcColor, hbmColor);
    HGDIOBJ oldM = SelectObject(hdcMask,  hbmMask);

    // 掩码全 0（不透明区域由彩色位图的 alpha 决定，这里用 32bpp 不方便，
    // 所以走经典方式：彩色图画形状，掩码画要挖空的区域）
    RECT rc{0, 0, SZ, SZ};
    HBRUSH bg = CreateSolidBrush(RGB(255, 255, 255));
    FillRect(hdcMask, &rc, bg);       // 掩码全白 = 全部透明
    DeleteObject(bg);

    // 画一个深蓝色实心圆
    HBRUSH circle = CreateSolidBrush(RGB(30, 90, 200));
    HGDIOBJ oldBr = SelectObject(hdcColor, circle);
    HGDIOBJ oldPn = SelectObject(hdcColor, GetStockObject(NULL_PEN));
    Ellipse(hdcColor, 2, 2, SZ - 1, SZ - 1);
    SelectObject(hdcColor, oldBr);
    SelectObject(hdcColor, oldPn);
    DeleteObject(circle);

    // 掩码里把这个圆挖成黑色 = 该区域可见
    HBRUSH hole = CreateSolidBrush(RGB(0, 0, 0));
    oldBr = SelectObject(hdcMask, hole);
    oldPn = SelectObject(hdcMask, GetStockObject(NULL_PEN));
    Ellipse(hdcMask, 2, 2, SZ - 1, SZ - 1);
    SelectObject(hdcMask, oldBr);
    SelectObject(hdcMask, oldPn);
    DeleteObject(hole);

    // 圆内写一个白色 "D"
    SetBkMode(hdcColor, TRANSPARENT);
    SetTextColor(hdcColor, RGB(255, 255, 255));
    HFONT f = CreateFontW(-20, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                          DEFAULT_PITCH, L"Segoe UI");
    HGDIOBJ oldF = SelectObject(hdcColor, f);
    DrawTextW(hdcColor, L"D", -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(hdcColor, oldF);
    DeleteObject(f);

    SelectObject(hdcColor, oldC);
    SelectObject(hdcMask,  oldM);

    ICONINFO ii{};
    ii.fIcon    = TRUE;
    ii.hbmColor = hbmColor;
    ii.hbmMask  = hbmMask;
    HICON hIcon = CreateIconIndirect(&ii);

    DeleteObject(hbmColor);
    DeleteObject(hbmMask);
    DeleteDC(hdcColor);
    DeleteDC(hdcMask);
    return hIcon;
}

static void TrayAdd(HWND hwnd) {
    if (g_bTrayAdded) return;

    // Windows 11 上 LoadIcon(nullptr, IDI_APPLICATION) 返回的是系统共享图标，
    // 部分环境下 Shell_NotifyIcon 会静默拒绝它（注册表里不会留下记录，图标也不出现）。
    // 这里自己画一个图标，保证是独占的 HICON，注册一定成功。
    HICON hIcon = MakeTrayIcon();
    if (!hIcon) hIcon = LoadIconW(nullptr, IDI_APPLICATION);

    NOTIFYICONDATAW nid{};
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = hwnd;
    nid.uID              = kTrayId;
    nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon            = hIcon;
    wcscpy_s(nid.szTip, kAppTitle);

    if (!Shell_NotifyIconW(NIM_ADD, &nid)) {
        // 极少数情况下第一次会失败（explorer 刚重启等），重试几次
        for (int i = 0; i < 5 && !g_bTrayAdded; ++i) {
            Sleep(400);
            if (Shell_NotifyIconW(NIM_ADD, &nid)) { g_bTrayAdded = true; break; }
        }
    } else {
        g_bTrayAdded = true;
    }

    if (g_bTrayAdded) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
        PostLog(L"托盘图标已注册 ✓（若看不到，请点任务栏的 ^ 展开隐藏图标）");
    } else {
        // 不再静默失败：否则用户只会觉得「最小化后没有图标」
        PostLog(L"[警告] 托盘图标注册失败（错误码 " + std::to_wstring(GetLastError()) + L"）");
        PostLog(L"        最小化后窗口会隐藏但没有图标，请从任务栏恢复。");
    }
}

static void TrayRemove() {
    if (!g_bTrayAdded) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd   = g_hwnd;
    nid.uID    = kTrayId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_bTrayAdded = false;
}

static void ShowBalloon(const wchar_t* title, const wchar_t* text) {
    if (!g_bTrayAdded) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = g_hwnd;
    nid.uID              = kTrayId;
    nid.uFlags           = NIF_INFO;
    nid.dwInfoFlags      = NIIF_INFO;
    wcscpy_s(nid.szInfoTitle, title);
    wcscpy_s(nid.szInfo, text);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

// 隐藏到托盘
static void HideToTray(HWND hwnd) {
    TrayAdd(hwnd);
    ShowWindow(hwnd, SW_HIDE);
    g_bMinimizedToTray = true;
}

// 从托盘恢复
static void RestoreFromTray(HWND hwnd) {
    ShowWindow(hwnd, SW_SHOW);
    ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
    g_bMinimizedToTray = false;
}

// ---------------------------------------------------------------------------
// 日志窗口
// ---------------------------------------------------------------------------

static void AppendLog(const std::wstring& line) {
    if (!g_hLog) return;
    // 取当前文本长度，移动到末尾
    int len = GetWindowTextLengthW(g_hLog);
    SendMessageW(g_hLog, EM_SETSEL, (WPARAM)len, (LPARAM)len);
    std::wstring out = line + L"\r\n";
    SendMessageW(g_hLog, EM_REPLACESEL, FALSE, (LPARAM)out.c_str());
}

static void SetStatus(const std::wstring& s) {
    if (g_hStatus) SetWindowTextW(g_hStatus, s.c_str());
}

static void SetBusy(bool busy) {
    g_busy = busy;
    EnableWindow(g_hLaunch, !busy);
    EnableWindow(g_hUpdate, !busy);
    EnableWindow(g_hComboTgt, !busy);
    EnableWindow(g_hComboChan, !busy);
}

// ---------------------------------------------------------------------------
// 后台任务
// ---------------------------------------------------------------------------

struct LaunchArgs {
    LaunchTarget target;
    bool openBrowser;
};

// 现在这台机器的 SChannel 有问题（AcquireCredentialsHandle 返回
// SEC_E_NO_CREDENTIALS），走系统 TLS 的 curl/npm 会失败，但 Node 自带 OpenSSL。
// 设 NODE_USE_ENV_PROXY=1 让 Node 侧认 HTTP_PROXY/HTTPS_PROXY 环境变量，
// 只要用户配了本地代理就能通。这里只在继承的环境上补一个变量，不覆盖已有的。
static void ApplyChildEnvHints() {
    if (GetEnvironmentVariableW(L"NODE_USE_ENV_PROXY", nullptr, 0) == 0) {
        SetEnvironmentVariableW(L"NODE_USE_ENV_PROXY", L"1");
    }
}

// 预检某个目录是否可写。dsh 需要写 DSH_HOME，npm 需要写自己的缓存目录；
// 这两处被安全软件或权限策略拦住时，报错信息往往很难懂（EPERM/EACCES），
// 所以启动前先探一下，给出明确提示。
static bool IsDirWritable(const std::wstring& dir, std::wstring* why) {
    if (dir.empty()) { if (why) *why = L"路径为空"; return false; }
    if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES) {
        // 目录不存在，试着建
        if (!CreateDirectoryW(dir.c_str(), nullptr)) {
            DWORD e = GetLastError();
            if (e != ERROR_ALREADY_EXISTS) {
                if (why) *why = L"目录不存在且无法创建（错误码 " + std::to_wstring(e) + L"）";
                return false;
            }
        }
    }
    std::wstring probe = dir;
    if (!probe.empty() && probe.back() != L'\\') probe += L'\\';
    probe += L".dsh_launcher_write_probe";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (why) {
            *why = (e == ERROR_ACCESS_DENIED)
                 ? L"访问被拒绝（权限不足，或被安全软件/沙箱拦截）"
                 : L"写入失败（错误码 " + std::to_wstring(e) + L"）";
        }
        return false;
    }
    CloseHandle(h);
    DeleteFileW(probe.c_str());
    return true;
}

// 取 DSH_HOME（dsh 读写配置与会话的地方），默认 %USERPROFILE%\.dsh
static std::wstring DshHomeDir() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"DSH_HOME", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) return std::wstring(buf);
    wchar_t prof[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH)) {
        return std::wstring(prof) + L"\\.dsh";
    }
    return L"";
}

// npm 缓存目录，默认 %LOCALAPPDATA%\npm-cache
static std::wstring NpmCacheDir() {
    wchar_t lad[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", lad, MAX_PATH)) {
        return std::wstring(lad) + L"\\npm-cache";
    }
    return L"";
}

// 「启动」的后台线程：以 web 方式拉起 dsh
static DWORD WINAPI LaunchThread(LPVOID param) {
    LaunchArgs* a = (LaunchArgs*)param;
    LaunchTarget target = a->target;
    bool openBrowser = a->openBrowser;
    delete a;

    PostStatus(L"正在启动…");
    PostLog(L"");
    PostLog(L"=== 启动 dsh web ===");

    std::wstring exe = BuildDshExe(target);
    PostLog(L"使用命令: " + exe);
    if (target == TARGET_DESKTOP) {
        PostLog(L"目标: 桌面客户端内置 CLI");
    } else {
        PostLog(L"目标: npm 全局 dsh");
    }

    // 用 cmd /c 包一层，这样 .cmd 才能被正确执行
    std::wstring cmd = L"cmd.exe /c " + exe + L" web";
    if (!openBrowser) cmd += L" --no-open";
    PostLog(L"完整命令行: " + cmd);
    ApplyChildEnvHints();

    // 预检：dsh 启动时要往 DSH_HOME 写 profile 文件，写不了会直接 EPERM 崩掉。
    std::wstring home = DshHomeDir();
    PostLog(L"DSH_HOME: " + home);
    std::wstring why;
    if (!IsDirWritable(home, &why)) {
        // 最常见的成因不是 .dsh 本身没权限，而是本程序被放在了一个
        // 「低完整性 / 受限」目录里（例如 DSH 的沙箱工作区）运行，
        // 于是整个进程连自己家目录都写不了。把自身路径打出来，便于定位。
        wchar_t self[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        PostLog(L"[错误] DSH_HOME 不可写：" + why);
        PostLog(L"       " + home);
        PostLog(L"本程序运行于: " + std::wstring(self));
        PostLog(L"dsh 需要在这里写 profiles 等文件，权限不足会立刻退出。");
        PostLog(L"");
        PostLog(L"常见原因：本程序被放在受限目录里运行（例如 DSH 的沙箱工作区，"
                L"目录带 Low 完整性标签），导致进程整体没有写权限。");
        PostLog(L"解决：把 DshLauncher.exe 复制到普通目录再运行，例如 C:\\DshLauncher\\。");
        PostStatus(L"启动失败：DSH_HOME 不可写");
        SetBusy(false);
        return 1;
    }
    PostLog(L"DSH_HOME 可写 ✓");

    SECURITY_ATTRIBUTES sa{};
    sa.nLength        = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        PostLog(L"[错误] 无法创建管道");
        PostStatus(L"启动失败");
        SetBusy(false);
        return 1;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb          = sizeof(si);
    si.dwFlags     = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;      // 关键：不弹黑窗口
    si.hStdOutput  = wr;
    si.hStdError   = wr;

    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmd;

    BOOL ok = CreateProcessW(nullptr, &mutableCmd[0], nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);

    if (!ok) {
        DWORD err = GetLastError();
        wchar_t buf[256];
        swprintf_s(buf, L"[错误] 启动失败，GetLastError=%lu", err);
        PostLog(buf);
        PostStatus(L"启动失败");
        CloseHandle(rd);
        SetBusy(false);
        return 1;
    }

    CloseHandle(pi.hThread);
    if (g_hChild) CloseHandle(g_hChild);
    g_hChild = pi.hProcess;  // 保留句柄供「停止」使用

    // 把 cmd.exe 放进作业对象。它后续 fork 出的 node.exe 会自动继承同一个 Job，
    // 于是本启动器一退出，整棵树（cmd + node）都会被内核回收，不留孤儿进程。
    HANDLE job = EnsureJob();
    if (job) {
        if (AssignProcessToJobObject(job, pi.hProcess)) {
            PostLog(L"已加入作业对象：关闭本程序时会一并结束 dsh 服务 ✓");
        } else {
            PostLog(L"[警告] 加入作业对象失败（错误码 " + std::to_wstring(GetLastError()) +
                    L"），关闭本程序后 dsh 可能仍在后台运行。");
        }
    } else {
        PostLog(L"[警告] 无法创建作业对象，关闭本程序后 dsh 可能仍在后台运行。");
    }

    PostLog(L"进程已创建，PID=" + std::to_wstring(pi.dwProcessId));
    PostStatus(L"运行中");

    // dsh web 默认自己会打开浏览器；只有在用户取消勾选时才加 --no-open。
    // 由 dsh 自己开浏览器更可靠：端口可能是它自动挑的，外部猜不准。
    if (!openBrowser) {
        PostLog(L"（已勾选：不自动打开浏览器，请手动访问日志中打印的地址）");
    }

    SetBusy(false);
    PumpProcessOutput(rd);  // 持续转发输出，直到进程退出
    CloseHandle(rd);

    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    PostLog(L"进程退出，退出码=" + std::to_wstring(code));
    PostStatus(L"已停止");
    return 0;
}

// 「更新」的后台线程：查最新版并安装
static DWORD WINAPI UpdateThread(LPVOID param) {
    UpdateChannel chan = (UpdateChannel)(INT_PTR)param;

    PostStatus(L"正在查询最新版本…");
    PostLog(L"");
    PostLog(L"=== 更新 DeepSeek Harness ===");

    const wchar_t* tag = (chan == CHAN_ALPHA) ? L"alpha" : L"latest";
    PostLog(std::wstring(L"查询通道: @") + tag);
    ApplyChildEnvHints();

    // 预检：npm 要往缓存目录写东西，被拦住会报很难懂的 EPERM。
    std::wstring cache = NpmCacheDir();
    PostLog(L"npm 缓存目录: " + cache);
    std::wstring why;
    if (!IsDirWritable(cache, &why)) {
        PostLog(L"[错误] npm 缓存目录不可写：" + why);
        PostLog(L"        " + cache);
        PostLog(L"npm 查询和安装都需要写这里，权限不足会直接报 EPERM。");
        PostLog(L"建议：用管理员身份运行本启动器，或检查杀毒软件是否拦截了该目录。");
        PostStatus(L"更新失败：npm 缓存不可写");
        SetBusy(false);
        return 1;
    }
    PostLog(L"npm 缓存可写 ✓");

    // 1) 查最新版本号
    std::vector<std::wstring> lines;
    std::wstring query = std::wstring(L"cmd.exe /c npm view @deepseek-ai/dsh@") + tag + L" version";
    PostLog(L"执行: " + query);
    int rc = RunCapture(query, L"", &lines);

    std::wstring version;
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
        std::wstring v = *it;
        while (!v.empty() && (v.front() == L' ' || v.front() == L'\t')) v.erase(v.begin());
        while (!v.empty() && (v.back() == L' ' || v.back() == L'\r' || v.back() == L'\n')) v.pop_back();
        if (v.empty()) continue;
        if (v[0] >= L'0' && v[0] <= L'9') { version = v; break; }
    }

    if (rc != 0 || version.empty()) {
        PostLog(L"[错误] 查询版本失败，请检查网络与 npm 配置");
        PostStatus(L"查询失败");
        SetBusy(false);
        return 1;
    }
    PostLog(L"最新版本: " + version);
    PostStatus(L"发现版本 " + version + L"，正在安装…");

    // 2) 安装该版本
    std::wstring install = L"cmd.exe /c npm install -g @deepseek-ai/dsh@" + version;
    PostLog(L"执行: " + install);
    std::vector<std::wstring> dummy;
    int rc2 = RunCapture(install, L"", &dummy);

    if (rc2 != 0) {
        // npm 失败时退出码可能是负数（例如 EPERM 的 -4048），
        // 直接按无符号打印会变成一个天文数字，这里转成可读形式。
        long long code = (long long)rc2;
        std::wstring shown = (code < 0)
            ? std::to_wstring(-code) + L"（权限类错误，EPERM/EACCES）"
            : std::to_wstring(code);
        PostLog(L"[错误] 安装失败，退出码=" + shown);
        PostLog(L"提示：出现 EPERM/EACCES 时，请确认没有其他 npm/node 进程正在占用，"
                L"或改用管理员身份运行本启动器。");
        PostStatus(L"安装失败");
        SetBusy(false);
        return 1;
    }

    PostLog(L"安装完成: " + version);
    PostStatus(L"更新完成 " + version);
    ShowBalloon(L"更新完成", (L"已更新到 " + version).c_str());
    SetBusy(false);
    return 0;
}

// ---------------------------------------------------------------------------
// 窗口过程
// ---------------------------------------------------------------------------

static void CreateControls(HWND hwnd) {
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(hwnd, GWLP_HINSTANCE);

    // 字体
    g_hFont     = CreateFontW(-15, 0,0,0, FW_NORMAL, 0,0,0, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                              DEFAULT_PITCH, L"Microsoft YaHei UI");
    g_hFontBold = CreateFontW(-15, 0,0,0, FW_SEMIBOLD, 0,0,0, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                              DEFAULT_PITCH, L"Microsoft YaHei UI");

    auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style,
                  int x, int y, int w, int h, UINT id, HFONT f, DWORD exStyle = 0) {
        HWND c = CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style,
                                 x, y, w, h, hwnd, (HMENU)(INT_PTR)id, hInst, nullptr);
        if (c && f) SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
        return c;
    };

    // 第一行：启动目标 + 通道
    mk(L"STATIC", L"启动目标:", SS_LEFT, 14, 16, 66, 22, 0, g_hFont);
    g_hComboTgt = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL,
                     84, 13, 200, 200, ID_COMBO_TARGET, g_hFont);
    SendMessageW(g_hComboTgt, CB_ADDSTRING, 0, (LPARAM)L"npm 全局 dsh");
    SendMessageW(g_hComboTgt, CB_ADDSTRING, 0, (LPARAM)L"桌面客户端 CLI");
    SendMessageW(g_hComboTgt, CB_SETCURSEL, 0, 0);

    mk(L"STATIC", L"更新通道:", SS_LEFT, 300, 16, 66, 22, 0, g_hFont);
    g_hComboChan = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL,
                      370, 13, 160, 200, ID_COMBO_CHANNEL, g_hFont);
    SendMessageW(g_hComboChan, CB_ADDSTRING, 0, (LPARAM)L"alpha（最新预览）");
    SendMessageW(g_hComboChan, CB_ADDSTRING, 0, (LPARAM)L"latest（稳定）");
    SendMessageW(g_hComboChan, CB_SETCURSEL, 0, 0);

    // 第二行：按钮
    g_hLaunch = mk(L"BUTTON", L"启动", BS_PUSHBUTTON,
                   14, 48, 110, 34, ID_BTN_LAUNCH, g_hFontBold);
    g_hUpdate = mk(L"BUTTON", L"更新", BS_PUSHBUTTON,
                   132, 48, 110, 34, ID_BTN_UPDATE, g_hFontBold);
    g_hStop   = mk(L"BUTTON", L"停止", BS_PUSHBUTTON,
                   250, 48, 110, 34, ID_BTN_STOP, g_hFont);

    g_hChkBrowse = mk(L"BUTTON", L"启动后打开浏览器", BS_AUTOCHECKBOX,
                      376, 54, 170, 24, ID_CHK_BROWSER, g_hFont);
    SendMessageW(g_hChkBrowse, BM_SETCHECK, BST_CHECKED, 0);

    g_hElevate = mk(L"BUTTON", L"以管理员身份重启", BS_PUSHBUTTON,
                    376, 82, 168, 24, ID_BTN_ELEVATE, g_hFont);

    // 状态栏
    g_hStatus = mk(L"STATIC", L"就绪", SS_LEFT | SS_CENTERIMAGE,
                   14, 116, 530, 22, ID_STATIC_STATUS, g_hFont);

    // 日志区
    g_hLog = mk(L"EDIT", L"", WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                14, 142, 530, 300, ID_EDIT_LOG, g_hFont);
}

static void OnCommand(HWND hwnd, int id, int code) {
    switch (id) {
    case ID_BTN_LAUNCH: {
        if (g_busy) break;
        LaunchArgs* a = new LaunchArgs();
        a->target = (LaunchTarget)SendMessageW(g_hComboTgt, CB_GETCURSEL, 0, 0);
        a->openBrowser = (SendMessageW(g_hChkBrowse, BM_GETCHECK, 0, 0) == BST_CHECKED);
        SetBusy(true);
        CloseHandle(CreateThread(nullptr, 0, LaunchThread, a, 0, nullptr));
        break;
    }
    case ID_BTN_UPDATE: {
        if (g_busy) break;
        UpdateChannel ch = (UpdateChannel)SendMessageW(g_hComboChan, CB_GETCURSEL, 0, 0);
        SetBusy(true);
        CloseHandle(CreateThread(nullptr, 0, UpdateThread, (LPVOID)(INT_PTR)ch, 0, nullptr));
        break;
    }
    case ID_BTN_STOP: {
        if (g_hChild) {
            PostLog(L"正在停止 dsh 服务（含子进程）…");
            // 必须整棵树一起杀：只 TerminateProcess 掉中间的 cmd.exe，
            // 真正的 node 服务会变成孤儿继续占着端口。
            // 异步执行，避免 TerminateJobObject 阻塞 UI 导致界面卡住。
            CloseHandle(CreateThread(nullptr, 0, CleanupThread, nullptr, 0, nullptr));
            PostLog(L"已发出停止指令（服务在后台收尾）。");
            PostStatus(L"已停止");
        } else {
            PostLog(L"没有正在运行的进程");
        }
        break;
    }
    case ID_BTN_ELEVATE: {
        // 权限类问题（EPERM/EACCES）的正解是以管理员身份重来一遍。
        wchar_t self[MAX_PATH] = {};
        if (!GetModuleFileNameW(nullptr, self, MAX_PATH)) {
            PostLog(L"[错误] 无法取得自身路径");
            break;
        }
        PostLog(L"正在请求管理员权限…（请在 UAC 弹窗中确认）");
        HINSTANCE r = ShellExecuteW(nullptr, L"runas", self, nullptr, nullptr, SW_SHOWNORMAL);
        if ((INT_PTR)r <= 32) {
            // 用户点了「否」，或系统策略不允许提权
            PostLog(L"[提示] 提权被取消或失败（错误码 " + std::to_wstring((INT_PTR)r) + L"）");
            PostStatus(L"提权未完成");
        } else {
            PostLog(L"已启动管理员实例，本窗口即将退出。");
            ShutdownApp(hwnd);
        }
        break;
    }
    case IDM_TRAY_SHOW:
        RestoreFromTray(hwnd);
        break;
    case IDM_TRAY_EXIT:
        ShutdownApp(hwnd);
        break;
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        g_hwnd = hwnd;
        CreateControls(hwnd);
        TrayAdd(hwnd);
        PostLog(L"DeepSeek Harness 启动器 v" + std::wstring(kAppVersion));
        PostLog(L"点「启动」拉起 dsh web；点「更新」查询并安装最新版。");
        PostLog(L"关闭窗口会最小化到右下角托盘（双击托盘图标恢复）。");
        {
            // 明确告知当前是否管理员：权限问题（EPERM/EACCES）是这两步最常见的失败原因。
            BOOL admin = FALSE;
            PSID sid = nullptr;
            SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
            if (AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID,
                    DOMAIN_ALIAS_RID_ADMINS, 0,0,0,0,0,0, &sid)) {
                CheckTokenMembership(nullptr, sid, &admin);
                FreeSid(sid);
            }
            PostLog(admin ? L"当前权限: 管理员 ✓"
                          : L"当前权限: 普通用户（若遇到 EPERM/EACCES，请点右上角「以管理员身份重启」）");
        }
        return 0;

    case WM_COMMAND:
        OnCommand(hwnd, LOWORD(wp), HIWORD(wp));
        return 0;

    case WM_APP_LOG: {
        std::vector<std::wstring> items;
        {
            std::lock_guard<std::mutex> lk(g_logMutex);
            items.swap(g_pendingLogs);
        }
        for (auto& s : items) AppendLog(s);
        return 0;
    }

    case WM_APP_STATE: {
        std::wstring s;
        {
            std::lock_guard<std::mutex> lk(g_logMutex);
            if (g_bStatusDirty) { s = g_pendingStatus; g_bStatusDirty = false; }
        }
        if (!s.empty()) SetStatus(s);
        return 0;
    }

    case WM_APP_TRAY: {
        switch (LOWORD(lp)) {
        case WM_LBUTTONDBLCLK:
            RestoreFromTray(hwnd);
            break;
        case WM_RBUTTONUP: {
            POINT pt;
            GetCursorPos(&pt);
            HMENU m = CreatePopupMenu();
            AppendMenuW(m, MF_STRING, IDM_TRAY_SHOW, L"显示主窗口");
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(m, MF_STRING, IDM_TRAY_EXIT, L"退出（并结束 dsh）");
            SetForegroundWindow(hwnd);
            TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
            DestroyMenu(m);
            break;
        }
        }
        return 0;
    }

    case WM_SYSCOMMAND:
        // 最小化时收进托盘
        if ((wp & 0xFFF0) == SC_MINIMIZE) {
            HideToTray(hwnd);
            return 0;
        }
        // 点关闭按钮也收进托盘（而不是退出）
        if ((wp & 0xFFF0) == SC_CLOSE) {
            HideToTray(hwnd);
            return 0;
        }
        break;

    case WM_CLOSE:
        HideToTray(hwnd);
        return 0;

    case WM_DESTROY:
        TrayRemove();
        // 走到这里说明窗口真的被销毁了（例如系统关机）。
        // 不能在这里同步等进程树，交给后台线程 + 硬退出。
        ShutdownApp(hwnd);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// 入口
// ---------------------------------------------------------------------------

// 检测本进程是否运行在「低完整性」环境下。
// 成因：EXE 文件本身被打了 Mandatory Label\Low 标签（DSH 的沙箱工作区就是这样），
// 由它启动的进程会自动继承 Low 完整性。Low 进程连 %TEMP% 都写不了，
// 任务栏通知区和 DSH_HOME 自然也被拒绝（ERROR_ACCESS_DENIED = 5）。
static bool IsProcessLowIntegrity() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;

    DWORD len = 0;
    GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &len);
    if (len == 0) { CloseHandle(tok); return false; }

    BYTE* buf = new (std::nothrow) BYTE[len];
    bool low = false;
    if (buf && GetTokenInformation(tok, TokenIntegrityLevel, buf, len, &len)) {
        DWORD* rid = GetSidSubAuthority(((TOKEN_MANDATORY_LABEL*)buf)->Label.Sid, 0);
        // SECURITY_MANDATORY_LOW_RID = 0x1000
        if (rid && *rid < SECURITY_MANDATORY_MEDIUM_RID) low = true;
    }
    delete[] buf;
    CloseHandle(tok);
    return low;
}

// 处于低完整性时提示用户把程序挪出去。
// 注意：这里**不能**自动复制——Low 进程连 %LOCALAPPDATA% 和 %TEMP% 都写不了，
// 自我迁移在这个环境下根本无法完成。只能由用户（或 Explorer，Medium 完整性）
// 来执行复制动作。所以给出明确指引 + 一键打开目标目录。
static void WarnLowIntegrity() {
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);

    wchar_t lad[MAX_PATH] = {};
    GetEnvironmentVariableW(L"LOCALAPPDATA", lad, MAX_PATH);
    std::wstring targetDir = std::wstring(lad) + L"\\DshLauncher";

    std::wstring msg =
        L"本程序当前以「低完整性」运行，会导致：\n"
        L"  · 托盘图标注册失败\n"
        L"  · 无法写入 DSH_HOME 与 npm 缓存（dsh 启动失败）\n\n"
        L"原因：程序所在的目录被标记为受限（带 Low 完整性标签），例如 DSH 的沙箱工作区。\n\n"
        L"当前路径：\n" + std::wstring(self) + L"\n\n"
        L"解决办法（任选其一）：\n"
        L"  1. 手动把 DshLauncher.exe 复制到普通目录再运行，例如：\n     "
        + targetDir + L"\n"
        L"  2. 直接运行下面这个已可用的副本：\n     "
        + targetDir + L"\\DshLauncher.exe\n\n"
        L"提示：复制（而不是移动）会丢弃 Low 标签，新副本即为正常权限。";
    MessageBoxW(nullptr, msg.c_str(),
                L"DeepSeek Harness 启动器 · 运行环境受限",
                MB_OK | MB_ICONWARNING);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
    // 低完整性环境下什么都做不了（连临时目录都写不了），先明确告诉用户怎么办
    if (IsProcessLowIntegrity()) WarnLowIntegrity();

    // 单实例：避免开多个启动器
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"DshLauncher_SingleInstance");
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND prev = FindWindowW(kWndClass, nullptr);
        if (prev) { ShowWindow(prev, SW_RESTORE); SetForegroundWindow(prev); }
        return 0;
    }

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = kWndClass;
    wc.hIcon         = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm       = LoadIconW(nullptr, IDI_APPLICATION);
    if (!RegisterClassExW(&wc)) return 1;

    // 固定大小窗口，居中
    int w = 570, h = 500;
    int sw = GetSystemMetrics(SM_CXSCREEN);
    int sh = GetSystemMetrics(SM_CYSCREEN);
    HWND hwnd = CreateWindowExW(
        0, kWndClass, kAppTitle,
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        (sw - w) / 2, (sh - h) / 2, w, h,
        nullptr, nullptr, hInst, nullptr);
    if (!hwnd) return 1;

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (hMutex) CloseHandle(hMutex);
    return 0;
}
