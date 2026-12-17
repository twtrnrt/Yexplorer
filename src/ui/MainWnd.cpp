// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/ui/MainWnd.cpp
//
// 主窗口实现（阶段 3 版本）。
//
// 界面：导航栏（后退/前进/向上 + 地址栏） / 文件列表 / 状态栏
// 交互：地址栏回车跳转、按钮导航、双击进目录、双击文件打开
 // ============================================================================

#include <windows.h>
#include <windowsx.h>
#include "MainWnd.h"
#include "ui/ShellWindowHost.h"
#include "ui/WindowPlacement.h"
#include "ui/WindowRelay.h"
#include "ui/BatchRenameDialog.h"
#include "core/Format.h"
#include "core/PinyinInitials.h"
#include "core/Logger.h"
#include "core/PathUtil.h"
#include "core/Settings.h"
#include "core/AddressInput.h"
#include "shell/ContainerExtract.h"
#include "shell/ActionRunner.h"
#include "shell/ShellClipboard.h"
#include "shell/ShellDragDrop.h"
#include "shell/ShellOperations.h"
#include "shell/ShellOverlay.h"

#include <shellapi.h>   // ShellExecuteW
#include <shlobj.h>     // SHCreateItemFromParsingName / SHGetKnownFolderPath
#include <shlwapi.h>    // StrCmpLogicalW（资源管理器同款的本地化自然排序）
#include <shobjidl.h>   // IFileOperation / IShellItem2（撤销删除时要还原回收站里的项）
#include <propsys.h>
#include <uxtheme.h>    // PSGetPropertyKeyFromName（按属性名取回收站的 DeletedFrom 键）
#include <algorithm>
#include <climits>
#include <chrono>
#include <cstring>
#include <cwctype>
#include <unordered_set>
#include <thread>     // 拖出压缩包里的项：解压丢后台线程，主线程刷进度
#include <atomic>     // 后台线程解压完成标志
#include <mutex>      // std::once_flag：临时缓存清理整个进程只跑一次
#include <memory>     // shared_ptr（把解压结果从后台线程递回主线程）

#pragma comment(lib, "propsys.lib")

#pragma comment(lib, "shlwapi.lib")

#include "../res/resource.h"   // IDI_APPICON 等资源 ID

// ============================================================================
// 常量
// ============================================================================

// 窗口类名的定义挪到了 WindowRelay（跨进程找"已经开着这个目录的窗口"要用它，
// 两处必须是同一个字符串，所以只留一个出处）
static const wchar_t* kWindowClassName = ui::kMainWindowClassName;
static const int      kInitialWidth    = 1180;
static const int      kInitialHeight   = 740;
static const wchar_t* kWindowTitleBase = L"文件管理器";

// 自定义消息：后台枚举完成
static const UINT WM_APP_ENUM_DONE = WM_APP + 1;

// 自定义消息：后台文件操作完成（复制 / 删除 / 移动）
static const UINT WM_APP_OPERATION_DONE = WM_APP + 2;

// 自定义消息：当前目录的内容变了（别的程序删了/搬走了/新建了文件）
static const UINT WM_APP_FOLDER_CHANGED = WM_APP + 3;

// 自定义消息：后台「新建」项枚举完成（主线程收到后去预取图标）
static const UINT WM_APP_SHELLNEW_READY = WM_APP + 4;

// 自定义消息：粘贴「虚拟文件」（远程桌面复制过来的那种）时的进度
//   wParam = 百分比 + 1（0 表示"来源没告诉大小"，只能显示第几项）
//   lParam = MAKELONG(第几项, 一共几项)
static const UINT WM_APP_PASTE_PROGRESS = WM_APP + 5;

// 自定义消息：粘贴「虚拟文件」的"清单大小表"准备好了
// 后台线程读完清单、把每一项的字节数算好后发这条，界面线程收到才开始按字节
// 加权画进度条（发这条之前，进度先按"项数"估）
//   wParam / lParam 都不用，数据在 MainWindow::m_pasteItemSizes 里
static const UINT WM_APP_PASTE_PLAN = WM_APP + 6;

// 目录变化后的延迟刷新：短时间内的连续变化合并成一次刷新
// （批量复制一万个文件会连发几千条通知，不合并的话界面会刷成幻灯片）
static const UINT_PTR kFolderChangeTimerId  = 1;
static const UINT     kFolderChangeDelayMs  = 250;

// 本程序自己删除 / 还原 / 清空回收站完成后，紧随到达的系统 Shell 通知在这段
// 时间内抑制掉，不再触发全量重扫（摘行 / 主动刷新已经把表对齐了）。
// 窗口要盖住：系统通知本身迟到约 500ms + 目录变化防抖 250ms，留余量取 1000ms。
static const int      kSelfActionSuppressMs = 1000;

// 启动后空闲预热扩展名图标的定时器（只跑一次，见 WarmUpExtensionIcons）
static const UINT_PTR kIconWarmTimerId      = 2;
static const UINT     kIconWarmDelayMs      = 1200;

// 拖文件到标签栏：悬停约 300ms 后再切到那个标签，防止鼠标滑过误触
static const UINT_PTR kDropSwitchTimerId    = 3;
static const UINT     kDropSwitchDelayMs    = 300;

// 撤销 / 重做置灰时的状态栏临时提示：一次性定时器，到时把状态栏恢复成"N 个项目"计数
static const UINT_PTR kStatusHintTimerId    = 4;
static const UINT     kStatusHintDelayMs    = 2500;

// 目录加载慢提示：枚举起线程后挂 1 秒单次定时器，到点仍未出结果就弹通用加载横条；
// 结果落地（含失败 / 空结果）时撤定时器。
static const UINT_PTR kLoadingHintTimerId  = 5;
static const UINT     kLoadingHintDelayMs   = 1000;

// ----------------------------------------------------------------------------
// Ctrl+滚轮切档位：链条 16px 组 → 平铺 → 大图标(48) → 96 → 128 → 256，到顶 / 到底停住不循环。
// 0 = 小图标 / 列表 / 详细信息这一组；1 = 平铺；2 = 大图标(48)；3/4/5 = 96/128/256 三档。
// ----------------------------------------------------------------------------
static int ViewStepIndex(FileListView::ViewMode mode)
{
    switch (mode)
    {
    case FileListView::ViewMode::Tiles:     return 1;
    case FileListView::ViewMode::LargeIcon: return 2;
    case FileListView::ViewMode::Icon96:    return 3;
    case FileListView::ViewMode::Icon128:   return 4;
    case FileListView::ViewMode::Icon256:   return 5;
    default:                                return 0;
    }
}

// 链条序号 → 视图；退回 0 组时落到详细信息（从大档退回 16 组的默认具体视图）
static FileListView::ViewMode ViewModeForStep(int step)
{
    switch (step)
    {
    case 1: return FileListView::ViewMode::Tiles;
    case 2: return FileListView::ViewMode::LargeIcon;
    case 3: return FileListView::ViewMode::Icon96;
    case 4: return FileListView::ViewMode::Icon128;
    case 5: return FileListView::ViewMode::Icon256;
    default:return FileListView::ViewMode::Details;
    }
}

// 自定义消息：选中项变了，延迟刷状态栏
//
// 为什么要延迟：虚拟列表（LVS_OWNERDATA）在 Shift 多选这种"一次性改一大段"的情况下，
// 先发 LVN_ITEMCHANGED、后更新它自己的选中状态。在回调里立刻去查控件状态会读到旧值
// —— 实测 Shift 多选查出来是 0 项（状态栏于是只显示"N 个项目"，没有"已选择 N 项 + 大小"）。
// 丢一条消息到队尾，等控件把状态提交完再算一次就准了。
static const UINT WM_APP_SELECTION_CHANGED = WM_APP + 7;

// 自定义消息：后台角标判定做完了，按路径把 overlayIndex 补到列表项上
// （列表早就显示了，这条只是"补角标"；数据在 MainWindow::m_overlayUpdates / m_overlayPath）
static const UINT WM_APP_OVERLAY_DONE = WM_APP + 8;

// 自定义消息：后台网络盘容量查完了，按路径把可用 / 总容量补到列表项上
// （列表早就显示了，这条只是"补容量"；数据在 MainWindow::m_driveUpdates / m_drivePath）
static const UINT WM_APP_DRIVE_DONE = WM_APP + 9;

// 自定义消息：回收站「还原 / 清空」后台动作完成，回界面刷新列表
static const UINT WM_APP_BIN_ACTION_DONE = WM_APP + 10;

// 自定义消息：SHChangeNotifyRegister 收到 Shell 命名空间（回收站）变动通知
static const UINT WM_APP_SHELL_NOTIFY = WM_APP + 11;

// 起始路径
static const wchar_t* kInitialPath = L"C:\\";

// 回收站解析名（命名空间 GUID；ShellFolder.cpp 里有同值副本）
constexpr const wchar_t* kRecycleBinPath = L"::{645FF040-5081-101B-9F08-00AA002F954E}";

// 日志里最多记多少条
static const size_t kMaxLogItems = 100;

// 拼接 / 拆路径的小工具（实现放在下面，这里先声明：上面的操作完成处理要用到）
static std::wstring JoinDirectoryFile(const std::wstring& directory, const std::wstring& fileName);
static std::wstring FileNameOf(const std::wstring& path);

// 粘贴「虚拟文件」（远程桌面那类）要用到的两个小工具（实现也在下面）
//   MakeUniqueTargetPath     给清单里的相对路径算一个不重名的目标全路径
//   CreateDirectoriesRecursive 把 "子目录\文件" 这种中间目录建出来
static std::wstring MakeUniqueTargetPath(const std::wstring& directory,
                                         const std::wstring& relativeName,
                                         bool isFolder);
static bool CreateDirectoriesRecursive(const std::wstring& directory);

// ============================================================================
// 内部辅助函数
// ============================================================================

// 把路径换成"给人看的名字"。
//   普通磁盘路径（C:\Windows）原样返回，零开销；
//   虚拟文件夹（此电脑这类）的路径是 ::{GUID}，直接显示很难看，
//   这里问系统要它的显示名（「此电脑」「回收站」）。
static std::wstring DisplayNameForPath(const std::wstring& path)
{
    // 命名空间最顶层那个容器不是真实文件夹，没有解析名，名字由我们自己定。
    // 系统里它叫「桌面」，容易和物理桌面目录混起来；这里显示成 Home（小房子主页落点）。
    if (shell::IsTopDesktopPath(path))
    {
        return L"Home";
    }

    const bool isShellNamespace = (path.compare(0, 2, L"::") == 0) ||
                                  (path.compare(0, 6, L"shell:") == 0);
    if (!isShellNamespace)
    {
        return path;
    }

    IShellItem* item = nullptr;
    if (FAILED(::SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item)) ||
               item == nullptr))
    {
        return path;
    }

    std::wstring result = path;

    PWSTR displayName = nullptr;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &displayName)) && displayName != nullptr)
    {
        result.assign(displayName);
        ::CoTaskMemFree(displayName);
    }

    item->Release();
    return result;
}

// 上次记下的启动目录现在还能不能用？
//
// 普通磁盘目录：看目录还在不在（可能被用户删了、U 盘拔了），不在了就回默认目录；
// 虚拟项（「::」开头、「shell:」开头）：问 Shell 能不能解析出来。
// 标签标题：优先用来源名/系统显示名；普通目录只用最后一段（explorer，而不是整条路径）
static std::wstring TabTitleForPath(const std::wstring& path)
{
    std::wstring name = DisplayNameForPath(path);
    if (name != path)
    {
        return name;
    }

    // 普通目录也问一下 Shell：桌面/下载/文档这些已知文件夹要显示中文名，
    // 不能直接用最后一段路径（Desktop/Downloads/Documents）。
    const bool isShellNamespace = (path.compare(0, 2, L"::") == 0) ||
                                  (path.compare(0, 6, L"shell:") == 0);
    if (!isShellNamespace)
    {
        IShellItem* folderItem = nullptr;
        if (SUCCEEDED(::SHCreateItemFromParsingName(path.c_str(), nullptr,
                                                   IID_PPV_ARGS(&folderItem))) &&
            folderItem != nullptr)
        {
            PWSTR displayName = nullptr;
            if (SUCCEEDED(folderItem->GetDisplayName(SIGDN_NORMALDISPLAY, &displayName)) &&
                displayName != nullptr)
            {
                std::wstring localized(displayName);
                ::CoTaskMemFree(displayName);
                folderItem->Release();
                if (!localized.empty())
                {
                    return localized;
                }
            }
            else
            {
                folderItem->Release();
            }
        }
    }

    std::wstring trimmed = path;
    while (trimmed.size() > 3 && (trimmed.back() == L'\\' || trimmed.back() == L'/'))
    {
        trimmed.pop_back();
    }

    const size_t slash = trimmed.find_last_of(L"\\/");
    if (slash == std::wstring::npos || slash + 1 >= trimmed.size())
    {
        return trimmed;
    }
    return trimmed.substr(slash + 1);
}

static bool IsStartPathUsable(const std::wstring& path)
{
    if (path.empty())
    {
        return false;
    }

    // Home（顶层桌面根容器）是本程序自己的伪路径，不需要问 Shell
    if (shell::IsTopDesktopPath(path))
    {
        return true;
    }

    const bool isShellNamespace = (path.compare(0, 2, L"::") == 0) ||
                                  (path.compare(0, 6, L"shell:") == 0);

    if (isShellNamespace)
    {
        IShellItem* item = nullptr;
        const bool parsed = SUCCEEDED(::SHCreateItemFromParsingName(path.c_str(), nullptr,
                                                                   IID_PPV_ARGS(&item)));
        if (item != nullptr)
        {
            item->Release();
        }
        return parsed;
    }

    const DWORD attributes = ::GetFileAttributesW(path.c_str());

    // 压缩包（.zip/.rar/.7z…）磁盘上是文件，但能当文件夹枚举，
    // 启动参数给它是"要进去浏览"，所以按可用处理（否则会被回退到上次目录）
    if (attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
        shell::IsContainerFileExtension(path))
    {
        return true;
    }

    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// FILETIME 转成 64 位整数，方便比大小
static uint64_t FileTimeValue(const FILETIME& time){
    return (static_cast<uint64_t>(time.dwHighDateTime) << 32) | static_cast<uint64_t>(time.dwLowDateTime);
}

// 取条目用于「日期」排序/分组的时间字段：
// 回收站取删除时间；删除时间取不到（为 0）时退回修改时间；普通目录一律取修改时间。
static const FILETIME& DateField(const shell::ShellEntry& e, bool recycleBin)
{
    if (recycleBin && FileTimeValue(e.deleted) != 0)
    {
        return e.deleted;
    }
    return e.modified;
}

// 排序规则
//   层级（升序）：系统项 → 文件夹 → 文件；降序整体镜像反过来：文件 → 文件夹 → 系统项。
//   也就是说「系统项优先」「文件夹优先」这两条分组规则也随升降序反转，
//   降序结果就是升序结果的完整逆序。
//   例外：回收站按删除时间（日期列）排时，文件和文件夹混合排，不做文件夹分组。
//   column：0 名称 / 1 修改日期 / 2 类型 / 3 大小
//   ascending：true 从小到大
static bool CompareEntries(const shell::ShellEntry& left,
                           const shell::ShellEntry& right,
                           int  column,
                           bool ascending,
                           bool recycleBin)
{
    // 系统项优先：升序系统项在前；降序反过来，非系统（桌面）项在前。
    if (left.isSystemItem != right.isSystemItem)
    {
        return ascending ? left.isSystemItem : !left.isSystemItem;
    }

    // 文件夹优先：升序文件夹在前；降序反过来，文件在前。
    // 例外：回收站按删除时间（日期列 column==1）排时，文件和文件夹混合排，不分组；
    // 回收站按名称/类型/大小排，以及普通目录，仍按文件夹在前、文件在后分组。
    const bool groupFolderFirst = !recycleBin || column != 1;
    if (groupFolderFirst && left.isFolder != right.isFolder)
    {
        return ascending ? left.isFolder : !left.isFolder;
    }

    // 驱动器按盘符字母排（C、D、E…），不按显示名：
    // 卷标各不相同的时候（"系统 (C:)"、"DATA (D:)"）按名字排会乱序，
    // 系统「此电脑」也是按盘符排的。
    // 只在按名称排（第 0 列）时算，两条都必须是驱动器（driveLetter 非 0）。
    if (column == 0 && left.driveLetter != 0 && right.driveLetter != 0 &&
        left.driveLetter != right.driveLetter)
    {
        const bool leftFirst = (left.driveLetter < right.driveLetter);
        return ascending ? leftFirst : !leftFirst;
    }

    int result = 0;

    switch (column)
    {
    case 1:   // 日期（回收站为删除时间，普通目录为修改时间）
    {
        uint64_t a = FileTimeValue(DateField(left, recycleBin));
        uint64_t b = FileTimeValue(DateField(right, recycleBin));
        if (a != b)
        {
            result = (a < b) ? -1 : 1;
        }
        break;
    }

    case 2:   // 类型
        result = ::StrCmpLogicalW(format::TypeText(left.fullPath, left.isFolder).c_str(),
                                  format::TypeText(right.fullPath, right.isFolder).c_str());
        break;

    case 3:   // 大小
        if (left.size != right.size)
        {
            result = (left.size < right.size) ? -1 : 1;
        }
        break;

    default:  // 名称
        result = ::StrCmpLogicalW(left.name.c_str(), right.name.c_str());
        break;
    }

    // 比出来一样大时再按名字排，保证每次排出来顺序都稳定
    if (result == 0)
    {
        result = ::StrCmpLogicalW(left.name.c_str(), right.name.c_str());
    }

    return ascending ? (result < 0) : (result > 0);
}

// ============================================================================
// 构造 / 析构
// ============================================================================

MainWindow::MainWindow()
    : m_pasteCancelRequested(std::make_shared<std::atomic<bool>>(false))
{
    // 把排序规则交给列表控件：新建文件夹后要按这个规则插到正确位置
    m_fileListView.SetComparator([this](const shell::ShellEntry& left, const shell::ShellEntry& right)
    {
        return CompareEntries(left, right, m_sortColumn, m_sortAscending, IsRecycleBinPath());
    });
}

MainWindow::~MainWindow()
{
    m_enumToken.Cancel();
    if (m_enumThread.joinable())
    {
        m_enumThread.join();
    }
    // A1：转入后台收尾的旧枚举线程在这里统一 join 兜底，避免线程还访问已销毁成员。
    for (auto& t : m_bgEnumThreads)
    {
        if (t.joinable())
        {
            t.join();
        }
    }
    m_bgEnumThreads.clear();

    // 等所有后台文件作业收尾（大文件正在复制时会等它结束，或者用户在进度框点了取消）
    {
        std::lock_guard<std::mutex> lock(m_jobsMutex);
        for (auto& job : m_jobs)
        {
            if (job->thread.joinable())
            {
                job->thread.join();
            }
        }
    }

    // 等后台「新建」项枚举收尾，再把菜单图标的取图线程收掉
    if (m_shellNewThread.joinable())
    {
        m_shellNewThread.join();
    }
    m_menuIcons.Shutdown();

    // 收尾后台网络盘容量池两条复用线程
    ShutdownDriveCapacityPool();

    if (m_hAccelerator != nullptr)
    {
        ::DestroyAcceleratorTable(m_hAccelerator);
        m_hAccelerator = nullptr;
    }

    if (m_hUiFont != nullptr)
    {
        ::DeleteObject(m_hUiFont);
        m_hUiFont = nullptr;
    }

    if (m_tabCloseFont != nullptr)
    {
        ::DeleteObject(m_tabCloseFont);
        m_tabCloseFont = nullptr;
    }

    // 进度条：摘掉状态栏子类化 + 还回任务栏接口
    m_pasteBar.Detach();
}

// ============================================================================
// 创建与消息循环
// ============================================================================

bool MainWindow::Create(HINSTANCE hInstance,
                        const std::wstring& initialPath,
                        const std::wstring& initialSelectFile,
                        bool restoreTabs)
{
    m_hInstance        = hInstance;
    m_startupPath      = initialPath;
    m_restoreTabsOnStartup = restoreTabs;
    m_startupSelectFile = initialSelectFile;

    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = &MainWindow::WindowProc;
    wc.hInstance     = hInstance;
    wc.hCursor       = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kWindowClassName;

    // 主窗口图标（标题栏左上角 + 任务栏）：用 exe 自己带的图标，
    // 取不到（比如资源没编进去）就退回系统默认的空白程序图标
    wc.hIcon = ::LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APPICON));
    if (wc.hIcon == nullptr)
    {
        wc.hIcon = ::LoadIconW(nullptr, IDI_APPLICATION);
    }

    // 小图标（16x16，标题栏和 Alt+Tab 用）
    int smallIconSize = ::GetSystemMetrics(SM_CXSMICON);
    wc.hIconSm = static_cast<HICON>(::LoadImageW(hInstance, MAKEINTRESOURCEW(IDI_APPICON),
                                                IMAGE_ICON, smallIconSize, smallIconSize,
                                                LR_DEFAULTCOLOR));
    if (wc.hIconSm == nullptr)
    {
        wc.hIconSm = ::LoadIconW(nullptr, IDI_APPLICATION);
    }

    if (!::RegisterClassExW(&wc))
    {
        return false;
    }

    // 配置必须在建窗口之前读：窗口开在哪儿、多大，要按上次关掉时的样子来。
    // （Load 是幂等的，后面 CreateChildControls 里再调一次不会重读磁盘）
    core::Settings::Instance().Load();

    int posX = 0;
    int posY = 0;
    int windowWidth  = kInitialWidth;
    int windowHeight = kInitialHeight;

    const core::WindowState& saved = core::Settings::Instance().Window();

    if (saved.valid)
    {
        RECT savedRect = { saved.x, saved.y, saved.x + saved.width, saved.y + saved.height };

        if (ui::IsWindowRectVisible(savedRect))
        {
            posX         = saved.x;
            posY         = saved.y;
            windowWidth  = saved.width;
            windowHeight = saved.height;
            m_startMaximized = saved.maximized;
        }
        else
        {
            Logger::Warn(L"上次的窗口位置已经不在任何显示器上了，改回居中开窗");
        }
    }

    // 已经有别的本程序窗口开着（典型场景：右键「在新窗口中打开」、Ctrl+双击文件夹）：
    // 新窗口相对那个窗口往右下错开，别叠在完全同一个位置上。
    //
    // 这段必须放在"首次运行居中"之前：级联算出来的位置也要算数，
    // 不能被居中逻辑再覆盖一次。
    bool cascaded = false;
    RECT cascadeBase = {};
    if (ui::FindExistingWindowRect(cascadeBase))
    {
        RECT target = ui::CascadeRectFromBase(cascadeBase);   // 往右下错开（放不下的那一轴不错开）
        ui::ClampRectToWorkArea(target);                      // 兜底：还出界就推回来

        posX         = target.left;
        posY         = target.top;
        windowWidth  = target.right - target.left;
        windowHeight = target.bottom - target.top;

        // 新窗口一律按普通（非最大化）状态开：基准窗口最大化时再开一个最大化窗口，
        // 等于把基准整个盖住，级联就白做了。
        m_startMaximized = false;
        cascaded         = true;

        Logger::Info(L"新窗口级联错开：" + std::to_wstring(posX) + L"," + std::to_wstring(posY));
    }

    if (!cascaded && posX == 0 && posY == 0 && !saved.valid)
    {
        // 首次运行：按屏幕居中
        int screenWidth  = ::GetSystemMetrics(SM_CXSCREEN);
        int screenHeight = ::GetSystemMetrics(SM_CYSCREEN);
        posX = (screenWidth  - windowWidth)  / 2;
        posY = (screenHeight - windowHeight) / 2;
    }

    m_hWnd = ::CreateWindowExW(
        WS_EX_APPWINDOW,
        kWindowClassName,
        kWindowTitleBase,
        WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX |
            WS_SYSMENU | WS_CLIPCHILDREN,
        posX, posY, windowWidth, windowHeight,
        nullptr, nullptr, hInstance,
        this);

    if (m_hWnd == nullptr)
    {
        return false;
    }

    // 注册回收站 Shell 变动通知（虚拟命名空间盯不了文件系统目录句柄，走这条）
    RegisterShellNotify();
    return true;
}

// ---------------------------------------------------------------------------
// 注册回收站的 Shell 变动通知
//
// 普通目录靠 ReadDirectoryChangesW 盯文件系统目录；回收站是 Shell 命名空间
// 虚拟路径，打不开目录句柄，那条路走不通。这里改走 SHChangeNotifyRegister：
// 绑回收站绝对 PIDL，递归接收条目增删 / 更新通知，收到后复用现有 250ms 防抖重扫。
// 主线程已 OleInitialize(STA)，注册前提满足；退出窗口在 WM_DESTROY 反注册。
// ---------------------------------------------------------------------------
void MainWindow::RegisterShellNotify()
{
    // 取回收站绝对 PIDL（CSIDL_BITBUCKET）
    LPITEMIDLIST binPidl = nullptr;
    HRESULT hr = ::SHGetSpecialFolderLocation(nullptr, CSIDL_BITBUCKET, &binPidl);
    if (FAILED(hr) || binPidl == nullptr)
    {
        Logger::Warn(L"回收站通知：取回收站 PIDL 失败，不监听外部变动");
        return;
    }

    SHChangeNotifyEntry entry = {};
    entry.pidl       = binPidl;
    entry.fRecursive = TRUE;   // 递归：回收站里各条目变化都要收到

    // 中断级 + Shell 级通知，事件全收；消息回到本窗口走 WM_APP_SHELL_NOTIFY
    m_shellNotifyId = static_cast<ULONG_PTR>(::SHChangeNotifyRegister(
        m_hWnd,
        SHCNRF_InterruptLevel | SHCNRF_ShellLevel | SHCNRF_RecursiveInterrupt,
        SHCNE_ALLEVENTS,
        WM_APP_SHELL_NOTIFY,
        1,
        &entry));

    // 注册内部会复制需要的 PIDL，这里释放自己这份
    ::CoTaskMemFree(binPidl);

    if (m_shellNotifyId == 0)
    {
        Logger::Warn(L"回收站通知：SHChangeNotifyRegister 注册失败");
    }
    else
    {
        Logger::Info(L"回收站通知：已注册 Shell 变动监听");
    }
}

void MainWindow::UnregisterShellNotify()
{
    if (m_shellNotifyId != 0)
    {
        ::SHChangeNotifyDeregister(static_cast<ULONG>(m_shellNotifyId));
        m_shellNotifyId = 0;
    }
}

void MainWindow::Show(int nCmdShow)
{
    if (m_hWnd == nullptr)
    {
        return;
    }

    // 上次关窗口时是最大化的，就还按最大化打开
    if (m_startMaximized)
    {
        nCmdShow = SW_SHOWMAXIMIZED;
    }

    ::ShowWindow(m_hWnd, nCmdShow);
    ::UpdateWindow(m_hWnd);
}

int MainWindow::RunMessageLoop()
{
    MSG msg = {};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        // 正在粘贴「虚拟文件」（远程桌面那类）时，ESC 就是取消粘贴。
        // 这种文件内容是从剪贴板现传的，取消后后台会把写了一半的文件删掉。
        if (m_pasteInProgress.load() && msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE)
        {
            if (m_pasteCancelRequested != nullptr)
            {
                m_pasteCancelRequested->store(true);
            }

            m_pasteBar.SetText(L"正在取消粘贴…");

            continue;   // 这条 ESC 就吃掉，不再往下面分发
        }

        // 地址栏正在手工打字时，Ctrl+C / Ctrl+V 应该作用于输入框，
        // 不能被我下面的快捷键表抢走
        bool editingInAddressBar = false;
        HWND focus = ::GetFocus();
        if (focus != nullptr)
        {
            wchar_t className[64] = {};
            ::GetClassNameW(focus, className, 64);
            if (::wcscmp(className, L"Edit") == 0)
            {
                editingInAddressBar = true;
            }
        }

        if (!editingInAddressBar && m_hAccelerator != nullptr &&
            ::TranslateAcceleratorW(m_hWnd, m_hAccelerator, &msg))
        {
            continue;
        }

        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

// ============================================================================
// DPI 缩放
// ============================================================================

int MainWindow::Scale(int value) const
{
    UINT dpi = 96;
    if (m_hWnd != nullptr)
    {
        dpi = ::GetDpiForWindow(m_hWnd);
        if (dpi == 0)
        {
            dpi = 96;
        }
    }
    return ::MulDiv(value, static_cast<int>(dpi), 96);
}

// ============================================================================
// 子控件创建
// ============================================================================

void MainWindow::CreateChildControls()
{
    // 配置文件先读进来（固定区要靠它显示，窗口大小那些以后也用它）
    core::Settings::Instance().Load();

    // 需求八：沿用上次关掉时记住的回收站撤销分支；配置里没记过默认 1（保守跳转）
    m_recycleBranch = core::Settings::Instance().RecycleBranch();

    // ---------------- 1. 字体 ----------------
    NONCLIENTMETRICSW metrics = {};
    metrics.cbSize = sizeof(metrics);
    if (::SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0))
    {
        m_hUiFont = ::CreateFontIndirectW(&metrics.lfMessageFont);
    }
    if (m_hUiFont == nullptr)
    {
        m_hUiFont = static_cast<HFONT>(::GetStockObject(DEFAULT_GUI_FONT));
    }

    // 标签关闭按钮的 × 比正文大一点，命中区域也更大
    {
        LOGFONTW closeFont = {};
        if (::GetObjectW(m_hUiFont, sizeof(closeFont), &closeFont) != 0)
        {
            closeFont.lfHeight = ::MulDiv(closeFont.lfHeight, 140, 100);
            closeFont.lfWeight = FW_NORMAL;
            m_tabCloseFont = ::CreateFontIndirectW(&closeFont);
        }
    }

    // ---------------- 2. 文件列表 ----------------
    if (!m_fileListView.Create(m_hWnd, m_hInstance))
    {
        Logger::Error(L"文件列表控件创建失败");
    }
    m_fileListView.SetActivateCallback([this](size_t index, bool openInNewWindow)
    {
        // 按住 Ctrl 双击文件夹 = 在新窗口打开（跟右键那个菜单项一个效果）
        if (openInNewWindow && ActivateItemInNewWindow(index))
        {
            return;
        }

        OnItemActivated(index);
    });
    m_fileListView.SetContextMenuCallback([this](POINT screenPoint)
    {
        ShowContextMenu(screenPoint);
    });
    m_fileListView.SetColumnClickCallback([this](int column)
    {
        OnColumnClick(column);
    });
    m_fileListView.SetRenameCallback([this](size_t index, const std::wstring& newName)
    {
        DoRename(index, newName);
    });

    // ---------------- 2b. 左侧导航栏 ----------------
    if (!m_navigationPane.Create(m_hWnd, m_hInstance, &m_iconCache))
    {
        Logger::Warn(L"左侧导航栏创建失败，界面仍可用");
    }
    else
    {
        // 点导航栏里的「桌面」「下载」「C:」→ 进目录；点固定区里的程序 → 启动它
        m_navigationPane.SetNavigateCallback([this](const std::wstring& path, bool isFolderLike)
        {
            OpenPinnedOrFolder(path, isFolderLike);
        });

        // 固定区：先把配置文件里记着的那些显示出来（第一次运行时是空的，显示提示行）
        m_navigationPane.SetPinnedItems(core::Settings::Instance().PinnedItems());

        // 左栏右键：导航栏只负责"右键了哪个节点"，菜单和命令都在 ShowNavigationContextMenu 里
        m_navigationPane.SetContextMenuCallback(
            [this](const std::wstring& path, bool isPinned, bool isFolder, POINT screenPoint)
        {
            ShowNavigationContextMenu(path, isPinned, isFolder, screenPoint);
        });
    }

    // ---------------- 3. 导航按钮（自绘扁平按钮，无边框、无白底） ----------------
    // 底色统一用顶部工具条的 248 灰，否则按钮区域会出现一块白底
    const COLORREF toolbarColor = RGB(248, 248, 248);

    m_homeButton.Create(m_hWnd, kControlIdHome, FlatButton::ArrowKind::Home, m_hInstance);
    m_homeButton.SetBackgroundColor(toolbarColor);

    m_backButton.Create(m_hWnd, kControlIdBack, FlatButton::ArrowKind::Back, m_hInstance);
    m_backButton.SetBackgroundColor(toolbarColor);

    m_forwardButton.Create(m_hWnd, kControlIdForward, FlatButton::ArrowKind::Forward, m_hInstance);
    m_forwardButton.SetBackgroundColor(toolbarColor);

    m_upButton.Create(m_hWnd, kControlIdUp, FlatButton::ArrowKind::Up, m_hInstance);
    m_upButton.SetBackgroundColor(toolbarColor);

    m_refreshButton.Create(m_hWnd, kControlIdRefresh, FlatButton::ArrowKind::Refresh, m_hInstance);
    m_refreshButton.SetBackgroundColor(toolbarColor);

    // 计算机图标：贴在地址栏左端，白色底，和路径的白底连成一片
    m_thisPcButton.Create(m_hWnd, kControlIdThisPc, FlatButton::ArrowKind::Computer, m_hInstance);
    m_thisPcButton.SetBackgroundColor(RGB(255, 255, 255));

    // 设置：贴在地址栏右端（齿轮），底色用工具条的 248 灰
    m_settingsButton.Create(m_hWnd, kControlIdSettings, FlatButton::ArrowKind::Gear, m_hInstance);
    m_settingsButton.SetBackgroundColor(toolbarColor);

    // 新建文件夹 / 新建文件：排在齿轮左边，底色同样用工具条的 248 灰。
    //   新建文件夹 → 直接在当前目录建一个文件夹（等同右键「新建文件夹」）
    //   新建文件   → 在按钮下方弹出和右键一样的「新建」菜单（文本、PDF、WPS PDF……）
    m_newFolderButton.Create(m_hWnd, kControlIdNewFolder, FlatButton::ArrowKind::NewFolder, m_hInstance);
    m_newFolderButton.SetBackgroundColor(toolbarColor);

    m_newFileButton.Create(m_hWnd, kControlIdNewFile, FlatButton::ArrowKind::NewFile, m_hInstance);
    m_newFileButton.SetBackgroundColor(toolbarColor);

    // ---------------- 4. 地址栏（分段可点击） ----------------
    if (m_addressBar.Create(m_hWnd, kControlIdAddress, m_hInstance))
    {
        if (m_hUiFont != nullptr)
        {
            m_addressBar.SetFont(m_hUiFont);
        }

        // 点了某一段（比如 "C:" 或 "Windows"）就跳到那个目录
        m_addressBar.SetNavigateCallback([this](const std::wstring& path)
        {
            // 回车提交时编辑框还没收起（失败要保留编辑框染红）；点分段跳转时
            // 本来就不在编辑态。记下来源，枚举失败时按这个决定要不要染红编辑框。
            m_navFromEdit = m_addressBar.IsEditing();
            NavigateToPath(path);
        });
    }
    else
    {
        Logger::Warn(L"地址栏控件创建失败");
    }

    // ---------------- 5. 状态栏 ----------------
    m_hStatusBar = ::CreateWindowExW(
        0,
        STATUSCLASSNAMEW,
        nullptr,
        // 带 WS_CLIPSIBLINGS：右端叠着 ＋/－ 两个兄弟按钮，状态栏重绘（改文字、进度条）
        // 时不能画到按钮身上，否则按钮会被状态栏底色盖掉
        WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP | WS_CLIPSIBLINGS,
        0, 0, 0, 0, m_hWnd,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(1005)),
        m_hInstance, nullptr);

    if (m_hUiFont != nullptr)
    {
        ::SendMessageW(m_hStatusBar, WM_SETFONT, reinterpret_cast<WPARAM>(m_hUiFont), TRUE);
    }

    // 状态栏跟随系统视觉主题
    m_pasteBar.Attach(m_hWnd, m_hStatusBar);

    // ---------------- 5.1 状态栏右端两个视图按钮 ----------------
    // 两个按钮是主窗口的子控件，叠在状态栏右端（缩放手柄左侧）；因为创建得比状态栏晚，
    // 自然压在状态栏上面（同级子窗口后创建的在上层），布局时还会再显式提到最上层兜底。
    // 左边是列表图标（一下回到最小档，见 StepViewToMinimum），
    // 右边是缩略图图标（逐档放大，见 StepViewZoom）。
    // 底色取系统按钮面灰色（跟状态栏一致），悬停/按下色比底色深一档，否则 240 悬停在 240 上看不出反馈。
    const COLORREF statusBgColor = ::GetSysColor(COLOR_BTNFACE);
    m_zoomInButton.Create(m_hWnd, kControlIdZoomIn, FlatButton::ArrowKind::ZoomIn, m_hInstance);
    m_zoomInButton.SetBackgroundColor(statusBgColor);
    m_zoomInButton.SetHoverColors(RGB(228, 228, 228), RGB(210, 210, 210));

    m_zoomOutButton.Create(m_hWnd, kControlIdZoomOut, FlatButton::ArrowKind::ViewList, m_hInstance);
    m_zoomOutButton.SetBackgroundColor(statusBgColor);
    m_zoomOutButton.SetHoverColors(RGB(228, 228, 228), RGB(210, 210, 210));

    // ---------------- 6. 键盘快捷键 ----------------
    // 用系统的加速键表，好处是不用去拦截每个控件的按键消息
    //
    // 【重要·条目顺序】
    // TranslateAccelerator 是按表序逐个匹配、第一个命中就用的。实测发现：
    //   带不带修饰键的两条如果键码相同，"不带修饰键"的那条会把"带 Shift 的"一起吃掉
    //   （比如 Shift+Delete 落到了普通 Delete，Ctrl+Shift+C 落到了普通 Ctrl+C）。
    // 因此凡是存在"修饰键子集"关系的组合，一律把**修饰键更多的排在前面**。
    ACCEL accelerators[] =
    {
        // 复制文件路径（Ctrl+Shift+C）——必须排在 Ctrl+C 之前，否则会被 Ctrl+C 抢走
        { static_cast<BYTE>(FCONTROL | FSHIFT | FVIRTKEY), 'C', kCommandCopyPath },
        { static_cast<BYTE>(FCONTROL | FVIRTKEY), 'C',       kCommandCopy },
        { static_cast<BYTE>(FCONTROL | FVIRTKEY), 'X',       kCommandCut },
        { static_cast<BYTE>(FCONTROL | FVIRTKEY), 'V',       kCommandPaste },
        // 永久删除（Shift+Delete）——必须排在普通 Delete 之前，否则会被普通 Delete 抢走
        { static_cast<BYTE>(FSHIFT | FVIRTKEY),   VK_DELETE, kCommandDeletePermanent },
        { static_cast<BYTE>(FVIRTKEY),            VK_DELETE, kCommandDelete },
        { static_cast<BYTE>(FVIRTKEY),            VK_F5,     kCommandRefresh },
        { static_cast<BYTE>(FCONTROL | FSHIFT | FVIRTKEY), 'N', kCommandNewFolder },
        { static_cast<BYTE>(FCONTROL | FVIRTKEY), 'A',       kCommandSelectAll },
        { static_cast<BYTE>(FVIRTKEY),            VK_BACK,   kCommandGoUp },
        { static_cast<BYTE>(FVIRTKEY),            VK_F2,     kCommandRename },
        // 撤销 / 恢复：键盘发的是"键盘专用命令"，右键菜单发的是普通命令。
        // 拆开是为了让批量重命名只能从菜单撤销，Ctrl+Z 不响应它（见 PerformUndo 里的判断）
        { static_cast<BYTE>(FCONTROL | FVIRTKEY), 'Z',       kCommandUndoKeyboard },
        { static_cast<BYTE>(FCONTROL | FVIRTKEY), 'Y',       kCommandRedoKeyboard },

        // ---- 2026-11-18 新增：对齐 Windows 11 资源管理器的常用快捷键 ----
        // 说明：这几个都是"窗口级"快捷键，只在焦点不在输入框时生效
        //       （消息循环里已经判断过，焦点在 Edit 时整张表都会跳过）。
        { static_cast<BYTE>(FCONTROL | FVIRTKEY), 'N', kCommandNewWindow },    // 新窗口
        { static_cast<BYTE>(FCONTROL | FVIRTKEY), 'T', kCommandNewTab },       // 新标签（桌面 / Home）
        { static_cast<BYTE>(FCONTROL | FVIRTKEY), 'W', kCommandCloseWindow },  // 关闭当前标签
        { static_cast<BYTE>(FCONTROL | FSHIFT | FVIRTKEY), VK_TAB, kCommandPrevTab },
        { static_cast<BYTE>(FCONTROL | FVIRTKEY), VK_TAB, kCommandNextTab },
        { static_cast<BYTE>(FALT | FVIRTKEY), VK_LEFT,  kCommandGoBackKey },   // Alt+← 后退
        { static_cast<BYTE>(FALT | FVIRTKEY), VK_RIGHT, kCommandGoForwardKey },// Alt+→ 前进
        { static_cast<BYTE>(FALT | FVIRTKEY), VK_UP,    kCommandGoUp },        // Alt+↑ 上一级
        { static_cast<BYTE>(FALT | FVIRTKEY), 'D', kCommandFocusAddressBar },  // Alt+D 焦点到地址栏
        { static_cast<BYTE>(FCONTROL | FVIRTKEY), 'L', kCommandFocusAddressBar }, // Ctrl+L 同上
        { static_cast<BYTE>(FALT | FVIRTKEY), VK_RETURN, kCommandProperties }, // Alt+Enter 属性
        // 注意：Shift+Delete 的条目放在表头上方、普通 Delete 之前（顺序见本表开头的说明）
        // Ctrl+加号：列宽自适应。数字键盘的 + 是 VK_ADD，主键盘的 +/= 是 VK_OEM_PLUS，两个都认
        { static_cast<BYTE>(FCONTROL | FVIRTKEY), VK_ADD, kCommandAutoFitColumns },
        { static_cast<BYTE>(FCONTROL | FVIRTKEY), VK_OEM_PLUS, kCommandAutoFitColumns },
    };

    m_hAccelerator = ::CreateAcceleratorTableW(accelerators, ARRAYSIZE(accelerators));
    if (m_hAccelerator == nullptr)
    {
        Logger::Warn(L"快捷键表创建失败，键盘操作不可用");
    }
}

// ============================================================================
// 窗口过程
// ============================================================================

LRESULT CALLBACK MainWindow::WindowProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    MainWindow* self = nullptr;

    if (msg == WM_NCCREATE)
    {
        CREATESTRUCTW* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<MainWindow*>(cs->lpCreateParams);
        if (self != nullptr)
        {
            self->m_hWnd = hWnd;
            ::SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    }
    else
    {
        self = reinterpret_cast<MainWindow*>(::GetWindowLongPtrW(hWnd, GWLP_USERDATA));
    }

    if (self != nullptr)
    {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}

LRESULT MainWindow::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    // --------------------------------------------------------------
    // 别的窗口把"打开这个目录"的请求转过来（跨进程 WM_COPYDATA）
    //
    // 对方问"你是不是正停在这个目录"，是就拉前自己并回 1，对方收到 1 就不再
    // 开新窗口；不是就回 0，对方继续问下一个窗口。
    // --------------------------------------------------------------
    case WM_COPYDATA:
    {
        const COPYDATASTRUCT* data = reinterpret_cast<const COPYDATASTRUCT*>(lParam);

        // SHOpenFolderAndSelectItems 的私有协议：0xE32EE32E
        // 内容依次是「子项数量 + flags + 一串子项 PIDL」。
        // 只解析 + 选中，立刻返回，别让调用方的 UI 线程等我们。
        if (m_shellWindowHost && m_shellWindowHost->IsRegistered() &&
            data != nullptr && data->dwData == 0xE32EE32E &&
            data->lpData != nullptr && data->cbData >= 2 * sizeof(ULONG))
        {
            HandleShellSelectRequest(data->lpData, data->cbData);
            return TRUE;
        }

        if (data != nullptr && data->dwData == ui::kRelayRequestMagic &&
            data->lpData != nullptr && data->cbData >= sizeof(ui::RelayRequest))
        {
            const ui::RelayRequest* request = static_cast<const ui::RelayRequest*>(data->lpData);

            if (ui::IsSameFolder(m_history.Current(), request->folder))
            {
                const std::wstring selectFile =
                    (request->selectFile[0] != 0) ? std::wstring(request->selectFile) : std::wstring();

                ActivateFromRelay(selectFile);
                return 1;   // 告诉发送方：这个请求我接了
            }
        }

        // 单实例模式：在现有窗口里新开一个标签（不要求目录相同）
        if (data != nullptr && data->dwData == ui::kRelayOpenTabMagic &&
            data->lpData != nullptr && data->cbData >= sizeof(ui::RelayRequest))
        {
            const ui::RelayRequest* request = static_cast<const ui::RelayRequest*>(data->lpData);
            const std::wstring folder = request->folder;
            const std::wstring selectFile =
                (request->selectFile[0] != 0) ? std::wstring(request->selectFile) : std::wstring();

            if (!folder.empty())
            {
                NewTab(folder);
                if (!selectFile.empty())
                {
                    m_pendingSelection = { selectFile };
                }
                ::ShowWindow(m_hWnd, SW_SHOW);
                ui::ForceForegroundWindow(m_hWnd);
            }
            return 1;
        }

        return 0;
    }


    case WM_GETMINMAXINFO:
    {
        // WS_POPUP 默认最大化会铺满整个屏幕（盖住任务栏），这里改成工作区。
        // 窗口矩形往外扩一圈边框，客户区正好等于工作区。
        MINMAXINFO* info = reinterpret_cast<MINMAXINFO*>(lParam);
        MONITORINFO monitor = {};
        monitor.cbSize = sizeof(monitor);
        if (info != nullptr &&
            ::GetMonitorInfoW(::MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTONEAREST), &monitor))
        {
            const int frame = ::GetSystemMetrics(SM_CXSIZEFRAME) +
                              ::GetSystemMetrics(SM_CXPADDEDBORDER) - 1;
            info->ptMaxPosition.x = monitor.rcWork.left - monitor.rcMonitor.left - frame;
            info->ptMaxPosition.y = monitor.rcWork.top - monitor.rcMonitor.top - frame;
            info->ptMaxSize.x = (monitor.rcWork.right - monitor.rcWork.left) + frame * 2;
            info->ptMaxSize.y = (monitor.rcWork.bottom - monitor.rcWork.top) + frame * 2;
        }
        break;
    }

    case WM_NCHITTEST:
    {
        // 边框/角落交给系统原生 sizing loop
        const LRESULT nativeHit = ::DefWindowProcW(m_hWnd, WM_NCHITTEST, wParam, lParam);
        if (nativeHit != HTCLIENT)
        {
            return nativeHit;
        }

        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ::ScreenToClient(m_hWnd, &pt);

        RECT clientRect = {};
        ::GetClientRect(m_hWnd, &clientRect);
        LayoutWindowButtons(clientRect);

        if (pt.y < TabBarHeight())
        {
            const int button = HitTestWindowButton(pt);
            if (button == 0) { return HTMINBUTTON; }
            if (button == 1) { return HTMAXBUTTON; }
            if (button == 2) { return HTCLOSE; }

            if (pt.x < clientRect.right - Scale(46) * 3)
            {
                bool closeButton = false;
                if (HitTestTab(pt, closeButton) >= 0 ||
                    ::PtInRect(&m_tabPlusRect, pt) ||
                    ::PtInRect(&m_tabLeftRect, pt) ||
                    ::PtInRect(&m_tabRightRect, pt))
                {
                    return HTCLIENT;
                }
            }
            return HTCAPTION;
        }
        return HTCLIENT;
    }

    case WM_NCLBUTTONDOWN:
    {
        // 标题栏三按钮：按下只记候选并画加深态，松开仍停在按钮内才触发
        int pressed = -1;
        if (wParam == HTMINBUTTON)       { pressed = 0; }
        else if (wParam == HTMAXBUTTON)  { pressed = 1; }
        else if (wParam == HTCLOSE)      { pressed = 2; }

        if (pressed >= 0)
        {
            m_windowButtonPressed = pressed;
            const RECT* rect = (pressed == 0) ? &m_minButtonRect
                             : (pressed == 1) ? &m_maxButtonRect
                             : &m_closeButtonRect;
            if (rect != nullptr && !::IsRectEmpty(rect))
            {
                ::InvalidateRect(m_hWnd, rect, FALSE);
            }
            return 0;
        }
        break;
    }

    case WM_NCMOUSEMOVE:
    {
        if (m_resizingWindow)
        {
            UpdateWindowResize();
            return 0;
        }

        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ::ScreenToClient(m_hWnd, &pt);

        const int button = HitTestWindowButton(pt);
        if (button != m_windowButtonHover)
        {
            const int oldButton = m_windowButtonHover;
            m_windowButtonHover = button;

            auto buttonRect = [&](int index) -> const RECT*
            {
                if (index == 0) { return &m_minButtonRect; }
                if (index == 1) { return &m_maxButtonRect; }
                if (index == 2) { return &m_closeButtonRect; }
                return nullptr;
            };

            RECT dirty = {};
            bool hasDirty = false;
            const RECT* oldRect = buttonRect(oldButton);
            const RECT* newRect = buttonRect(button);
            if (oldRect != nullptr && !::IsRectEmpty(oldRect))
            {
                dirty = *oldRect;
                hasDirty = true;
            }
            if (newRect != nullptr && !::IsRectEmpty(newRect))
            {
                if (!hasDirty) { dirty = *newRect; hasDirty = true; }
                else { RECT merged = {}; ::UnionRect(&merged, &dirty, newRect); dirty = merged; }
            }
            if (hasDirty)
            {
                ::InvalidateRect(m_hWnd, &dirty, FALSE);
            }
        }

        if (!m_windowButtonTracking)
        {
            TRACKMOUSEEVENT track = {};
            track.cbSize = sizeof(track);
            track.dwFlags = TME_LEAVE | TME_NONCLIENT;
            track.hwndTrack = m_hWnd;
            ::TrackMouseEvent(&track);
            m_windowButtonTracking = true;
        }
        break;
    }

    case WM_NCLBUTTONUP:
    {
        if (m_resizingWindow)
        {
            m_resizingWindow = false;
            ::ReleaseCapture();
            return 0;
        }

        // 标题栏三按钮松开：仍停在原按钮内才触发，拖出松开不动作
        if (m_windowButtonPressed >= 0)
        {
            const int pressed = m_windowButtonPressed;
            m_windowButtonPressed = -1;

            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ::ScreenToClient(m_hWnd, &pt);
            const int inside = HitTestWindowButton(pt);

            const RECT* rect = (pressed == 0) ? &m_minButtonRect
                             : (pressed == 1) ? &m_maxButtonRect
                             : &m_closeButtonRect;
            if (rect != nullptr && !::IsRectEmpty(rect))
            {
                ::InvalidateRect(m_hWnd, rect, FALSE);
            }

            if (inside == pressed)
            {
                ActivateWindowButton(pressed);
            }
        }
        break;
    }

    case WM_NCMOUSELEAVE:
        m_windowButtonTracking = false;
        if (m_windowButtonPressed >= 0)
        {
            m_windowButtonPressed = -1;
        }
        if (m_windowButtonHover != -1)
        {
            const int oldButton = m_windowButtonHover;
            m_windowButtonHover = -1;

            const RECT* oldRect = (oldButton == 0) ? &m_minButtonRect
                                : (oldButton == 1) ? &m_maxButtonRect
                                : (oldButton == 2) ? &m_closeButtonRect
                                : nullptr;
            if (oldRect != nullptr && !::IsRectEmpty(oldRect))
            {
                ::InvalidateRect(m_hWnd, oldRect, FALSE);
            }
        }
        break;

    case WM_NCRBUTTONUP:
        if (wParam == HTCAPTION)
        {
            HMENU menu = ::GetSystemMenu(m_hWnd, FALSE);
            if (menu != nullptr)
            {
                POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                ::SetForegroundWindow(m_hWnd);
                const UINT command = ::TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                                      pt.x, pt.y, 0, m_hWnd, nullptr);
                ::PostMessageW(m_hWnd, WM_NULL, 0, 0);
                if (command != 0)
                {
                    ::PostMessageW(m_hWnd, WM_SYSCOMMAND, command, 0);
                }
            }
            return 0;
        }
        break;

    // --------------------------------------------------------------
    // 创建
    // --------------------------------------------------------------
    case WM_CREATE:
        OnCreate();
        return 0;

    // --------------------------------------------------------------
    // 尺寸变化
    // --------------------------------------------------------------
    case WM_SHOWWINDOW:
        if (!m_tabs.empty())
        {
            if (wParam == FALSE)
            {
                // 隐藏到托盘前：把当前结果存进活动标签，再只保留这一份缓存
                m_cacheHiddenOnly = true;
                SaveActiveTab();
            }
            else
            {
                // 重新显示后：访问过的标签尽量都保留（总条目仍有上限）
                m_cacheHiddenOnly = false;
                TrimTabCache();
            }
        }
        return 0;

    case WM_SIZE:
        LayoutChildren();

        // 正在粘贴虚拟文件时，状态栏宽度变了，进度条要重新摆位（不然会错位/被截断）
        if (m_pasteInProgress.load())
        {
            m_pasteBar.Layout();
        }

        // 窗口宽度变了，「此电脑」平铺一行能放几块卡片就变了，
        // 分组标题后面的占位格数要跟着重算，否则标题行填不满、卡片会乱跑。
        RefreshThisPcGrouping();

        // 普通目录分组：按新的一行格数重排占位格（此电脑已在上面处理）。
        RelayoutGroupingAfterResize();
        return 0;

    // --------------------------------------------------------------
    // 绘制：地址栏下面那条横线、左栏右边那条竖线
    // --------------------------------------------------------------
    case WM_ERASEBKGND:
        // 背景我们已经在 WM_PAINT 里整块铺过了，这里直接说"擦好了"，
        // 少一次闪烁（拖动分隔线时尤其明显）
        return 1;

    case WM_PAINT:
    {
        PAINTSTRUCT paint = {};
        HDC hdc = ::BeginPaint(m_hWnd, &paint);

        RECT clientRect = {};
        ::GetClientRect(m_hWnd, &clientRect);

        // 控件之间的缝隙是父窗口自己的地盘，先铺一层底色
        ::FillRect(hdc, &clientRect, ::GetSysColorBrush(COLOR_WINDOW));

        // 顶部工具条（按钮 + 地址栏那一行）用浅灰底（248,248,248），
        // 只有地址栏那块本身仍然是白底（它自己画），这样"路径区"才显得是独立一块
        if (!::IsRectEmpty(&m_addressDividerRect))
        {
            RECT topRect = clientRect;
            topRect.bottom = m_addressDividerRect.top;

            HBRUSH topBrush = ::CreateSolidBrush(RGB(248, 248, 248));
            ::FillRect(hdc, &topRect, topBrush);
            ::DeleteObject(topBrush);
        }

        // 顶部标签栏：先画到内存位图再一次性贴上去，避免鼠标划过时闪
        const int tabHeight = TabBarHeight();
        if (tabHeight > 0 && clientRect.right > 0)
        {
            HDC memDc = ::CreateCompatibleDC(hdc);
            HBITMAP memBitmap = (memDc != nullptr)
                ? ::CreateCompatibleBitmap(hdc, clientRect.right, tabHeight)
                : nullptr;

            if (memDc != nullptr && memBitmap != nullptr)
            {
                HGDIOBJ oldBitmap = ::SelectObject(memDc, memBitmap);
                DrawTabBar(memDc, clientRect);
                ::BitBlt(hdc, 0, 0, clientRect.right, tabHeight, memDc, 0, 0, SRCCOPY);

                ::SelectObject(memDc, oldBitmap);
                ::DeleteObject(memBitmap);
                ::DeleteDC(memDc);
            }
            else
            {
                if (memBitmap != nullptr) { ::DeleteObject(memBitmap); }
                if (memDc != nullptr) { ::DeleteDC(memDc); }
                DrawTabBar(hdc, clientRect);
            }
        }

        // 地址栏下面那条横线（把上面的路径和下面的文件区分开）
        if (!::IsRectEmpty(&m_addressDividerRect))
        {
            ::FillRect(hdc, &m_addressDividerRect, ::GetSysColorBrush(COLOR_3DLIGHT));
        }

        // 左栏和文件列表中间那条竖线
        if (m_paneVisible && !::IsRectEmpty(&m_paneDividerRect))
        {
            ::FillRect(hdc, &m_paneDividerRect, ::GetSysColorBrush(COLOR_3DLIGHT));
        }

        // ---- 作业状态横条（状态栏正上方，逐条填色 + 居中文案）----
        {
            const auto stripItems = CollectStatusStripItems();
            if (!stripItems.empty())
            {
                const int stripHeight = Scale(22);
                HFONT oldFont = reinterpret_cast<HFONT>(::SelectObject(hdc, m_hUiFont));
                ::SetBkMode(hdc, TRANSPARENT);

                for (size_t i = 0; i < stripItems.size(); ++i)
                {
                    RECT r = m_statusStripRect;
                    r.top    = m_statusStripRect.top + static_cast<int>(i) * stripHeight;
                    r.bottom = m_statusStripRect.top + static_cast<int>(i + 1) * stripHeight;

                    // 按类别取底色 / 文字色（文案本身不随类别变）
                    COLORREF back      = RGB(255, 255, 255);
                    COLORREF textColor = RGB(32, 32, 32);
                    switch (stripItems[i].kind)
                    {
                        case StatusStripKind::Copy:            back = RGB(226, 244, 226); textColor = RGB(0, 120, 60); break;
                        case StatusStripKind::Move:            back = RGB(221, 235, 247); textColor = RGB(0, 80, 160); break;
                        case StatusStripKind::DeleteTrash:     back = RGB(255, 242, 204); textColor = RGB(176, 110, 0); break;
                        case StatusStripKind::DeletePermanent: back = RGB(252, 229, 229); textColor = RGB(178, 34, 34); break;
                        case StatusStripKind::Restore:         back = RGB(214, 240, 240); textColor = RGB(0, 110, 110); break;
                        case StatusStripKind::EmptyBin:        back = RGB(252, 229, 229); textColor = RGB(178, 34, 34); break;
                        case StatusStripKind::ReadingBin:      back = RGB(248, 218, 218); textColor = RGB(160, 24, 24); break;
                        case StatusStripKind::Loading:          back = RGB(234, 239, 245); textColor = RGB(74, 90, 116); break;
                    }

                    HBRUSH backBrush = ::CreateSolidBrush(back);
                    ::FillRect(hdc, &r, backBrush);
                    ::DeleteObject(backBrush);

                    ::SetTextColor(hdc, textColor);
                    ::DrawTextW(hdc, stripItems[i].text.c_str(), -1, &r,
                                DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                    // 条与条之间 1px 细分隔线（最底一条不画）
                    if (i + 1 < stripItems.size())
                    {
                        RECT line = r;
                        line.top    = r.bottom - 1;
                        line.bottom = r.bottom;
                        ::FillRect(hdc, &line, ::GetSysColorBrush(COLOR_3DLIGHT));
                    }
                }

                ::SelectObject(hdc, oldFont);
            }
        }

        ::EndPaint(m_hWnd, &paint);
        return 0;
    }

    // --------------------------------------------------------------
    // 中间那条竖线：鼠标移上去变成左右箭头，按住能拖着改左栏宽度
    // --------------------------------------------------------------
    case WM_SETCURSOR:
    {
        if (LOWORD(lParam) == HTCLIENT)
        {
            POINT pt = {};
            ::GetCursorPos(&pt);
            ::ScreenToClient(m_hWnd, &pt);

            if (IsOnPaneDivider(pt.x))
            {
                ::SetCursor(::LoadCursorW(nullptr, IDC_SIZEWE));
                return TRUE;
            }
        }
        break;
    }

    case WM_LBUTTONDOWN:
    {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };

        if (pt.y < TabBarHeight())
        {
            if (::PtInRect(&m_tabLeftRect, pt))
            {
                ScrollTabs(-Scale(120));
                return 0;
            }
            if (::PtInRect(&m_tabRightRect, pt))
            {
                ScrollTabs(Scale(120));
                return 0;
            }

            bool closeButton = false;
            const int tabIndex = HitTestTab(pt, closeButton);
            if (tabIndex >= 0)
            {
                if (closeButton)
                {
                    // 关闭 ×：按下只记候选并抓住鼠标，松开仍停在该 × 上才关标签
                    m_closeTabPressed = tabIndex;
                    ::SetCapture(m_hWnd);
                    if (tabIndex < static_cast<int>(m_tabRects.size()))
                    {
                        ::InvalidateRect(m_hWnd, &m_tabRects[tabIndex], FALSE);
                    }
                    return 0;
                }

                m_tabDragIndex = tabIndex;
                m_tabDragStartX = pt.x;
                m_tabDragging = false;
                ::SetCapture(m_hWnd);
                return 0;
            }

            if (::PtInRect(&m_tabPlusRect, pt))
            {
                // 标签栏「+」：新标签默认落在本程序的顶层桌面容器（界面标题显示 Home）
                NewTab(shell::kTopDesktopPath);
            }
            return 0;
        }

        int x = static_cast<short>(LOWORD(lParam));
        if (IsOnPaneDivider(x))
        {
            m_draggingSplitter = true;
            ::SetCapture(m_hWnd);   // 抓住鼠标，拖出窗口范围也能继续跟手
            return 0;
        }
        break;
    }

    case WM_MBUTTONDOWN:
    {
        m_middleTabCandidate = -1;
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (pt.y < TabBarHeight())
        {
            bool closeButton = false;
            const int tabIndex = HitTestTab(pt, closeButton);
            if (tabIndex >= 0)
            {
                m_middleTabCandidate = tabIndex;
            }
        }
        return 0;
    }

    case WM_MBUTTONUP:
    {
        const int candidate = m_middleTabCandidate;
        m_middleTabCandidate = -1;

        if (candidate >= 0)
        {
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            bool closeButton = false;
            const int upIndex = (pt.y < TabBarHeight()) ? HitTestTab(pt, closeButton) : -1;

            if (upIndex == candidate && candidate < static_cast<int>(m_tabs.size()))
            {
                CloseTab(static_cast<size_t>(candidate));
            }
        }
        return 0;
    }

    case WM_RBUTTONUP:
    {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (pt.y < TabBarHeight())
        {
            bool closeButton = false;
            const int tabIndex = HitTestTab(pt, closeButton);
            if (tabIndex >= 0)
            {
                ShowTabContextMenu(pt, static_cast<size_t>(tabIndex));
                return 0;
            }
        }
        break;
    }

    case WM_MOUSEMOVE:
    {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };

        if (m_resizingWindow)
        {
            UpdateWindowResize();
            return 0;
        }

        if (m_tabDragIndex >= 0)
        {
            UpdateTabDrag(pt);
            return 0;
        }

        if (m_draggingSplitter)
        {
            UpdatePaneWidth(static_cast<short>(LOWORD(lParam)));
            return 0;
        }

        UpdateTabHover(pt);
        break;
    }

    case WM_MOUSELEAVE:
        m_tabTracking = false;
        if (m_tabHover >= 0 || m_tabHoverClose)
        {
            m_tabHover = -1;
            m_tabHoverClose = false;
            RECT strip = {};
            ::GetClientRect(m_hWnd, &strip);
            strip.bottom = TabBarHeight();
            ::InvalidateRect(m_hWnd, &strip, FALSE);
        }
        break;

    case WM_MOUSEWHEEL:
    {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ::ScreenToClient(m_hWnd, &pt);
        if (pt.y < TabBarHeight())
        {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            ScrollTabs(delta > 0 ? -Scale(80) : Scale(80));
            return 0;
        }

        // Ctrl+滚轮：在图标档位间切换（链条：详细/小图标/列表 → 平铺 → 大图标 → 96/128/256）。
        // 上滚变大、下滚变小；到 256 再向上、在最左组再向下都停住。
        // 退回最左组时恢复离开前的那个具体视图（小图标回小图标、列表回列表、详细回详细），
        // 不统一落详细信息。
        if (wParam & MK_CONTROL)
        {
            // 切档逻辑统一收在 StepViewZoom()，状态栏的 ＋/－ 按钮也调它
            StepViewZoom(GET_WHEEL_DELTA_WPARAM(wParam) > 0);
            return 0;
        }
        break;
    }

    case WM_LBUTTONUP:
    {
        if (m_resizingWindow)
        {
            m_resizingWindow = false;
            ::ReleaseCapture();
            return 0;
        }

        // 关闭 × 松开：仍停在原来那个 × 上才关，拖出松开不动作
        if (m_closeTabPressed >= 0)
        {
            const int candidate = m_closeTabPressed;
            m_closeTabPressed = -1;
            ::ReleaseCapture();

            if (candidate >= 0 && candidate < static_cast<int>(m_tabRects.size()))
            {
                ::InvalidateRect(m_hWnd, &m_tabRects[candidate], FALSE);
            }

            POINT upPt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            bool upClose = false;
            const int upIndex = (upPt.y < TabBarHeight()) ? HitTestTab(upPt, upClose) : -1;

            if (upIndex == candidate && upClose)
            {
                CloseTab(static_cast<size_t>(candidate));
            }
            return 0;
        }

        if (m_tabDragIndex >= 0)
        {
            const int index = m_tabDragIndex;
            const bool wasDragging = m_tabDragging;

            m_tabDragIndex = -1;
            m_tabDragging = false;
            ::ReleaseCapture();

            if (!wasDragging)
            {
                ActivateTab(static_cast<size_t>(index));
            }

            RECT strip = {};
            ::GetClientRect(m_hWnd, &strip);
            strip.bottom = TabBarHeight();
            ::InvalidateRect(m_hWnd, &strip, FALSE);
            return 0;
        }

        if (m_draggingSplitter)
        {
            m_draggingSplitter = false;
            ::ReleaseCapture();

            // 拖完这一下就把左栏宽度记进配置：下次打开还是这个宽度
            SaveWindowState();
            return 0;
        }
        break;
    }

    case WM_CAPTURECHANGED:
        // 鼠标被别的东西抢走了（比如弹出菜单），就当拖动结束
        m_draggingSplitter = false;
        m_tabDragIndex = -1;
        m_tabDragging = false;
        m_resizingWindow = false;
        m_middleTabCandidate = -1;
        m_closeTabPressed = -1;
        break;

    // --------------------------------------------------------------
    // 按钮点击
    // --------------------------------------------------------------
    case WM_COMMAND:
        if (HandleCommandMessage(wParam))
        {
            return 0;
        }
        break;

    // --------------------------------------------------------------
    // 第三方动态组：展开二级菜单时才去问原 handler
    // --------------------------------------------------------------
    case WM_INITMENUPOPUP:
        if (HandleInitMenuPopup(reinterpret_cast<HMENU>(wParam)))
        {
            return 0;
        }
        break;

    // --------------------------------------------------------------
    // 自绘菜单项：量尺寸 + 绘制
    //
    // 只有「打开方式」「新建」两个子菜单在开关打开时才用 MF_OWNERDRAW，
    // 其余菜单项还是系统自己画。这两条消息是发给"菜单所有者"的（就是本窗口）。
    // --------------------------------------------------------------
    case WM_MEASUREITEM:
    {
        MEASUREITEMSTRUCT* measure = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);

        if (measure != nullptr && measure->CtlType == ODT_MENU && measure->itemData != 0)
        {
            const MenuDrawItem* data =
                reinterpret_cast<const MenuDrawItem*>(measure->itemData);

            if (data->modern)
            {
                int textWidth = Scale(120);
                HDC dc = ::GetDC(m_hWnd);
                if (dc != nullptr)
                {
                    HGDIOBJ oldFont = ::SelectObject(dc, m_hUiFont);
                    SIZE textSize = {};
                    if (::GetTextExtentPoint32W(dc, data->text.c_str(),
                                                static_cast<int>(data->text.size()), &textSize))
                    {
                        textWidth = textSize.cx;
                    }
                    ::SelectObject(dc, oldFont);
                    ::ReleaseDC(m_hWnd, dc);
                }

                measure->itemHeight = static_cast<UINT>(Scale(32));
                measure->itemWidth = static_cast<UINT>(
                    (std::max)(Scale(180), Scale(24) + textWidth));
                return TRUE;
            }

            // 高度取系统菜单项高度，保证和同一菜单里的普通项一样高
            measure->itemHeight = static_cast<UINT>(::GetSystemMetrics(SM_CYMENU));

            // 宽度：图标位 + 文字 + 右侧留白
            int textWidth = Scale(120);

            HDC dc = ::GetDC(m_hWnd);
            if (dc != nullptr)
            {
                HGDIOBJ oldFont = ::SelectObject(dc, m_hUiFont);

                SIZE textSize = {};
                if (::GetTextExtentPoint32W(dc, data->text.c_str(),
                                            static_cast<int>(data->text.size()), &textSize))
                {
                    textWidth = textSize.cx;
                }

                ::SelectObject(dc, oldFont);
                ::ReleaseDC(m_hWnd, dc);
            }

            measure->itemWidth = static_cast<UINT>(Scale(8) + Scale(16) + Scale(8) +
                                                  textWidth + Scale(24));

            return TRUE;
        }
        break;
    }

    case WM_DRAWITEM:
    {
        DRAWITEMSTRUCT* draw = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);

        if (draw != nullptr && draw->CtlType == ODT_MENU)
        {
            DrawMenuItem(draw);
            return TRUE;
        }
        break;
    }

    // --------------------------------------------------------------
    // 文件列表通知
    // --------------------------------------------------------------
    case WM_NOTIFY:
    {
        NMHDR* header = reinterpret_cast<NMHDR*>(lParam);
        if (header == nullptr)
        {
            break;
        }
        if (header->hwndFrom == m_fileListView.Handle() ||
            header->hwndFrom == m_fileListView.HeaderHandle())
        {
            // 表头的通知（拖完列宽 HDN_ENDTRACK）是从表头控件发出来的，
            // 列表只是帮忙转发，所以两个句柄都要认，否则拖完列宽记不住。
            return m_fileListView.HandleNotify(lParam);
        }
        if (header->hwndFrom == m_navigationPane.Handle())
        {
            return m_navigationPane.HandleNotify(lParam);
        }
        break;
    }

    // --------------------------------------------------------------
    // 后台枚举完成
    // --------------------------------------------------------------
    case WM_APP_ENUM_DONE:
        OnEnumerationDone(static_cast<unsigned long long>(wParam));
        return 0;

    // --------------------------------------------------------------
    // 后台角标判定完成：列表已经在屏幕上，这里只补角标
    // --------------------------------------------------------------
    case WM_APP_OVERLAY_DONE:
        OnOverlayDone();
        return 0;

    // --------------------------------------------------------------
    // 后台网络盘容量查完：列表已经在屏幕上，这里只补容量
    // --------------------------------------------------------------
    case WM_APP_DRIVE_DONE:
        OnDriveDone();
        return 0;

    // --------------------------------------------------------------
    // 后台文件操作完成（复制 / 移动 / 删除）
    // --------------------------------------------------------------
    case WM_APP_OPERATION_DONE:
        OnOperationDone(static_cast<HRESULT>(static_cast<LONG_PTR>(wParam)),
                         static_cast<int>(lParam));
        return 0;

    // 回收站还原 / 清空后台动作完成：刷新当前列表（不记撤销）；记下完成时刻，
    // 紧随到达的系统通知在抑制窗内不再重复重扫。
    //
    // lParam：还原时带一份分类计数（堆上分配，这里负责释放）；清空回收站传空。
    case WM_APP_BIN_ACTION_DONE:
    {
        std::unique_ptr<shellops::RestoreOutcome> outcome(
            reinterpret_cast<shellops::RestoreOutcome*>(lParam));

        // 摘掉还原 / 清空横条反馈：outcome 非空是还原，空指针是清空，分别翻对应标志。
        if (outcome != nullptr)
        {
            m_restoreRunning = false;
            m_restoreText.clear();
        }
        else
        {
            m_emptyBinRunning = false;
        }
        RefreshStatusStrip();

        m_lastSelfActionDone = std::chrono::steady_clock::now();
        m_hasSelfActionStamp  = true;
        RefreshCurrentFolder();

        if (outcome != nullptr)
        {
            ReportRestoreOutcome(*outcome);
        }
        return 0;
    }

    // --------------------------------------------------------------
    // 选中项变了（延迟到消息队尾再算）
    //
    // 虚拟列表在 Shift 多选时先发通知、后提交选中状态，在通知里立刻查会读到旧值。
    // 到这里时控件状态已经提交完，再查就是准的。
    // --------------------------------------------------------------
    case WM_APP_SELECTION_CHANGED:
        m_selectionRefreshPending = false;
        UpdateStatusBar();
        return 0;

    // --------------------------------------------------------------
    // 当前目录的内容变了（资源管理器里删了/搬走了文件，或者别的程序写了新文件）
    //
    // 这里不立刻刷新，而是排一个 250ms 的定时器：
    // 大批文件同时变化时通知会连成串，等它们安静下来再刷一次，只刷一遍。
    // --------------------------------------------------------------
    case WM_APP_FOLDER_CHANGED:
        ::SetTimer(m_hWnd, kFolderChangeTimerId, kFolderChangeDelayMs, nullptr);
        return 0;

    // --------------------------------------------------------------
    // 回收站 Shell 命名空间变动通知（SHChangeNotifyRegister 回传）
    //
    // wParam 是 SHCNE_* 事件号，lParam 带触发项信息（暂不解析）。
    // 别处删文件进回收站 / 还原 / 清空：先撕掉回收站标签旧快照，切回去能重新枚举；
    // 当前正停在回收站的，再排防抖刷新当前列表。普通目录有自己的目录监视器，不在这里刷。
    // --------------------------------------------------------------
    case WM_APP_SHELL_NOTIFY:
        Logger::Info(L"回收站通知：收到 Shell 变动事件码=" +
                     std::to_wstring(static_cast<long>(wParam)));
        InvalidateRecycleBinTabCache();
        if (IsRecycleBinPath())
        {
            ::SetTimer(m_hWnd, kFolderChangeTimerId, kFolderChangeDelayMs, nullptr);
        }
        return 0;

    // --------------------------------------------------------------
    // Shell 窗口自动化对象调过来的导航 / 刷新请求
    //
    // 注意：自动化对象那边只 PostMessage，真正的导航/枚举在这里做，
    // 避免挡住调用方（Chrome 的 UI 线程）。
    // --------------------------------------------------------------
    case ui::kShellWindowNavigateMessage:
    {
        std::unique_ptr<std::wstring> path(reinterpret_cast<std::wstring*>(lParam));
        if (path && !path->empty())
        {
            NavigateToPath(*path);
        }
        return 0;
    }

    case ui::kShellWindowRefreshMessage:
        RefreshCurrentFolder();
        return 0;

    // 撤销跳转：回主线程打开（或复用）回收站标签
    case ui::kShellWindowOpenBinTabMessage:
        OpenRecycleBinTab();
        return 0;

    // --------------------------------------------------------------
    // 后台「新建」项枚举完成：结果已经进 m_shellNewItems，这里去预取图标
    // --------------------------------------------------------------
    case WM_APP_SHELLNEW_READY:
    {
        std::vector<shell::ShellNewItem> items;

        {
            std::lock_guard<std::mutex> lock(m_shellNewMutex);
            items = m_shellNewItems;
        }

        m_menuIcons.PrefetchNewItems(items);
        return 0;
    }

    // --------------------------------------------------------------
    // 粘贴「虚拟文件」（远程桌面那类）的进度
    //
    //   wParam = 百分比 + 1（0 表示来源没告诉大小，只能显示第几项）
    //   lParam = MAKELONG(第几项, 一共几项)
    // --------------------------------------------------------------
    case WM_APP_PASTE_PROGRESS:
    {
        const int    percent = (wParam == 0) ? -1 : static_cast<int>(wParam) - 1;
        const size_t index   = static_cast<size_t>(LOWORD(lParam));
        const size_t total   = static_cast<size_t>(HIWORD(lParam));

        m_pasteBar.Update(index, total, percent);
        return 0;
    }

    // --------------------------------------------------------------
    // 粘贴「虚拟文件」：清单大小表到位了，先把总字节算出来
    // （之后每收到一条进度消息，进度条就按"已完成字节 / 总字节"来画）
    // --------------------------------------------------------------
    case WM_APP_PASTE_PLAN:
    {
        LONGLONG totalBytes = 0;

        if (m_pasteItemSizes != nullptr)
        {
            for (LONGLONG size : *m_pasteItemSizes)
            {
                totalBytes += size;
            }
        }

        // 清单到了（项数已知）：按"第 N/N 项"这种最长文字重排一次，
        // 之后进度条位置就固定不动了（进度更新只改文字和填色）。
        m_pasteBar.SetPlan(m_pasteItemSizes, m_pasteDoneBytes, totalBytes);

        return 0;
    }

    // --------------------------------------------------------------
    // 定时器：目录变化防抖之后真正刷新
    // --------------------------------------------------------------
    case WM_TIMER:
        if (wParam == kFolderChangeTimerId)
        {
            ::KillTimer(m_hWnd, kFolderChangeTimerId);

            // 有文件操作正在进行：先不刷（操作结束那一刻会自己刷一次）
            if (AnyOperationRunning())
            {
                Logger::Info(L"目录有变化，但文件操作正在进行，等操作结束后再刷");
                return 0;
            }

            // 正在原地改名：不能刷，否则编辑框会被冲掉
            if (m_fileListView.IsEditingLabel())
            {
                Logger::Info(L"目录有变化，但正在改名，跳过本次自动刷新");
                return 0;
            }

            // 本程序自己刚在回收站做完删除 / 还原 / 清空：紧随的系统通知在抑制窗内，
            // 摘行 / 主动刷新已经把表对齐，不再重复全量重扫。普通目录不记戳，不受影响。
            if (m_hasSelfActionStamp && IsRecycleBinPath())
            {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - m_lastSelfActionDone).count();
                if (elapsed < kSelfActionSuppressMs)
                {
                    Logger::Info(L"回收站自通知 " + std::to_wstring(elapsed) +
                                 L"ms 内，抑制本次重复刷新（窗 " +
                                 std::to_wstring(kSelfActionSuppressMs) + L"ms）");
                    return 0;
                }
                m_hasSelfActionStamp = false;
            }

            Logger::Info(L"检测到当前目录有变化，自动刷新（走差异更新，不整表重绘）");
            RefreshCurrentFolder();
            return 0;
        }
        if (wParam == kIconWarmTimerId)
        {
            // 只跑一次：窗口已经显示、用户还没开始点东西的时候，把常用扩展名问一遍
            ::KillTimer(m_hWnd, kIconWarmTimerId);
            WarmUpExtensionIcons();
            return 0;
        }
        if (wParam == kDropSwitchTimerId)
        {
            ::KillTimer(m_hWnd, kDropSwitchTimerId);

            // 悬停满 300ms：切到那个标签。编号越界（拖放期间标签被关）或已是当前标签就不切。
            if (m_dropHoverTab >= 0 &&
                m_dropHoverTab < static_cast<int>(m_tabs.size()) &&
                m_dropHoverTab != static_cast<int>(m_activeTab))
            {
                ActivateTab(static_cast<size_t>(m_dropHoverTab));
            }
            return 0;
        }
        if (wParam == kStatusHintTimerId)
        {
            // 状态栏临时提示到期：清掉提示缓存，让 UpdateStatusBar 把"N 个项目"写回去
            ::KillTimer(m_hWnd, kStatusHintTimerId);
            m_lastStatusText.clear();
            UpdateStatusBar();
            return 0;
        }
        if (wParam == kLoadingHintTimerId)
        {
            ::KillTimer(m_hWnd, kLoadingHintTimerId);

            // 1 秒到点仍在枚举：弹通用加载横条。回收站若已被拦操作，让位给回收站那条
            // 提醒（m_binHintShowing），不叠两条；枚举已完成则不弹。
            if (m_enumInFlight && !m_binHintShowing)
            {
                m_loadingHintShowing = true;
                RefreshStatusStrip();
            }
            return 0;
        }
        break;

    // --------------------------------------------------------------
    // 关窗口
    // --------------------------------------------------------------
    case WM_CLOSE:
        // 这是最后一次机会把"关掉时的样子"记下来（窗口还没销毁，位置大小都取得到）
        SaveWindowState();

        // 后台宿主的窗口：关闭只隐藏，进程和托盘继续跑
        if (m_hideOnClose)
        {
            ::ShowWindow(m_hWnd, SW_HIDE);
            return 0;
        }
        break;   // 交给系统继续走默认流程（DestroyWindow）

    // --------------------------------------------------------------
    // 销毁
    // --------------------------------------------------------------
    case WM_DESTROY:
        if (m_shellWindowHost)
        {
            m_shellWindowHost->Revoke();   // 注销 Shell 窗口，别留失效条目
        }
        UnregisterDropTargets();
        UnregisterShellNotify();    // 反注册回收站 Shell 变动通知
        m_watcher.Stop();          // 停掉目录监视，否则线程会一直等在那里
        ::KillTimer(m_hWnd, kFolderChangeTimerId);
        ::KillTimer(m_hWnd, kLoadingHintTimerId);
        m_enumToken.Cancel();
        if (m_enumThread.joinable())
        {
            m_enumThread.join();
        }
        // A1：转入后台收尾的旧枚举线程在这里 join 兜底。
        for (auto& t : m_bgEnumThreads)
        {
            if (t.joinable())
            {
                t.join();
            }
        }
        m_bgEnumThreads.clear();
        ::PostQuitMessage(0);
        return 0;

    default:
        break;
    }

    return ::DefWindowProcW(m_hWnd, msg, wParam, lParam);
}

// ----------------------------------------------------------------------------
// 后台文件操作完成（复制 / 移动 / 删除）
//
// 原来整段内联在 HandleMessage 的 WM_APP_OPERATION_DONE 分支里（约 140 行），
// 抽出来以后消息分发只留一行，这段逻辑也能单独读、单独改。
// ----------------------------------------------------------------------------
void MainWindow::OnOperationDone(HRESULT hr, int jobId)
{
    // 按作业 ID 取出本次作业上下文，并从在跑列表里摘掉
    std::shared_ptr<FileOperationJob> job;
    {
        std::lock_guard<std::mutex> lock(m_jobsMutex);
        for (auto it = m_jobs.begin(); it != m_jobs.end(); ++it)
        {
            if ((*it)->id == jobId)
            {
                job = *it;
                m_jobs.erase(it);
                break;
            }
        }
    }

    // 作业已摘出 m_jobs：横条条目随之变化，重排并重绘横条区域
    RefreshStatusStrip();

    if (!job)
    {
        Logger::Warn(L"操作完成消息找不到对应作业，jobId=" + std::to_wstring(jobId));
        return;
    }

    // 线程此时已结束，join 回收资源（不阻塞）
    if (job->thread.joinable())
    {
        job->thread.join();
    }

    // 本作业已在上面从 m_jobs 摘掉：横条条目由 CollectStatusStripItems() 实时派生，
    // 这里无需再做计数摘除；撤销 / 重做、虚拟粘贴本就不进横条。

    // ------------------------------------------------------------
    // 撤销 / 重做作业：回传后按方向收尾，不走正向复制 / 移动 / 删除那套记账和摘行。
    //   成功：从原栈移走，压到对侧栈；失败：解除进行中标记，留在原栈可以再试。
    // ------------------------------------------------------------
    if (job->direction != FileOperationJob::JobDirection::Forward)
    {
        if (job->direction == FileOperationJob::JobDirection::Undo)
        {
            // 需求八：跳转分支（去回收站撤销）——不跑自动还原，无论后台计数成功与否，
            // 收尾都消耗当前步：摘掉撤销栈这条记录、清空重做栈；按计数翻分支，计数失败保守停留 B。
            if (job->recycleJump)
            {
                m_undo.RemoveUndoByJobId(job->id);
                m_undo.ClearRedo();

                if (job->recycleCount >= 0)
                {
                    m_recycleBranch = (job->recycleCount >= kRecycleItemThreshold) ? 1 : 0;
                }
                Logger::Info(L"去回收站撤销：已跳转本程序回收站，当前步已消耗");
            }
            else if (SUCCEEDED(hr))
            {
                if (job->allSourceMissing)
                {
                    // 要动的源项已全部不在：撤销目的已达到，直接摘掉这步记录，
                    // 不压重做栈（源都没了，没有可重做的东西）。
                    m_undo.RemoveUndoByJobId(job->id);
                    Logger::Info(L"撤销：目标项已全部不存在，视为完成，摘除该步记录");
                }
                else
                {
                    UndoRecord record = job->record;
                    // 移到对侧栈前清掉进行中标记和作业号，否则会被当成还在跑而误置灰
                    record.pending = false;
                    record.jobId  = 0;
                    m_undo.RemoveUndoByJobId(job->id);

                    // 「新建」撤销后没法重做（原文件内容已经没了），清掉重做栈
                    if (record.kind == UndoKind::Create)
                    {
                        m_undo.ClearRedo();
                    }
                    else
                    {
                        m_undo.PushRedo(record);
                    }

                    // 自动撤销遍历带回的回收站条目数：按阈值翻分支
                    if (job->recycleCount >= 0)
                    {
                        m_recycleBranch = (job->recycleCount >= kRecycleItemThreshold) ? 1 : 0;
                    }
                    Logger::Info(L"撤销完成");
                }
            }
            else
            {
                UndoRecord* rec = m_undo.FindUndoByJobId(job->id);
                if (rec != nullptr)
                {
                    rec->pending = false;
                    rec->jobId  = 0;
                }
                Logger::Error(L"撤销失败：" + Logger::FormatHresult(hr));
            }
        }
        else // Redo
        {
            if (SUCCEEDED(hr))
            {
                if (job->allSourceMissing)
                {
                    // 要动的源项已全部不在：重做目的已达到，直接摘掉这步记录，不压回撤销栈。
                    m_undo.RemoveRedoByJobId(job->id);
                    Logger::Info(L"重做：目标项已全部不存在，视为完成，摘除该步记录");
                }
                else
                {
                    UndoRecord record = job->record;
                    // 压回撤销栈前清掉进行中标记和作业号，避免被误置灰
                    record.pending = false;
                    record.jobId  = 0;
                    m_undo.RemoveRedoByJobId(job->id);
                    m_undo.PushUndoOnly(record);
                    Logger::Info(L"重做完成");
                }
            }
            else
            {
                UndoRecord* rec = m_undo.FindRedoByJobId(job->id);
                if (rec != nullptr)
                {
                    rec->pending = false;
                    rec->jobId  = 0;
                }
                Logger::Error(L"重做失败：" + Logger::FormatHresult(hr));
            }
        }

        RefreshCurrentFolder();
        return;
    }

    // ------------------------------------------------------------
    // 如果是"粘贴虚拟文件"（远程桌面那类），先把进度显示收掉：
    // 状态栏要退回"N 个项目"，进度文案和 ESC 取消都要复位
    // ------------------------------------------------------------
    const bool wasVirtualPaste = job->virtualPaste;

    if (wasVirtualPaste)
    {
        m_pasteInProgress.store(false);
        m_lastStatusText.clear();   // 让下面的 UpdateStatusBar 真的把计数写回去

        // 进度条数据一并收掉，状态栏恢复成一整格（下次粘贴会重新建）
        m_pasteItemSizes.reset();
        m_pasteDoneBytes.reset();
        m_pasteBar.End();
    }

    // 整批是否被中止：中止了即使回成功码也算没完成——不能摘行、清剪贴板、记撤销。
    const bool opAborted = job->opResult.aborted;
    const bool overallOk = SUCCEEDED(hr) && !opAborted;

    // 路径归一化比较键：去 \\?\ 长路径前缀、去末尾斜杠、转小写（大小写不敏感比较）。
    // 回调给的解析名和列表里的源路径写法可能略有出入，先归一化再比对。
    auto normKey = [](const std::wstring& p) -> std::wstring
    {
        std::wstring s = p;
        if (s.compare(0, 4, L"\\\\?\\") == 0)
        {
            s = s.substr(4);
            if (s.compare(0, 4, L"UNC\\") == 0) s = L"\\\\" + s.substr(4);
        }
        while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
        for (auto& ch : s) ch = std::towlower(ch);
        return s;
    };

    // 逐项完成 / 未完成路径集合（回调给的是源项解析名）。
    std::unordered_set<std::wstring> finishedKeys, failedKeys;
    for (const auto& item : job->opResult.items)
    {
        if (item.path.empty()) continue;
        if (item.finished) finishedKeys.insert(normKey(item.path));
        else               failedKeys.insert(normKey(item.path));
    }
    const bool hasPerItem = !job->opResult.items.empty();

    // 判断某源项是否真正完成：先按逐项结果匹配；匹配不到回退整批判定，
    // 避免回调没给路径时把整批成功的项误判成未完成。
    auto itemDone = [&](const std::wstring& source) -> bool
    {
        if (!hasPerItem) return overallOk;
        const std::wstring key = normKey(source);
        if (finishedKeys.count(key)) return true;
        if (failedKeys.count(key))   return false;
        return overallOk;
    };

    // 统计未完成项数（界面提示用）
    int pendingCount = 0;
    for (const auto& source : job->sourcePaths)
    {
        if (!itemDone(source)) ++pendingCount;
    }

    if (overallOk)
    {
        // 剪切成功：剪贴板清空，避免再粘一次；其他情况剪贴板保持不变
        if (job->clearClipboardWhenDone)
        {
            m_clipboardPaths.clear();
            m_clipboardIsCut = false;
            shellclip::Clear(m_hWnd);   // 和资源管理器一样：剪切粘贴完成后剪贴板就空了
        }

        Logger::Info(L"文件操作完成：hr=" + Logger::FormatHresult(hr) +
                     L" 中止=否 逐项=" + std::to_wstring(job->opResult.items.size()) +
                     L" 未完成=" + std::to_wstring(pendingCount));

        // 回填发起时占的那条撤销记录：副本名 / 目标路径这时才拿到。
        // 永久删除、建快捷方式发起时就没占位，这里找不到记录会安全跳过。
        if (job->kind == FileOperationKind::Delete && !job->permanent)
        {
            // 删除按原路径从回收站还原，撤销用 beforePaths（占位时已填），不需要 afterPaths
            CompletePendingUndo(job->id, {});
        }
        else if (job->kind == FileOperationKind::Move ||
                 job->kind == FileOperationKind::Copy)
        {
            std::vector<std::wstring> afterPaths;

            if (job->virtualResults != nullptr)
            {
                // 虚拟文件粘贴：源在远程电脑上，本机只有"粘到哪了"，
                // 所以撤销就是按这些目标路径删掉（UndoKind::Copy 的逻辑正好是这个）
                afterPaths = *job->virtualResults;
            }
            else if (job->copyResults != nullptr && !job->copyResults->empty())
            {
                // 同目录复制：副本被自动加了「 - 副本」后缀，按后台回传的真实路径删，
                // 拿原名拼会误删到原版。
                afterPaths = *job->copyResults;
            }
            else
            {
                for (const std::wstring& source : job->sourcePaths)
                {
                    // 只把确实完成的项记进撤销；未完成的副本/没搬走的源不记账，
                    // 否则撤销会去删一个根本不存在的目标。
                    if (!itemDone(source)) continue;
                    // 操作完成后这一项在目标目录里；用户中途改名会导致找不到，
                    // 撤销时那种项就静默跳过，不影响其它项
                    afterPaths.push_back(
                        JoinDirectoryFile(job->targetDirectory, FileNameOf(source)));
                }
            }

            CompletePendingUndo(job->id, afterPaths);
        }
    }
    else
    {
        // 失败（含用户在进度框点取消、整批被中止）：摘掉发起时占的位置，
        // 保留剪贴板可直接重试；未完成的源项留在列表里，不按原清单整体摘除。
        Logger::Error(L"文件操作未完成：hr=" + Logger::FormatHresult(hr) +
                      L" 中止=" + std::wstring(opAborted ? L"是" : L"否") +
                      L" 未完成项=" + std::to_wstring(pendingCount));
        DropPendingUndo(job->id);
    }

    // 虚拟文件粘贴：失败/取消/部分失败时给用户一句明确提示（日志里有细节）
    if (wasVirtualPaste && job->virtualMessage != nullptr && !job->virtualMessage->empty())
    {
        ::MessageBoxW(m_hWnd, job->virtualMessage->c_str(), L"粘贴", MB_OK | MB_ICONWARNING);
    }

    // 粘贴完成后取消"被剪切"的淡化显示
    m_fileListView.SetCutPaths({});

    // ------------------------------------------------------------
    // 完成后怎么更新界面（原则：能少动就少动，不整表重画）
    //   删除 → 只把删掉的那几行摘掉
    //   移动 → 如果当前目录正好是源目录，把搬走的行摘掉
    //   其余（复制/移动完成）→ 重新枚举一次，但只重绘变化的部分
    // ------------------------------------------------------------
    if (overallOk && job->kind == FileOperationKind::Delete)
    {
        const auto tRm0 = std::chrono::steady_clock::now();

        // 回收站永久删除：记下本程序动作完成时刻，紧随的系统通知在抑制窗内不重复重扫。
        // 普通目录删除不记戳，仍靠通知重扫兜底摘行偏差。
        if (IsRecycleBinPath())
        {
            m_lastSelfActionDone = std::chrono::steady_clock::now();
            m_hasSelfActionStamp  = true;
        }

        // 先收集确实删掉的项，再一次性批量摘掉（控件只刷新一次，避免逐条摘行反复刷新）
        std::vector<std::wstring> toRemove;
        for (const auto& path : job->sourcePaths)
        {
            // 只摘确实删掉的项；个别失败 / 跳过的项留在列表里，不按原清单整体摘除
            if (itemDone(path))
            {
                toRemove.push_back(path);
            }
        }
        const size_t removed = toRemove.size();
        m_fileListView.RemoveItemsByPaths(toRemove);
        const auto tRmDone = std::chrono::steady_clock::now();
        Logger::Info(L"删除后局部移除 " + std::to_wstring(removed) + L"/" +
                     std::to_wstring(job->sourcePaths.size()) + L" 行（未重扫目录）");
        // 打摘行分段耗时（查找 / 搬移 / 刷新）并清零，定位大批量删除卡在哪一段
        m_fileListView.ReportRemoveTiming();
        UpdateTitle();
        UpdateStatusBar();

        // 删除不走重扫，当前目录内容已经变了：顺手清掉其他同目录标签的旧缓存（方案一）
        InvalidateOtherTabCaches(m_history.Current());

        // 普通删除进了回收站：回收站标签那份旧快照一并撕掉，切回去重新枚举，
        // 不用手动 F5。永久删除不进回收站，这里清缓存同样无害。
        InvalidateRecycleBinTabCache();
        const auto tUiDone = std::chrono::steady_clock::now();
        Logger::Info(L"[删除计时] 回传摘行=" +
                     std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(tRmDone - tRm0).count()) +
                     L"ms 标题/状态栏/清缓存=" +
                     std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(tUiDone - tRmDone).count()) + L"ms");
    }
    else
    {
        // 移动：源目录里已经搬走的项，从列表上摘掉
        if (overallOk && job->kind == FileOperationKind::Move)
        {
            std::wstring currentDirectory = m_history.Current();

            std::vector<std::wstring> toMoveRemove;
            for (const auto& path : job->sourcePaths)
            {
                // 只摘确实搬走的项；没搬走的源项保留在列表里可重试
                if (!itemDone(path)) continue;

                std::wstring parent = NavigationHistory::ParentPath(path);
                if (_wcsicmp(parent.c_str(), currentDirectory.c_str()) == 0)
                {
                    toMoveRemove.push_back(path);
                }

                // 源目录若在别的标签开着：文件已被搬走，那份旧缓存一并清掉。
                // 否则切回源标签还会看到残留行、要手动刷新（跨标签移动 A→B 场景）。
                // InvalidateOtherTabCaches 内部对虚拟目录 / 压缩包内部等无可比对路径的
                // 情况有兜底直接返回，重复清同一目录也是幂等的。
                InvalidateOtherTabCaches(parent);
            }

            // 一次性批量摘掉搬走的项，控件只刷新一次
            m_fileListView.RemoveItemsByPaths(toMoveRemove);

            // 清掉移动摘行累计的分段计时（与删除摘行共用同一套统计）
            m_fileListView.ReportRemoveTiming();
            UpdateTitle();
            UpdateStatusBar();
        }

        // 复制/移动完成后重新枚举一次：
        // 请求"把新出现的东西选中"（资源管理器粘贴完也是新文件高亮）
        if (overallOk)
        {
            m_selectNewAfterEnum = true;
        }

        RefreshCurrentFolder();
    }

    // 复制/移动的目标目录若也被其他标签开着，那份缓存同样已过期，一并清掉（方案一）。
    // 当前目录（源端）在上面的刷新流程里已经兜底清理过，这里只补另一端。
    if (overallOk &&
        (job->kind == FileOperationKind::Copy || job->kind == FileOperationKind::Move) &&
        !job->targetDirectory.empty())
    {
        InvalidateOtherTabCaches(job->targetDirectory);
    }

    // 有未完成项：状态栏给一句明确提示（失败 / 中止 / 个别跳过都覆盖），细节看日志。
    if (pendingCount > 0)
    {
        ShowStatusHint(L"还有 " + std::to_wstring(pendingCount) + L" 项未能完成");
    }
}

// ----------------------------------------------------------------------------
// 菜单 / 快捷键命令分发（WM_COMMAND）
//
// 原来整段在 HandleMessage 的 WM_COMMAND 分支里（约 270 行），抽出来以后
// 消息分发只留几行。返回 true = 这条命令已经处理；false = 不认识，交回默认流程。
// ----------------------------------------------------------------------------
bool MainWindow::HandleCommandMessage(WPARAM wParam)
{
    int controlId = LOWORD(wParam);

    // ---- 第三方动态组现场采集出来的项：命令 ID = 3800 + 运行时下标 ----
    if (controlId >= kRuntimeMenuBase &&
        controlId < kRuntimeMenuBase + kRuntimeMenuMax)
    {
        InvokeRuntimeMenuCommand(controlId);
        return true;
    }

    // ---- 自定义快捷动作：命令 ID = 3700 + 本次菜单里的动作下标 ----
    if (controlId >= kCommandCustomActionBase &&
        controlId < kCommandCustomActionBase + kCommandCustomActionMax)
    {
        const int index = controlId - kCommandCustomActionBase;
        if (index >= 0 && index < static_cast<int>(m_customActionEntries.size()))
        {
            const CustomActionRuntime& runtime = m_customActionEntries[index];

            shell::ActionContext context;
            context.paths      = runtime.paths;
            context.currentDir = runtime.currentDir;

            std::wstring error;
            shell::RunCustomAction(runtime.action, context, m_hWnd, &error);
        }
        return true;
    }

    // ---- 「打开方式」子菜单里点了某个程序：命令 ID = 3400 + 账本下标 ----
    if (controlId >= kCommandOpenWithBase &&
        controlId <= kCommandOpenWithBase + 99)
    {
        OpenSelectionWithProgram(static_cast<size_t>(controlId - kCommandOpenWithBase));
        return true;
    }

    // ---- 「新建」子菜单里点了某一项：命令 ID = 3500 + 快照下标 ----
    if (controlId >= kCommandNewBase && controlId <= kCommandNewBase + 99)
    {
        DoNewItem(static_cast<size_t>(controlId - kCommandNewBase));
        return true;
    }

    // ---- 快捷键命令（由加速键表发来，通知码为 0/1）----
    switch (controlId)
    {
    case kCommandCopy:
        DoCopy();
        return true;
    case kCommandCopyPath:
        DoCopyPath();
        return true;
    case kCommandCut:
        DoCut();
        return true;
    case kCommandPaste:
        DoPaste();
        return true;
    case kCommandDelete:
        // Delete：进回收站；按住 Shift 则永久删除（Shell 会弹"确实要永久删除"确认框）
        //
        // 为什么这里还要读一次 Shift 状态：
        //   正常情况下 Shift+Delete 会先命中表里那条 FSHIFT 条目（走 kCommandDeletePermanent），
        //   但保险起见再兜一层——万一哪天条目顺序被调整、或系统把带修饰键的匹配让给了
        //   普通条目，这里读真实键盘状态仍能走对分支。GetAsyncKeyState 读的是全局键状态，
        //   真人按键时可靠。
        DoDelete((::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
        return true;
    case kCommandRefresh:
        RefreshCurrentFolder();
        return true;
    case kCommandNewFolder:
        DoNewFolder();
        return true;
    case kCommandSelectAll:
        m_fileListView.SelectAll();
        return true;
    case kCommandGoUp:
        GoUp();
        return true;
    case kCommandOpen:
        OpenSelection();
        return true;
    case kCommandUndo:
        PerformUndo(false);   // 右键菜单「撤销」：批量重命名也能撤
        return true;
    case kCommandRedo:
        PerformRedo(false);
        return true;
    case kCommandUndoKeyboard:
        PerformUndo(true);    // Ctrl+Z：批量重命名这条会被拦掉
        return true;
    case kCommandRedoKeyboard:
        PerformRedo(true);    // Ctrl+Y：同上
        return true;
    case kCommandOpenInNewWindow:
    {
        // 「在新窗口中打开」：文件夹 / 盘符 用自身进程新开一个窗口
        const std::vector<std::wstring> selected = m_fileListView.GetSelectedPaths();

        if (!selected.empty())
        {
            OpenFolderInNewWindow(selected.front());
        }
        else
        {
            OpenFolderInNewWindow(m_history.Current());
        }
        return true;
    }
    case kCommandOpenWithSelf:
    {
        // 「打开方式 → Yexplorer（本程序）」：这一次用本程序打开选中的压缩包，
        // 进容器里浏览。改不改默认由用户自己在设置窗口里决定，这里不动账本。
        const std::vector<std::wstring> selected = m_fileListView.GetSelectedPaths();

        if (!selected.empty() && shell::IsContainerFileExtension(selected.front()))
        {
            NavigateToPath(selected.front());
        }
        return true;
    }
    case kCommandOpenWithManage:
    {
        // 「添加或管理程序…」：和首次打开同一套界面 / 账本逻辑，同样带上本次选中文件，
        // 双击 / 仅一次打开它，始终记默认并打开。
        std::vector<std::wstring> selected = m_fileListView.GetSelectedPaths();
        if (!selected.empty())
        {
            ShowOpenWithSettings(shell::ExtensionKeyForPath(selected.front()), false,
                                 selected.front());
        }
        return true;
    }
    case kCommandOpenTerminal:
    {
        // 「在终端中打开」：选中一个文件夹/盘符就用它，否则用当前目录
        // （只在空白处、单个文件夹、盘符这三种场景出现，所以这里不会拿到文件路径）
        const std::vector<std::wstring> selected = m_fileListView.GetSelectedPaths();

        const std::wstring target = (selected.size() == 1 && shell::IsFileSystemPath(selected.front()))
                                    ? selected.front()
                                    : m_history.Current();

        if (shell::IsFileSystemPath(target))
        {
            DoOpenTerminalIn(target);
        }
        return true;
    }
    case kCommandProperties:
        ShowPropertiesForSelection();
        return true;
    case kCommandRename:
        m_fileListView.BeginRenameSelected();
        return true;
    case kCommandBatchRename:
        DoBatchRename();
        return true;
    case kCommandViewLarge:
        ApplyViewMode(FileListView::ViewMode::LargeIcon, true);
        return true;
    case kCommandViewSmall:
        ApplyViewMode(FileListView::ViewMode::SmallIcon, true);
        return true;
    case kCommandViewList:
        ApplyViewMode(FileListView::ViewMode::List, true);
        return true;
    case kCommandViewDetails:
        ApplyViewMode(FileListView::ViewMode::Details, true);
        return true;
    case kCommandViewTiles:
        ApplyViewMode(FileListView::ViewMode::Tiles, true);
        return true;

    // ---- 右键「排序 >」子菜单 ----
    case kCommandSortName:
        SortByColumn(0);
        return true;
    case kCommandSortDate:
        SortByColumn(1);
        return true;
    case kCommandSortType:
        SortByColumn(2);
        return true;
    case kCommandSortSize:
        SortByColumn(3);
        return true;
    case kCommandSortAsc:
        SetSortAscending(true);
        return true;
    case kCommandSortDesc:
        SetSortAscending(false);
        return true;

    // ---- 右键「分组依据 >」子菜单 ----
    case kCommandGroupNone:
        SetGroupByMode(core::GroupBy::None);
        return true;
    case kCommandGroupType:
        SetGroupByMode(core::GroupBy::Type);
        return true;
    case kCommandGroupDate:
        SetGroupByMode(core::GroupBy::Date);
        return true;
    case kCommandGroupNameInitial:
        SetGroupByMode(core::GroupBy::NameInitial);
        return true;
    case kCommandGroupSize:
        SetGroupByMode(core::GroupBy::Size);
        return true;

    // ---- 2026-11-18 新增的快捷键命令 ----
    case kCommandNewWindow:
    {
        // Ctrl+N：选中的是一个文件夹就用它；否则把当前目录再开一遍。
        // 用户要求"不排除当前目录"，所以跳过"该目录已有窗口就拉前台"的去重
        // （forceNewWindow = true），一定开出一个新窗口。
        std::wstring target = m_history.Current();

        const std::vector<std::wstring> selected = m_fileListView.GetSelectedPaths();
        if (selected.size() == 1)
        {
            // 只有"单选 且 确实是文件夹"才改目标；选的是文件、或选了多个，都按当前目录
            std::shared_ptr<shell::EnumerateResult> result = CurrentResult();
            const int index = ListView_GetNextItem(m_fileListView.Handle(), -1, LVNI_SELECTED);

            if (result != nullptr && index >= 0 &&
                index < static_cast<int>(result->entries.size()))
            {
                const shell::ShellEntry& entry = result->entries[index];
                if (entry.isFolder && !entry.isGroupHeader && !entry.isSpacer)
                {
                    target = selected.front();
                }
            }
        }

        OpenFolderInNewWindow(target, true);
        return true;
    }
    case kCommandHomeWindow:
        // Ctrl+T 已改为新标签；这个命令保留给菜单里的「新窗口打开桌面（Home）」
        OpenFolderInNewWindow(shell::kTopDesktopPath, true);
        return true;
    case kCommandNewTab:
        if (core::Settings::Instance().TabsEnabled())
        {
            // 新标签默认落在本程序的顶层桌面容器（界面标题显示 Home），与「+」按钮一致
            NewTab(shell::kTopDesktopPath);
        }
        else
        {
            OpenFolderInNewWindow(shell::kTopDesktopPath, true);
        }
        return true;
    case kCommandNextTab:
        if (m_tabs.size() > 1)
        {
            ActivateTab((m_activeTab + 1) % m_tabs.size());
        }
        return true;
    case kCommandPrevTab:
        if (m_tabs.size() > 1)
        {
            ActivateTab(m_activeTab == 0 ? m_tabs.size() - 1 : m_activeTab - 1);
        }
        return true;
    case kCommandCloseWindow:
        // Ctrl+W：多标签关标签；单标签/最后一个按窗口规则处理
        if (core::Settings::Instance().TabsEnabled())
        {
            CloseTab(m_activeTab);
        }
        else
        {
            ::PostMessageW(m_hWnd, WM_CLOSE, 0, 0);
        }
        return true;
    case kCommandGoBackKey:
        GoBack();
        return true;
    case kCommandGoForwardKey:
        GoForward();
        return true;
    case kCommandFocusAddressBar:
        // Alt+D / Ctrl+L：地址栏进入输入状态
        // （内部会放到编辑框、设置焦点并全选，效果和点地址栏空白处一样）
        m_addressBar.BeginEditing();
        return true;
    case kCommandDeletePermanent:
        // Shift+Delete、以及 Shift+右键点「删除」：永久删除（Shell 会弹确认框）
        DoDelete(true);
        return true;
    case kCommandRestore:
        RestoreSelection();
        return true;
    case kCommandRestoreAll:
        RestoreAll();
        return true;
    case kCommandEmptyBin:
        EmptyRecycleBin();
        return true;
    case kCommandAutoFitColumns:
        // Ctrl+加号：列宽按内容自适应
        m_fileListView.AutoFitColumns();
        return true;
    default:
        break;
    }

    int notification = HIWORD(wParam);

    if (notification == BN_CLICKED)
    {
        switch (controlId)
        {
        case kControlIdBack:
            GoBack();
            return true;
        case kControlIdForward:
            GoForward();
            return true;
        case kControlIdUp:
            GoUp();
            return true;
        case kControlIdHome:
            // 主页：去「主文件夹」（和 Ctrl+T 开的主文件夹窗口、导航栏里那一项一致）
            NavigateToPath(shell::kTopDesktopPath);
            return true;
        case kControlIdRefresh:
            RefreshCurrentFolder();
            return true;
        case kControlIdThisPc:
            // 计算机图标：去「此电脑」（虚拟文件夹，路径是它的 CLSID）
            NavigateToPath(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}");
            return true;
        case kControlIdSettings:
        {
            // 设置窗口（右键菜单图标、显示隐藏文件、默认文件管理器）
            //
            // 显示隐藏文件 / 显示系统文件这两个开关一改，当前目录的内容就会变，
            // 所以记下改之前的值，关窗后发现有变化就按新规则重新枚举一次。
            const core::Settings& settings = core::Settings::Instance();
            const bool wasHidden = settings.ShowHiddenFiles();
            const bool wasSystem = settings.ShowSystemFiles();
            const bool wasOverlay = settings.OverlayEnabled();
            const bool wasThumbnails = settings.ShowThumbnails();

            SettingsDialog dialog;
            dialog.ShowModal(m_hWnd);

            // Shell 窗口集成开关可能变了：按新设置注册/注销
            SyncShellWindowRegistration();
            ApplyWindowModeFromSettings();

            // 显示方式表改了：当前目录内存态重套一次（不重扫盘）
            if (dialog.DisplayDefaultsDirty())
            {
                ApplyDisplayDefaultsToCurrent();
            }

            if (wasHidden != settings.ShowHiddenFiles() ||
                wasSystem != settings.ShowSystemFiles() ||
                wasOverlay != settings.OverlayEnabled() ||
                wasThumbnails != settings.ShowThumbnails() ||
                dialog.OverlayConfigDirty())
            {
                RefreshCurrentFolder();
            }
            return true;
        }
        case kControlIdNewFolder:
            // 工具栏「新建文件夹」：和右键「新建文件夹」/Ctrl+Shift+N 走同一条路
            // （建完选中刚建的文件夹并直接进入改名；虚拟目录里按钮是灰的，点不动）
            DoNewFolder();
            return true;
        case kControlIdNewFile:
            // 工具栏「新建文件」：在按钮下方弹「新建」菜单（和右键里那个子菜单同一份内容）
            ShowToolbarNewFileMenu();
            return true;
        case kControlIdZoomIn:
            // 状态栏右侧「缩略图」按钮：和 Ctrl+滚轮向上一样逐档放大（到 256 档时按钮已置灰点不动）
            StepViewZoom(true);
            return true;
        case kControlIdZoomOut:
            // 状态栏左侧「列表」按钮：一下回到最小档（第 0 档，恢复离开前的具体视图，不一定是详细列表）
            StepViewToMinimum();
            return true;
        default:
            break;
        }
    }
    return false;
}

// ----------------------------------------------------------------------------
// 窗口创建：初始化图标缓存、建子控件、恢复上次的样子、打开启动目录
//
// 原来整段在 HandleMessage 的 WM_CREATE 分支里，抽出来以后消息分发更薄。
// ----------------------------------------------------------------------------
void MainWindow::OnCreate()
{
    // 父窗口绘制时跳过子控件占的区域，避免拖动分隔线时整片重画闪烁
    LONG_PTR windowStyle = ::GetWindowLongPtrW(m_hWnd, GWL_STYLE);
    ::SetWindowLongPtrW(m_hWnd, GWL_STYLE, windowStyle | WS_CLIPCHILDREN);

    // 图标缓存必须先初始化：左侧导航栏建树时就要用它取图标
    if (m_iconCache.Initialize())
    {
        Logger::Info(L"系统图标列表初始化成功");
    }
    else
    {
        Logger::Warn(L"系统图标列表初始化失败，界面将不显示图标");
    }

    CreateChildControls();
    m_fileListView.SetIconCache(&m_iconCache);

    // 拖完表头列宽，把三列宽度记进配置（下次打开还是这个宽度）
    m_fileListView.SetColumnWidthChangedCallback([this]()
    {
        SaveWindowState();
    });

    // 阶段 10：把上次记下来的样子恢复出来（左栏宽度、三列宽度、查看模式）
    RestoreSavedLayout();

    // 从本程序把文件拖到别处并且是"移动"时，源目录内容已经变了，要刷新列表
    m_fileListView.SetDragCompletedCallback([this](DWORD)
    {
        RefreshCurrentFolder();
    });

    // 拖出前把路径准备好：普通文件原样返回；压缩包内部的项先解到临时目录
    m_fileListView.SetPrepareDragPathsCallback([this](const std::vector<std::wstring>& paths)
    {
        return PrepareDragPaths(paths);
    });

    // 选中项变了：状态栏里的"选中 N 项 / 总大小"要跟着变
    //
    // 不能在这里立刻算：虚拟列表在 Shift 多选时是先发通知、后提交选中状态，
    // 立刻查会读到旧值（0 项）。丢一条消息到队尾，合并成一次刷新。
    m_fileListView.SetSelectionChangedCallback([this]()
    {
        if (!m_selectionRefreshPending)
        {
            m_selectionRefreshPending = true;
            ::PostMessageW(m_hWnd, WM_APP_SELECTION_CHANGED, 0, 0);
        }
    });

    // 注册拖放接收：资源管理器/桌面/别的程序把文件拖进列表或左栏都能落地
    RegisterDropTargets();

    // 右键菜单要用的数据：「新建」项清单 + 菜单小图标，全部在后台准备，
    // 不占启动时间；菜单弹出时只读内存
    StartBackgroundMenuData();

    // 临时缓存清理也丢后台线程：枚举、判时间、删除都不挡启动界面；
    // 一次性任务，detach 即可，退出时没删完的留到下次启动再清。
    //
    // 整个进程只跑一次：这个函数是"每个窗口建出来"都会走的，多开几个窗口就会
    // 起好几条清理线程同时扫同一批目录（重复 I/O + 互相抢着删 + 日志刷屏），
    // 所以用 call_once 兜住。首次调用者起线程，后面的窗口直接跳过。
    static std::once_flag s_tempCleanupOnce;
    std::call_once(s_tempCleanupOnce, []
    {
        std::thread([]{ shell::CleanupTempCache(); }).detach();
    });

    LayoutChildren();

    // 上次停在哪个目录就直接打开哪个（目录已经不在了就回 C:\）
    std::wstring startPath;

    // 「在新窗口中打开」等带命令行参数启动时，优先用参数里的目录
    if (!m_startupPath.empty() && IsStartPathUsable(m_startupPath))
    {
        startPath = m_startupPath;
        Logger::Info(L"按命令行参数启动：" + startPath);
    }
    else
    {
        if (!m_startupPath.empty())
        {
            Logger::Warn(L"命令行给的目录不可用：" + m_startupPath);
        }

        startPath = core::Settings::Instance().LastFolder();

        if (startPath.empty() || !IsStartPathUsable(startPath))
        {
            if (!startPath.empty())
            {
                Logger::Warn(L"上次的目录已经不在了，改回默认目录：" + startPath);
            }
            startPath = kInitialPath;
        }
    }

    Logger::Info(L"启动目录：" + startPath);

    bool restoredSession = false;
    if (m_restoreTabsOnStartup && core::Settings::Instance().TabsEnabled())
    {
        restoredSession = RestoreTabSession();
    }

    if (!restoredSession)
    {
        m_tabs.clear();
        TabState first;
        first.path = startPath;
        first.title = TabTitleForPath(startPath);
        first.history.Reset(startPath);
        first.viewMode = m_viewMode;
        first.viewModeManual = m_viewModeManual;
        first.sortColumn = m_sortColumn;
        first.sortAscending = m_sortAscending;
        m_tabs.push_back(std::move(first));
        m_activeTab = 0;
        m_history = m_tabs[0].history;
    }

    LayoutChildren();
    StartEnumeration(m_tabs[m_activeTab].path);

    // 启动 1.2 秒后再开始预热扩展名图标：此刻窗口已经显示、枚举也起了，
    // 不让预热和"打开首屏"抢同一段时间（预热本身见 WarmUpExtensionIcons）
    ::SetTimer(m_hWnd, kIconWarmTimerId, kIconWarmDelayMs, nullptr);

    // Shell 窗口集成：开关打开时把主窗口注册进 IShellWindows（默认关，零影响）
    SyncShellWindowRegistration();
}

// ----------------------------------------------------------------------------
// 启动空闲预热：把常用扩展名的图标先问一遍
//
// 扩展名图标是按"这一行真要画了才问系统"取的，第一次碰到某个扩展名时要加载
// 对应的 Shell 扩展 DLL（实测 .pdf 一次 51 ms），所以第一次打开目录时
// 第一屏图标会一格一格地"蹦"出来。
//
// 这里在启动 1.2 秒后把二十来个常见扩展名各问一遍（文件名是假的不存在也无所谓，
// 按扩展名查不碰文件），之后打开任何目录都直接命中内存表。
//
// 只能放在界面线程：索引要追加进界面线程自己那份图像列表。
// 耗时实测二十来个扩展名合计约一百多毫秒，发生在窗口已能操作之后，用户感觉不到。
// ----------------------------------------------------------------------------
void MainWindow::WarmUpExtensionIcons()
{
    static const wchar_t* const kCommonNames[] =
    {
        L"warmup.txt",  L"warmup.pdf",  L"warmup.doc",  L"warmup.docx",
        L"warmup.xls",  L"warmup.xlsx", L"warmup.ppt",  L"warmup.pptx",
        L"warmup.jpg",  L"warmup.png",  L"warmup.gif",  L"warmup.bmp",
        L"warmup.zip",  L"warmup.rar",  L"warmup.7z",   L"warmup.exe",
        L"warmup.msi",  L"warmup.lnk",  L"warmup.mp4",  L"warmup.mp3",
        L"warmup.ini",  L"warmup.reg",  L"warmup.bat",  L"warmup.dll",
    };

    for (const auto* name : kCommonNames)
    {
        m_iconCache.GetIconIndex(name, false, shell::IconCache::IconSize::Small);
        m_iconCache.GetIconIndex(name, false, shell::IconCache::IconSize::Large);
    }

    Logger::Info(L"扩展名图标预热完成（24 种，小/大两档）");
}

// ----------------------------------------------------------------------------
// Shell 窗口集成：按设置注册 / 注销
//
// 注册本身是纯运行时的（不写注册表）：开关一关就 Revoke，行为回到以前。
// ----------------------------------------------------------------------------
void MainWindow::SyncShellWindowRegistration()
{
    const bool enabled = core::Settings::Instance().ShellWindowIntegration();

    if (!enabled)
    {
        if (m_shellWindowHost)
        {
            m_shellWindowHost->Revoke();
            m_shellWindowHost.reset();
            Logger::Info(L"Shell 窗口集成：已关闭");
        }
        return;
    }

    if (!m_shellWindowHost)
    {
        m_shellWindowHost = std::make_unique<ui::ShellWindowHost>();
    }

    if (!m_shellWindowHost->IsRegistered())
    {
        m_shellWindowHost->Register(m_hWnd, m_history.Current());
    }
    else
    {
        m_shellWindowHost->UpdateFolder(m_history.Current());
    }
}

// ----------------------------------------------------------------------------
// 其它程序发来的"打开文件夹并选中"（WM_COPYDATA 0xE32EE32E）
//
// 数据格式：ULONG count; ULONG flags; 然后 count 个子项 PIDL（相对当前目录）。
// 只做解析 + 选中，不做导航/枚举——调用方在同步等我们返回。
// ----------------------------------------------------------------------------
void MainWindow::HandleShellSelectRequest(const void* data, DWORD size)
{
    if (data == nullptr || size < 2 * sizeof(ULONG))
    {
        return;
    }

    const BYTE* p = static_cast<const BYTE*>(data);
    const BYTE* const end = p + size;

    ULONG count = 0;
    ULONG flags = 0;
    std::memcpy(&count, p, sizeof(count));
    p += sizeof(count);
    std::memcpy(&flags, p, sizeof(flags));
    p += sizeof(flags);
    (void)flags;

    if (count == 0 || count > 64)
    {
        return;
    }

    const std::wstring folder = m_history.Current();

    PIDLIST_ABSOLUTE folderPidl = nullptr;
    if (FAILED(::SHParseDisplayName(folder.c_str(), nullptr, &folderPidl, 0, nullptr)) ||
        folderPidl == nullptr)
    {
        Logger::Info(L"Shell 窗口：定位请求的目录解析失败：" + folder);
        return;
    }

    std::vector<std::wstring> files;

    for (ULONG i = 0; i < count && p + sizeof(USHORT) <= end; ++i)
    {
        const ITEMID_CHILD* child = reinterpret_cast<const ITEMID_CHILD*>(p);
        const UINT childSize = ::ILGetSize(child);

        if (childSize < sizeof(USHORT) || p + childSize > end)
        {
            break;
        }

        PIDLIST_ABSOLUTE full = ::ILCombine(folderPidl, child);
        wchar_t path[MAX_PATH * 2] = {};

        if (full != nullptr && ::SHGetPathFromIDListW(full, path) && path[0] != L'\0')
        {
            files.emplace_back(path);
        }
        if (full != nullptr)
        {
            ::ILFree(full);
        }

        p += childSize;
    }

    ::ILFree(folderPidl);

    if (files.empty())
    {
        Logger::Info(L"Shell 窗口：收到定位请求，但没有解析出文件路径");
        return;
    }

    m_fileListView.SelectPaths(files);
    m_fileListView.EnsureVisiblePath(files.front());

    Logger::Info(L"Shell 窗口：已定位并选中 " + std::to_wstring(files.size()) + L" 项");
}

// ============================================================================
// 导航
// ============================================================================

void MainWindow::NavigateToPath(const std::wstring& path)
{
    if (path.empty())
    {
        return;
    }

    Logger::Info(L"导航到：" + path);

    // 地址栏「运行命令 / 打开网址」开关打开时，先按 网址 → 命令/文档 → 目录 分流。
    // LaunchFromAddressBar 返回 true 表示已经启动了网址 / 程序 / 文档，窗口停在
    // 当前目录，不再枚举；返回 false 表示认不出，维持原来的目录枚举流程。
    if (core::Settings::Instance().AddressBarRunEnabled() &&
        LaunchFromAddressBar(path))
    {
        return;
    }

    // 历史栈推迟到枚举成功后再记：万一这个路径打不开，不污染后退 / 向上。
    // m_navFromEdit 由地址栏回调按当时是否处于编辑态填好。
    StartEnumeration(path, /*pushHistory=*/true);
}

// ----------------------------------------------------------------------------
// 地址栏回车分流：网址 → 默认浏览器；命令 / 程序 → 运行；已存在的文档 → 按关联打开。
//
// 返回 true：已经按网址 / 命令 / 文档处理（无论成败），不再当目录枚举；
// 返回 false：认不出（或解析出来是个目录），调用方维持原来的目录枚举流程。
// ----------------------------------------------------------------------------
bool MainWindow::LaunchFromAddressBar(const std::wstring& text)
{
    const addressinput::Result parsed = addressinput::Parse(text);

    // 命名空间路径 / 认不出：交回目录枚举
    if (parsed.kind == addressinput::Kind::Path)
    {
        return false;
    }

    const std::wstring workDir = CurrentPath();

    // 启动成功后：窗口停在当前目录，收起还开着的编辑框，地址栏回填成当前路径。
    auto settleOnCurrentFolder = [this]()
    {
        ApplyAddressBar(CurrentPath());
        m_addressBar.EndEditing();
        m_navFromEdit = false;
    };

    // 失败：保留编辑框并染红；按需求三口径不走状态栏、不弹系统错误框。
    // 复位来源标记，避免影响后续非编辑来源。
    auto markFailed = [this]()
    {
        if (m_navFromEdit)
        {
            m_addressBar.SetEditError(true);
        }
        m_navFromEdit = false;
    };

    // 交默认浏览器打开网址
    auto openUrl = [&](const std::wstring& url) -> bool
    {
        HINSTANCE result = ::ShellExecuteW(m_hWnd, L"open", url.c_str(),
                                           nullptr, workDir.c_str(), SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(result) > 32)
        {
            Logger::Info(L"地址栏打开网址：" + url);
            settleOnCurrentFolder();
            return true;
        }
        Logger::Error(L"打开网址失败：" + url);
        markFailed();
        return true;
    };

    // 是不是盘符绝对路径（C:\…）或 UNC 路径（\\服务器\…）。
    auto isAbsolutePathLike = [](const std::wstring& s)
    {
        const bool driveAbsolute = s.size() >= 2 && s[1] == L':' &&
            ((s[0] >= L'A' && s[0] <= L'Z') ||
             (s[0] >= L'a' && s[0] <= L'z'));
        const bool uncAbsolute = s.size() >= 2 &&
            s[0] == L'\\' && s[1] == L'\\';
        return driveAbsolute || uncAbsolute;
    };

    // 在本地解析候选名：先当前目录相对路径 / 绝对路径，再退到 PATH（按原名查，不补扩展名）。
    // 命中时填 outPath、outIsDir 并返回 true；本地不存在返回 false。
    auto resolveLocal = [&](const std::wstring& name,
                            std::wstring& outPath, bool& outIsDir) -> bool
    {
        std::wstring candidate = name;
        if (!isAbsolutePathLike(name) && !workDir.empty())
        {
            candidate = workDir + L"\\" + name;
        }

        DWORD attr = ::GetFileAttributesW(candidate.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES)
        {
            outPath  = candidate;
            outIsDir = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
            return true;
        }

        // PATH 兜底（可执行程序装在搜索路径里时）；文档一般不在 PATH，查到也照走文件流程。
        wchar_t found[32768] = {};
        if (::SearchPathW(nullptr, name.c_str(), nullptr, 32768, found, nullptr) > 0)
        {
            attr = ::GetFileAttributesW(found);
            if (attr != INVALID_FILE_ATTRIBUTES)
            {
                outPath  = found;
                outIsDir = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
                return true;
            }
        }
        return false;
    };

    // 打开一个已存在的本地文件：可执行 / 脚本直接运行（参数透传），
    // 文档先走「打开方式」账本，没接管再按系统默认关联兜底。
    auto openLocalFile = [&](const std::wstring& path, const std::wstring& args) -> bool
    {
        const std::wstring extension = shell::ExtensionKeyForPath(path);
        const wchar_t* argPtr = args.empty() ? nullptr : args.c_str();

        if (addressinput::IsExecutableExtension(extension))
        {
            HINSTANCE result = ::ShellExecuteW(m_hWnd, L"open", path.c_str(),
                                                argPtr, workDir.c_str(), SW_SHOWNORMAL);
            if (reinterpret_cast<INT_PTR>(result) > 32)
            {
                Logger::Info(L"地址栏运行程序：" + path);
                settleOnCurrentFolder();
                return true;
            }
            Logger::Error(L"运行程序失败：" + path);
            markFailed();
            return true;
        }

        if (TryOpenFileWithOurChoice(path, extension))
        {
            settleOnCurrentFolder();
            return true;
        }
        if (shell::LaunchWithSystemDefault(m_hWnd, path))
        {
            settleOnCurrentFolder();
            return true;
        }
        Logger::Error(L"打开文档失败：" + path);
        markFailed();
        return true;
    };

    // 命中本地目录：直接用查到的完整路径进目录。这里不能回传输入的裸名——
    // 枚举层按进程工作目录解析相对名，会找不到浏览目录下的同名文件夹而染红。
    auto openDirectory = [&](const std::wstring& path) -> bool
    {
        StartEnumeration(path, /*pushHistory=*/true);
        return true;
    };

    // ---------------- 纯网址：直接交默认浏览器 ----------------
    if (parsed.kind == addressinput::Kind::Url)
    {
        return openUrl(parsed.url);
    }

    // ---- 歧义后缀（com/cc/pl/ai）：先复核本地有没有同名文件 / 目录，
    //      命中走文件 / 目录，本地没有再当网址开浏览器 ----
    if (parsed.kind == addressinput::Kind::Ambiguous)
    {
        std::wstring localPath;
        bool localIsDir = false;
        if (resolveLocal(parsed.executable, localPath, localIsDir))
        {
            if (localIsDir)
            {
                return openDirectory(localPath);
            }
            return openLocalFile(localPath, parsed.arguments);
        }
        return openUrl(parsed.url);
    }

    // ---------------- 命令 / 文档 ----------------
    // 完整路径（盘符 / UNC）里可能带空格且用户没加引号：先用整条原文复核磁盘，
    // 命中就把空格算进路径名，当一个文档 / 目录打开；整条查不到，再用命令行拆分出的
    // 程序名 + 参数走命令流程，避免误伤 `notepad a.txt`、`C:\tools\app.exe --help` 这类。
    std::wstring localPath;
    bool         localIsDir = false;
    bool         localHit   = false;
    bool         fromWhole  = false;

    if (isAbsolutePathLike(parsed.raw))
    {
        if (resolveLocal(parsed.raw, localPath, localIsDir))
        {
            localHit  = true;
            fromWhole = true;
        }
    }
    if (!localHit &&
        resolveLocal(parsed.executable, localPath, localIsDir))
    {
        localHit  = true;
        fromWhole = false;
    }

    if (localHit)
    {
        if (localIsDir)
        {
            return openDirectory(localPath);
        }
        // 整条命中时没有可拆分的参数；拆分命中时透传原参数原文。
        return openLocalFile(localPath, fromWhole ? std::wstring() : parsed.arguments);
    }

    // 本地没有：按命令交给系统，由它按 PATH 找可执行；参数透传，工作目录当前目录。
    const wchar_t* args = parsed.arguments.empty()
                              ? nullptr : parsed.arguments.c_str();
    HINSTANCE result = ::ShellExecuteW(m_hWnd, L"open", parsed.executable.c_str(),
                                       args, workDir.c_str(), SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(result) > 32)
    {
        Logger::Info(L"地址栏运行命令：" + parsed.executable);
        settleOnCurrentFolder();
        return true;
    }

    Logger::Error(L"运行命令失败：" + parsed.executable);
    markFailed();
    return true;
}

// ============================================================================
// 标签：快照 / 恢复 / 新建 / 关闭
// ============================================================================

void MainWindow::SaveTabSession()
{
    std::vector<core::TabSessionEntry> entries;
    entries.reserve(m_tabs.size());

    for (const TabState& tab : m_tabs)
    {
        if (tab.path.empty())
        {
            continue;
        }

        core::TabSessionEntry entry;
        entry.path = tab.path;
        entry.viewMode = static_cast<int>(tab.viewMode);
        entry.viewModeManual = tab.viewModeManual;
        entry.sortColumn = tab.sortColumn;
        entry.sortAscending = tab.sortAscending;
        entries.push_back(std::move(entry));
    }

    if (!entries.empty())
    {
        core::Settings& settings = core::Settings::Instance();
        settings.SetTabSession(entries);
        settings.SetActiveTabIndex(static_cast<int>(m_activeTab));
    }
}

bool MainWindow::RestoreTabSession()
{
    const core::Settings& settings = core::Settings::Instance();
    const std::vector<core::TabSessionEntry>& session = settings.TabSession();
    if (session.empty())
    {
        return false;
    }

    std::vector<TabState> restored;
    restored.reserve(session.size());

    for (const core::TabSessionEntry& entry : session)
    {
        if (entry.path.empty() || !IsStartPathUsable(entry.path))
        {
            Logger::Warn(L"恢复标签：路径不可用，跳过 " + entry.path);
            continue;
        }

        int viewMode = entry.viewMode;
        if (viewMode < 0 || viewMode > static_cast<int>(FileListView::ViewMode::Icon256))
        {
            viewMode = static_cast<int>(FileListView::ViewMode::Details);
        }

        TabState tab;
        tab.path = entry.path;
        tab.title = TabTitleForPath(entry.path);
        tab.history.Reset(entry.path);
        tab.viewMode = static_cast<FileListView::ViewMode>(viewMode);
        tab.viewModeManual = entry.viewModeManual;
        tab.sortColumn = entry.sortColumn;
        tab.sortAscending = entry.sortAscending;
        restored.push_back(std::move(tab));
    }

    if (restored.empty())
    {
        return false;
    }

    m_tabs = std::move(restored);

    int active = settings.ActiveTabIndex();
    if (active < 0 || active >= static_cast<int>(m_tabs.size()))
    {
        active = 0;
    }
    m_activeTab = static_cast<size_t>(active);

    const TabState& current = m_tabs[m_activeTab];
    m_history = current.history;
    m_viewMode = current.viewMode;
    m_viewModeManual = current.viewModeManual;
    m_sortColumn = current.sortColumn;
    m_sortAscending = current.sortAscending;
    m_navOrigins.clear();

    Logger::Info(L"恢复上次标签：" + std::to_wstring(m_tabs.size()) +
                 L" 个，活动标签=" + std::to_wstring(m_activeTab));
    return true;
}

void MainWindow::SaveActiveTab()
{
    if (m_tabs.empty() || m_activeTab >= m_tabs.size())
    {
        return;
    }

    TabState& tab = m_tabs[m_activeTab];
    tab.path            = m_history.Current();
    tab.title           = TabTitleForPath(tab.path);
    tab.history         = m_history;
    tab.viewMode        = m_viewMode;
    tab.viewModeManual  = m_viewModeManual;
    tab.sortColumn      = m_sortColumn;
    tab.sortAscending   = m_sortAscending;
    tab.selectedPaths   = m_fileListView.GetSelectedPaths();
    tab.topItemPath     = m_fileListView.GetTopItemPath();
    tab.origins         = m_navOrigins;

    if (auto current = CurrentResult())
    {
        tab.cachedResult = std::move(current);
    }
    // 记下这份缓存生成时的目录时间戳，供切标签时做新鲜度校验（方案二）
    tab.dirLastWrite = ReadDirLastWriteTime(tab.path);
    tab.lastUsed = ++m_tabUseCounter;
    TrimTabCache();
}

void MainWindow::RestoreTab(size_t index)
{
    if (index >= m_tabs.size())
    {
        return;
    }

    m_activeTab = index;

    TabState& tab = m_tabs[index];

    // 方案二：缓存是离开时的旧快照，先对一下目录时间戳。后台被别的程序/别的窗口
    // 增删过条目，时间戳对不上就撕掉旧缓存，切过去重新枚举；时间戳缺失或取不到
    // 磁盘信息时 TabCacheStillFresh 保守返回 true，不动缓存。
    //
    // 回收站是虚拟目录，读不到目录时间戳，上面的校验对它失效。稳妥版口径：回收站
    // 标签保留旧快照先贴上兜底（切回不白屏），由 StartEnumeration 贴快照后仍起
    // 后台枚举拉最新对齐；不再在这里无条件撕掉。非回收站标签仍按新鲜度决定撕不撕。
    const bool isRecycleBinTab =
        ::_wcsicmp(tab.path.c_str(), kRecycleBinPath) == 0;

    if (tab.cachedResult != nullptr && !isRecycleBinTab && !TabCacheStillFresh(tab))
    {
        tab.cachedResult.reset();
        tab.dirLastWrite = {};
    }

    m_history              = tab.history;
    m_viewMode             = tab.viewMode;
    m_viewModeManual       = tab.viewModeManual;
    m_sortColumn           = tab.sortColumn;
    m_sortAscending        = tab.sortAscending;
    m_navOrigins           = tab.origins;
    m_pendingSelection     = tab.selectedPaths;
    m_pendingTopItem       = tab.topItemPath;
    m_pendingCachedResult  = tab.cachedResult;

    const int tabHeight = TabBarHeight();
    RECT strip = { 0, 0, 0, tabHeight };
    ::GetClientRect(m_hWnd, &strip);
    strip.bottom = tabHeight;
    ::InvalidateRect(m_hWnd, &strip, FALSE);

    StartEnumeration(tab.path);
}

void MainWindow::ActivateTab(size_t index)
{
    if (index >= m_tabs.size() || index == m_activeTab)
    {
        return;
    }

    SaveActiveTab();
    RestoreTab(index);
}

void MainWindow::NewTab(const std::wstring& path)
{
    if (path.empty())
    {
        return;
    }

    if (!core::Settings::Instance().TabsEnabled())
    {
        OpenFolderInNewWindow(path, true);
        return;
    }

    SaveActiveTab();

    TabState tab;
    tab.path            = path;
    tab.title           = TabTitleForPath(path);
    tab.history.Reset(path);
    tab.viewMode        = m_viewMode;
    tab.viewModeManual  = false;
    tab.sortColumn      = m_sortColumn;
    tab.sortAscending   = m_sortAscending;

    const size_t insertAt = m_tabs.size();
    m_tabs.push_back(std::move(tab));

    // 新标签在最右；如果已经溢出，下一次绘制会把它滚到可见位置
    m_tabScrollOffset = INT_MAX;
    RestoreTab(insertAt);
}

// 撤销删除后跳转回收站：先看是否已经有回收站标签，有就激活复用，没有再新开。
// 标签由用户手动关闭，这里不自动关；旧目录标签在 SaveActiveTab 里缓存保留。
void MainWindow::OpenRecycleBinTab()
{
    for (size_t i = 0; i < m_tabs.size(); ++i)
    {
        if (::_wcsicmp(m_tabs[i].path.c_str(), kRecycleBinPath) == 0)
        {
            ActivateTab(i);
            return;
        }
    }

    NewTab(kRecycleBinPath);
}

void MainWindow::CloseTab(size_t index)
{
    if (m_tabs.empty() || index >= m_tabs.size())
    {
        return;
    }

    if (!core::Settings::Instance().TabsEnabled())
    {
        ::PostMessageW(m_hWnd, WM_CLOSE, 0, 0);
        return;
    }

    // 最后一个：后台模式隐藏到托盘，否则正常关窗口
    if (m_tabs.size() == 1)
    {
        if (m_hideOnClose)
        {
            ::ShowWindow(m_hWnd, SW_HIDE);
        }
        else
        {
            ::PostMessageW(m_hWnd, WM_CLOSE, 0, 0);
        }
        return;
    }

    SaveActiveTab();
    m_tabs.erase(m_tabs.begin() + static_cast<ptrdiff_t>(index));

    size_t next = m_activeTab;
    if (index < m_activeTab)
    {
        next = m_activeTab - 1;
    }
    else if (index == m_activeTab)
    {
        next = (index < m_tabs.size()) ? index : m_tabs.size() - 1;
    }

    RestoreTab(next);
}

void MainWindow::CloseOtherTabs(size_t keepIndex)
{
    if (keepIndex >= m_tabs.size())
    {
        return;
    }

    if (keepIndex != m_activeTab)
    {
        ActivateTab(keepIndex);
        if (m_activeTab != keepIndex)
        {
            return;
        }
    }

    if (m_tabs.size() <= 1)
    {
        return;
    }

    SaveActiveTab();

    TabState keep = std::move(m_tabs[m_activeTab]);
    m_tabs.clear();
    m_tabs.push_back(std::move(keep));
    m_activeTab = 0;

    TrimTabCache();

    RECT strip = {};
    ::GetClientRect(m_hWnd, &strip);
    strip.bottom = TabBarHeight();
    ::InvalidateRect(m_hWnd, &strip, FALSE);
}

void MainWindow::CloseAllTabsToHome(size_t targetIndex)
{
    if (targetIndex >= m_tabs.size())
    {
        return;
    }

    if (targetIndex != m_activeTab)
    {
        ActivateTab(targetIndex);
        if (m_activeTab != targetIndex)
        {
            return;
        }
    }

    // 当前标签打开主文件夹，然后只保留这一个标签
    NavigateToPath(shell::kHomeFolderPath);
    CloseOtherTabs(m_activeTab);
}

void MainWindow::ShowTabContextMenu(POINT clientPoint, size_t tabIndex)
{
    if (tabIndex >= m_tabs.size())
    {
        return;
    }

    constexpr UINT kMenuClose = 5001;
    constexpr UINT kMenuCloseOthers = 5002;
    constexpr UINT kMenuCloseAll = 5003;

    HMENU menu = ::CreatePopupMenu();
    if (menu == nullptr)
    {
        return;
    }

    m_menuDrawItems.clear();

    auto addModernItem = [&](UINT id, const wchar_t* text)
    {
        auto data = std::make_unique<MenuDrawItem>();
        data->text = text;
        data->modern = true;
        MenuDrawItem* raw = data.get();
        m_menuDrawItems.push_back(std::move(data));
        ::AppendMenuW(menu, MF_OWNERDRAW, id, reinterpret_cast<LPCWSTR>(raw));
    };

    addModernItem(kMenuClose, L"关闭标签");
    addModernItem(kMenuCloseOthers, L"关闭其它标签");
    addModernItem(kMenuCloseAll, L"关闭所有标签");

    HBRUSH menuBackground = ::CreateSolidBrush(RGB(255, 255, 255));
    MENUINFO menuInfo = {};
    menuInfo.cbSize = sizeof(menuInfo);
    menuInfo.fMask = MIM_BACKGROUND;
    menuInfo.hbrBack = menuBackground;
    ::SetMenuInfo(menu, &menuInfo);

    POINT screenPoint = clientPoint;
    ::ClientToScreen(m_hWnd, &screenPoint);

    ::SetForegroundWindow(m_hWnd);
    const UINT command = ::TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
        screenPoint.x, screenPoint.y, 0, m_hWnd, nullptr);
    ::DestroyMenu(menu);
    if (menuBackground != nullptr)
    {
        ::DeleteObject(menuBackground);
    }
    m_menuDrawItems.clear();
    ::PostMessageW(m_hWnd, WM_NULL, 0, 0);

    // 菜单打开期间标签可能被别处改掉
    if (tabIndex >= m_tabs.size())
    {
        return;
    }

    switch (command)
    {
    case kMenuClose:
        CloseTab(tabIndex);
        break;
    case kMenuCloseOthers:
        CloseOtherTabs(tabIndex);
        break;
    case kMenuCloseAll:
        CloseAllTabsToHome(tabIndex);
        break;
    default:
        break;
    }
}

void MainWindow::UpdateActiveTabFromCurrent()
{
    if (m_tabs.empty() || m_activeTab >= m_tabs.size())
    {
        return;
    }

    TabState& tab = m_tabs[m_activeTab];
    tab.path           = m_history.Current();
    tab.title          = TabTitleForPath(tab.path);
    tab.history        = m_history;
    tab.viewMode       = m_viewMode;
    tab.viewModeManual = m_viewModeManual;
    tab.sortColumn     = m_sortColumn;
    tab.sortAscending  = m_sortAscending;
    tab.selectedPaths  = m_fileListView.GetSelectedPaths();
    tab.topItemPath    = m_fileListView.GetTopItemPath();
    tab.origins        = m_navOrigins;

    if (auto current = CurrentResult())
    {
        tab.cachedResult = std::move(current);
    }
    // 记下这份缓存生成时的目录时间戳，供切标签时做新鲜度校验（方案二）
    tab.dirLastWrite = ReadDirLastWriteTime(tab.path);
    tab.lastUsed = ++m_tabUseCounter;
    TrimTabCache();

    const int tabHeight = TabBarHeight();
    RECT strip = { 0, 0, 0, tabHeight };
    ::GetClientRect(m_hWnd, &strip);
    strip.bottom = tabHeight;
    ::InvalidateRect(m_hWnd, &strip, FALSE);
}

void MainWindow::TrimTabCache()
{
    std::vector<size_t> cached;
    for (size_t i = 0; i < m_tabs.size(); ++i)
    {
        if (m_tabs[i].cachedResult != nullptr)
        {
            cached.push_back(i);
        }
    }

    // 回收站标签的快照优先保留：它是"切回标签不白屏"的唯一兜底，
    // 一旦被裁掉，切回去就只能干等一次 2~3 秒的全量枚举（3600+ 条目）。
    // 所以排序时把回收站排到最前，下面的裁剪规则也不动它。
    std::sort(cached.begin(), cached.end(), [this](size_t left, size_t right)
    {
        const bool leftBin  = ::_wcsicmp(m_tabs[left].path.c_str(), kRecycleBinPath) == 0;
        const bool rightBin = ::_wcsicmp(m_tabs[right].path.c_str(), kRecycleBinPath) == 0;
        if (leftBin != rightBin)
        {
            return leftBin;
        }
        return m_tabs[left].lastUsed > m_tabs[right].lastUsed;
    });

    // 隐藏时只留当前标签；显示时保留所有访问过的标签，
    // 但总条目仍有上限，防止几个大目录把内存撑爆
    const size_t maxCachedTabs = m_cacheHiddenOnly ? 1 : m_tabs.size();
    constexpr size_t kMaxCachedEntries = 60000;
    size_t totalEntries = 0;

    for (size_t rank = 0; rank < cached.size(); ++rank)
    {
        TabState& tab = m_tabs[cached[rank]];
        const size_t entries = tab.cachedResult->entries.size();
        const bool   isBin   = ::_wcsicmp(tab.path.c_str(), kRecycleBinPath) == 0;

        // 回收站快照不参与裁剪（宁可多占几 MB，也不要切回去白屏）
        if (!isBin && (rank >= maxCachedTabs || totalEntries + entries > kMaxCachedEntries))
        {
            tab.cachedResult.reset();
            tab.dirLastWrite = {};
        }
        else
        {
            totalEntries += entries;
        }
    }
}

// ----------------------------------------------------------------------------
// 方案一：当前目录内容变了，把其他标签里同一目录的旧条目缓存一并清掉。
//
// 背景：窗口只有一个列表控件，每个标签各自存一份条目快照。之前 A 标签删/改了
// 当前目录，只刷新 A 自己；B 标签开着同一个目录，留下的还是旧快照，切过去
// 缓存命中就直接贴旧列表，被删的文件还在，非得 F5。这里在当前目录刷新完成后，
// 顺手把同目录的其他标签缓存撕掉，下次切过去自然重新枚举。
//
// 只清条目缓存；选中项、滚动位置、视图、排序等状态字段在快照里独立保存，不动。
// ----------------------------------------------------------------------------
void MainWindow::InvalidateOtherTabCaches(const std::wstring& dirPath)
{
    // 虚拟命名空间、压缩包内部这类路径没有真实磁盘目录可比对，跳过
    if (dirPath.empty() || !shell::IsFileSystemPath(dirPath) ||
        shell::IsPathInsideContainer(dirPath))
    {
        return;
    }

    for (size_t i = 0; i < m_tabs.size(); ++i)
    {
        if (i == m_activeTab)
        {
            continue;   // 当前标签刚刷新过，缓存是新的，不清
        }

        TabState& tab = m_tabs[i];
        if (tab.cachedResult == nullptr)
        {
            continue;
        }

        if (::_wcsicmp(tab.path.c_str(), dirPath.c_str()) == 0)
        {
            tab.cachedResult.reset();
            tab.dirLastWrite = {};
        }
    }
}

// 回收站标签旧条目缓存的处置（见头文件注释）。
//
// 早期做法是这里直接把快照撕掉，切回去重新枚举——结果就是切回回收站先白屏两三秒
// （3600+ 条目一次枚举 2~3 秒），用户感知为"先空白"。
// 现在改成**保留快照**：切回标签时先把它贴上兜底（不白屏），StartEnumeration 对
// 回收站永远会起后台枚举拉最新，回来走 MergeResult 局部校正，所以旧快照不会长期
// 停在屏幕上。只有 dirLastWrite 清空表示"这份快照不可信"。
void MainWindow::InvalidateRecycleBinTabCache()
{
    for (size_t i = 0; i < m_tabs.size(); ++i)
    {
        TabState& tab = m_tabs[i];
        if (tab.cachedResult == nullptr)
        {
            continue;
        }

        if (::_wcsicmp(tab.path.c_str(), kRecycleBinPath) == 0)
        {
            // 快照留着当兜底，只把时间戳标记作废（回收站本来就取不到目录时间戳）
            tab.dirLastWrite = {};
        }
    }
}

// 方案二：读取目录的最后写入时间（UTC）。取不到（路径无效/不是真实目录/打不开）
// 返回全 0，上层遇到全 0 就跳过新鲜度比对。
FILETIME MainWindow::ReadDirLastWriteTime(const std::wstring& path)
{
    FILETIME zero = {};

    if (path.empty() || !shell::IsFileSystemPath(path) ||
        shell::IsPathInsideContainer(path))
    {
        return zero;
    }

    WIN32_FILE_ATTRIBUTE_DATA attr = {};
    if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attr))
    {
        return zero;
    }

    return attr.ftLastWriteTime;
}

// 方案二：判断这份标签缓存对当前磁盘内容是否还有效。
//   - 快照里没记时间戳（老快照/虚拟目录）→ 不校验，保留缓存；
//   - 磁盘信息取不到（目录刚被删/权限问题）→ 保守保留缓存，不误清；
//   - 两边时间戳一致 → 条目没增删过，缓存仍新鲜；不一致 → 已过期，需要重扫。
bool MainWindow::TabCacheStillFresh(const TabState& tab) const
{
    const bool hasStamp = tab.dirLastWrite.dwLowDateTime != 0 ||
                          tab.dirLastWrite.dwHighDateTime != 0;
    if (!hasStamp)
    {
        return true;
    }

    const FILETIME now = ReadDirLastWriteTime(tab.path);
    const bool nowValid = now.dwLowDateTime != 0 || now.dwHighDateTime != 0;
    if (!nowValid)
    {
        return true;
    }

    return ::CompareFileTime(&tab.dirLastWrite, &now) == 0;
}

void MainWindow::ApplyWindowModeFromSettings()
{
    const bool tabsEnabled = core::Settings::Instance().TabsEnabled();

    if (!tabsEnabled && m_tabs.size() > 1)
    {
        TabState keep = std::move(m_tabs[m_activeTab]);
        m_tabs.clear();
        m_tabs.push_back(std::move(keep));
        m_activeTab = 0;
    }

    LayoutChildren();
    ::InvalidateRect(m_hWnd, nullptr, TRUE);
}

void MainWindow::UpdateWindowResize()
{
    if (!m_resizingWindow)
    {
        return;
    }

    POINT cursor = {};
    ::GetCursorPos(&cursor);

    const int dx = cursor.x - m_resizeStartCursor.x;
    const int dy = cursor.y - m_resizeStartCursor.y;

    RECT rect = m_resizeStartRect;
    const int minWidth = Scale(480);
    const int minHeight = Scale(320);

    if (m_resizeHit == HTLEFT || m_resizeHit == HTTOPLEFT || m_resizeHit == HTBOTTOMLEFT)
    {
        rect.left += dx;
        if (rect.right - rect.left < minWidth) { rect.left = rect.right - minWidth; }
    }
    if (m_resizeHit == HTRIGHT || m_resizeHit == HTTOPRIGHT || m_resizeHit == HTBOTTOMRIGHT)
    {
        rect.right += dx;
        if (rect.right - rect.left < minWidth) { rect.right = rect.left + minWidth; }
    }
    if (m_resizeHit == HTTOP || m_resizeHit == HTTOPLEFT || m_resizeHit == HTTOPRIGHT)
    {
        rect.top += dy;
        if (rect.bottom - rect.top < minHeight) { rect.top = rect.bottom - minHeight; }
    }
    if (m_resizeHit == HTBOTTOM || m_resizeHit == HTBOTTOMLEFT || m_resizeHit == HTBOTTOMRIGHT)
    {
        rect.bottom += dy;
        if (rect.bottom - rect.top < minHeight) { rect.bottom = rect.top + minHeight; }
    }

    ::SetWindowPos(m_hWnd, nullptr, rect.left, rect.top,
                   rect.right - rect.left, rect.bottom - rect.top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
}

void MainWindow::LayoutWindowButtons(const RECT& clientRect)
{
    const int width = Scale(46);
    const int height = TabBarHeight();
    const int right = clientRect.right;

    m_closeButtonRect = { right - width, 0, right, height };
    m_maxButtonRect   = { right - width * 2, 0, right - width, height };
    m_minButtonRect   = { right - width * 3, 0, right - width * 2, height };
}

int MainWindow::HitTestWindowButton(POINT pt) const
{
    if (::PtInRect(&m_closeButtonRect, pt)) { return 2; }
    if (::PtInRect(&m_maxButtonRect, pt))   { return 1; }
    if (::PtInRect(&m_minButtonRect, pt))   { return 0; }
    return -1;
}

void MainWindow::ActivateWindowButton(int button)
{
    switch (button)
    {
    case 0:  ::ShowWindow(m_hWnd, SW_MINIMIZE); break;
    case 1:  ::ShowWindow(m_hWnd, ::IsZoomed(m_hWnd) ? SW_RESTORE : SW_MAXIMIZE); break;
    case 2:  ::PostMessageW(m_hWnd, WM_CLOSE, 0, 0); break;
    default: break;
    }
}

void MainWindow::DrawWindowButtons(HDC dc)
{
    auto drawButtonBackground = [&](const RECT& rect, bool hovered, bool pressed, bool isClose)
    {
        COLORREF bg;
        if (pressed)
        {
            // 按下加深：关闭钮用深红，其余按钮比悬停浅灰再深一档
            bg = isClose ? RGB(200, 64, 49) : RGB(206, 210, 216);
        }
        else if (hovered)
        {
            // 悬停：关闭钮用系统同款红底，其余按钮浅灰
            bg = isClose ? RGB(196, 43, 28) : RGB(226, 229, 233);
        }
        else
        {
            return;
        }
        HBRUSH brush = ::CreateSolidBrush(bg);
        ::FillRect(dc, &rect, brush);
        ::DeleteObject(brush);
    };

    drawButtonBackground(m_minButtonRect, m_windowButtonHover == 0, m_windowButtonPressed == 0, false);
    drawButtonBackground(m_maxButtonRect, m_windowButtonHover == 1, m_windowButtonPressed == 1, false);
    drawButtonBackground(m_closeButtonRect, m_windowButtonHover == 2, m_windowButtonPressed == 2, true);

    const COLORREF glyph = RGB(60, 66, 74);
    HPEN pen = ::CreatePen(PS_SOLID, Scale(1), glyph);
    HGDIOBJ oldPen = ::SelectObject(dc, pen);
    HGDIOBJ oldBrush = ::SelectObject(dc, ::GetStockObject(NULL_BRUSH));

    // 最小化
    {
        const int cx = (m_minButtonRect.left + m_minButtonRect.right) / 2;
        const int cy = (m_minButtonRect.top + m_minButtonRect.bottom) / 2;
        const int half = Scale(5);
        ::MoveToEx(dc, cx - half, cy, nullptr);
        ::LineTo(dc, cx + half + 1, cy);
    }

    // 最大化 / 还原
    {
        const int cx = (m_maxButtonRect.left + m_maxButtonRect.right) / 2;
        const int cy = (m_maxButtonRect.top + m_maxButtonRect.bottom) / 2;
        const int half = Scale(5);

        if (::IsZoomed(m_hWnd))
        {
            ::MoveToEx(dc, cx - half, cy - half + Scale(2), nullptr);
            ::LineTo(dc, cx + half, cy - half + Scale(2));
            ::LineTo(dc, cx + half, cy + half);
            ::LineTo(dc, cx - half + Scale(2), cy + half);
            ::MoveToEx(dc, cx - half + Scale(2), cy - half + Scale(4), nullptr);
            ::LineTo(dc, cx - half + Scale(2), cy - half + Scale(2));
        }
        else
        {
            ::Rectangle(dc, cx - half, cy - half, cx + half + 1, cy + half + 1);
        }
    }

    // 关闭：红底（悬停 / 按下）上 × 转白，平时仍是深灰
    {
        const bool closeActive = (m_windowButtonHover == 2 || m_windowButtonPressed == 2);
        HPEN closePen = ::CreatePen(PS_SOLID, Scale(1),
                                    closeActive ? RGB(255, 255, 255) : glyph);
        HGDIOBJ oldClosePen = ::SelectObject(dc, closePen);

        const int cx = (m_closeButtonRect.left + m_closeButtonRect.right) / 2;
        const int cy = (m_closeButtonRect.top + m_closeButtonRect.bottom) / 2;
        const int half = Scale(5);
        ::MoveToEx(dc, cx - half, cy - half, nullptr);
        ::LineTo(dc, cx + half + 1, cy + half + 1);
        ::MoveToEx(dc, cx - half, cy + half, nullptr);
        ::LineTo(dc, cx + half + 1, cy - half - 1);

        ::SelectObject(dc, oldClosePen);
        ::DeleteObject(closePen);
    }

    ::SelectObject(dc, oldBrush);
    ::SelectObject(dc, oldPen);
    ::DeleteObject(pen);
}

void MainWindow::DrawTabBar(HDC dc, const RECT& clientRect)
{
    const int tabHeight = TabBarHeight();
    if (tabHeight <= 0)
    {
        return;
    }

    LayoutWindowButtons(clientRect);

    RECT strip = { 0, 0, clientRect.right, tabHeight };
    HBRUSH stripBrush = ::CreateSolidBrush(RGB(240, 242, 245));
    ::FillRect(dc, &strip, stripBrush);
    ::DeleteObject(stripBrush);

    m_tabRects.assign(m_tabs.size(), RECT{});
    m_tabCloseRects.assign(m_tabs.size(), RECT{});
    ::SetRectEmpty(&m_tabLeftRect);
    ::SetRectEmpty(&m_tabRightRect);
    ::SetRectEmpty(&m_tabPlusRect);

    HGDIOBJ oldFont = ::SelectObject(dc, m_hUiFont != nullptr ? m_hUiFont
                                                             : ::GetStockObject(DEFAULT_GUI_FONT));
    ::SetBkMode(dc, TRANSPARENT);

    // 单标签模式（或还没建标签）：标题栏只显示窗口标题
    if (m_tabs.empty() || !core::Settings::Instance().TabsEnabled())
    {
        std::wstring title = m_lastTitle.empty()
                           ? std::wstring(kWindowTitleBase)
                           : m_lastTitle;
        RECT titleRect = { Scale(12), 0,
                           clientRect.right - Scale(46) * 3 - Scale(8), tabHeight };
        ::SetTextColor(dc, RGB(48, 54, 62));
        ::DrawTextW(dc, title.c_str(), -1, &titleRect,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        DrawWindowButtons(dc);

        // 标签/导航条之间的 1px 分隔线（没有标签时整条画）
        HBRUSH lineBrush = ::CreateSolidBrush(RGB(227, 227, 227));
        RECT lineRect = { 0, tabHeight - 1, clientRect.right, tabHeight };
        ::FillRect(dc, &lineRect, lineBrush);
        ::DeleteObject(lineBrush);

        ::SelectObject(dc, oldFont);
        return;
    }

    const int top = tabHeight - Scale(30);
    const int bottom = tabHeight;
    const int gap = Scale(2);
    const int plusWidth = Scale(30);
    const int arrowWidth = Scale(22);
    const int margin = Scale(8);

    // 自然宽度
    std::vector<int> widths(m_tabs.size(), Scale(110));
    int contentWidth = 0;
    for (size_t i = 0; i < m_tabs.size(); ++i)
    {
        const std::wstring& title = m_tabs[i].title.empty() ? m_tabs[i].path
                                                            : m_tabs[i].title;
        SIZE textSize = {};
        ::GetTextExtentPoint32W(dc, title.c_str(), static_cast<int>(title.size()), &textSize);

        int width = textSize.cx + Scale(52);
        if (width < Scale(110)) { width = Scale(110); }
        if (width > Scale(220)) { width = Scale(220); }
        widths[i] = width;
        contentWidth += width + (i + 1 < m_tabs.size() ? gap : 0);
    }

    int baseLeft = margin;
    int baseRight = clientRect.right - Scale(46) * 3 - margin;
    int plusLeft = baseRight - plusWidth;

    // 先按"不显示箭头"算视口；放不下才启用左右箭头
    int viewportLeft = baseLeft;
    int viewportRight = plusLeft - gap;
    int available = viewportRight - viewportLeft;
    bool overflow = contentWidth > available;

    if (overflow)
    {
        viewportLeft += arrowWidth + gap;
        viewportRight -= arrowWidth + gap;
        available = viewportRight - viewportLeft;

        // 先压缩到最小 64px；压完还放不下就靠滚动
        if (contentWidth > available && contentWidth > 0)
        {
            int compressed = 0;
            for (size_t i = 0; i < widths.size(); ++i)
            {
                int scaled = static_cast<int>(static_cast<long long>(widths[i]) * available / contentWidth);
                if (scaled < Scale(64)) { scaled = Scale(64); }
                widths[i] = scaled;
                compressed += scaled + (i + 1 < m_tabs.size() ? gap : 0);
            }
            contentWidth = compressed;
        }

        const int maxOffset = (contentWidth > available) ? (contentWidth - available) : 0;
        if (maxOffset == 0)
        {
            // 压缩后已经放得下：不需要箭头，视口还给整条
            overflow = false;
            viewportLeft = baseLeft;
            viewportRight = plusLeft - gap;
            available = viewportRight - viewportLeft;
        }

        if (m_tabScrollOffset < 0) { m_tabScrollOffset = 0; }
        if (m_tabScrollOffset > maxOffset) { m_tabScrollOffset = maxOffset; }
    }
    else
    {
        m_tabScrollOffset = 0;
    }

    // 鼠标命中区限制在视口内
    const int savedDc = ::SaveDC(dc);
    ::IntersectClipRect(dc, viewportLeft, 0, viewportRight, tabHeight);

    int x = viewportLeft - m_tabScrollOffset;
    for (size_t i = 0; i < m_tabs.size(); ++i)
    {
        const int width = widths[i];
        if (x + width < viewportLeft)
        {
            x += width + gap;
            continue;
        }
        if (x >= viewportRight)
        {
            break;
        }

        RECT tabRect = { x, top, x + width, bottom };
        const bool active = (i == m_activeTab);
        // 普通鼠标悬停、以及拖文件悬停在标签上，复用同一档加深底色
        const bool hovered = (static_cast<int>(i) == m_tabHover) ||
                             (static_cast<int>(i) == m_dropHoverTab);

        // 非活动标签悬停时加深一档；活动标签保持白底
        COLORREF fill = active ? RGB(248, 248, 248)
                               : (hovered ? RGB(224, 228, 233) : RGB(244, 245, 247));
        HBRUSH tabBrush = ::CreateSolidBrush(fill);
        ::FillRect(dc, &tabRect, tabBrush);
        ::DeleteObject(tabBrush);

        // 关闭按钮是正方形，× 只放大、不加粗
        const int closeSize = Scale(24);
        const int closeRight = tabRect.right - Scale(4);
        RECT closeRect = {
            closeRight - closeSize,
            (tabRect.top + tabRect.bottom - closeSize) / 2,
            closeRight,
            (tabRect.top + tabRect.bottom - closeSize) / 2 + closeSize
        };

        RECT textRect = { tabRect.left + Scale(8), tabRect.top,
                          closeRect.left - Scale(6), tabRect.bottom };
        ::SetTextColor(dc, active ? RGB(32, 32, 32)
                                  : (hovered ? RGB(60, 68, 76) : RGB(96, 103, 111)));
        const std::wstring& title = m_tabs[i].title.empty() ? m_tabs[i].path
                                                            : m_tabs[i].title;
        ::DrawTextW(dc, title.c_str(), -1, &textRect,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        // 活动标签的 × 用浅灰；非活动标签正常灰；悬停时统一再深一档
        COLORREF closeColor;
        if (hovered)
        {
            closeColor = active ? RGB(110, 116, 123) : RGB(64, 72, 80);
        }
        else
        {
            closeColor = active ? RGB(165, 170, 176) : RGB(126, 132, 139);
        }

        // 鼠标落在 × 上：灰色圆角矩形悬停底；按下时再加深一档
        const bool closePressed = (static_cast<int>(i) == m_closeTabPressed);
        if ((hovered && m_tabHoverClose) || closePressed)
        {
            const COLORREF hoverFill = closePressed
                ? (active ? RGB(214, 218, 223) : RGB(188, 194, 201))
                : (active ? RGB(232, 235, 239) : RGB(208, 213, 219));
            HBRUSH closeHoverBrush = ::CreateSolidBrush(hoverFill);
            HPEN closeHoverPen = ::CreatePen(PS_SOLID, 1, hoverFill);
            HGDIOBJ oldBrush = ::SelectObject(dc, closeHoverBrush);
            HGDIOBJ oldPen = ::SelectObject(dc, closeHoverPen);

            const int radius = Scale(5);
            ::RoundRect(dc, closeRect.left, closeRect.top, closeRect.right,
                        closeRect.bottom, radius * 2, radius * 2);

            ::SelectObject(dc, oldBrush);
            ::SelectObject(dc, oldPen);
            ::DeleteObject(closeHoverBrush);
            ::DeleteObject(closeHoverPen);
        }

        // 直接画两条对角线：9px 见方，2px 线宽
        const int cross = Scale(9);
        const int centerX = (closeRect.left + closeRect.right) / 2;
        const int centerY = (closeRect.top + closeRect.bottom) / 2;
        const int half = cross / 2;

        HPEN closePen = ::CreatePen(PS_SOLID, Scale(1), closeColor);
        HGDIOBJ oldPen = ::SelectObject(dc, closePen);

        // 四条臂都从中心画到角上：左右两边的端点类型一致，避免"左边短、右边长"
        ::MoveToEx(dc, centerX, centerY, nullptr);
        ::LineTo(dc, centerX - half, centerY - half);
        ::MoveToEx(dc, centerX, centerY, nullptr);
        ::LineTo(dc, centerX + half, centerY - half);
        ::MoveToEx(dc, centerX, centerY, nullptr);
        ::LineTo(dc, centerX - half, centerY + half);
        ::MoveToEx(dc, centerX, centerY, nullptr);
        ::LineTo(dc, centerX + half, centerY + half);

        ::SelectObject(dc, oldPen);
        ::DeleteObject(closePen);

        // 当前选中的标签：除底部外，左/上/右各画 1px 边框
        if (active)
        {
            HPEN borderPen = ::CreatePen(PS_SOLID, 1, RGB(227, 227, 227));
            HGDIOBJ oldBorderPen = ::SelectObject(dc, borderPen);

            // 上边
            ::MoveToEx(dc, tabRect.left, tabRect.top, nullptr);
            ::LineTo(dc, tabRect.right, tabRect.top);

            // 左边
            ::MoveToEx(dc, tabRect.left, tabRect.top, nullptr);
            ::LineTo(dc, tabRect.left, tabRect.bottom);

            // 右边
            ::MoveToEx(dc, tabRect.right - 1, tabRect.top, nullptr);
            ::LineTo(dc, tabRect.right - 1, tabRect.bottom);

            ::SelectObject(dc, oldBorderPen);
            ::DeleteObject(borderPen);
        }

        // 命中区裁到视口内，滚出去的部分点不到
        RECT hit = tabRect;
        hit.left = (hit.left < viewportLeft) ? viewportLeft : hit.left;
        hit.right = (hit.right > viewportRight) ? viewportRight : hit.right;
        RECT closeHit = closeRect;
        closeHit.left = (closeHit.left < viewportLeft) ? viewportLeft : closeHit.left;
        closeHit.right = (closeHit.right > viewportRight) ? viewportRight : closeHit.right;

        m_tabRects[i] = hit;
        m_tabCloseRects[i] = closeHit;

        x += width + gap;
    }

    ::RestoreDC(dc, savedDc);

    // 溢出时「+」固定在最右，右箭头在「+」左边；不溢出时才跟在最后标签后
    if (overflow)
    {
        m_tabPlusRect = { plusLeft, top, plusLeft + plusWidth, bottom };
    }
    else
    {
        m_tabPlusRect = { x, top, x + plusWidth, bottom };
        if (m_tabPlusRect.left >= viewportRight)
        {
            ::SetRectEmpty(&m_tabPlusRect);
        }
    }

    if (!::IsRectEmpty(&m_tabPlusRect))
    {
        ::SetTextColor(dc, RGB(80, 88, 96));
        ::DrawTextW(dc, L"+", -1, &m_tabPlusRect,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    // 左右箭头（只在溢出时出现）
    if (overflow)
    {
        m_tabLeftRect = { baseLeft, top, baseLeft + arrowWidth, bottom };
        m_tabRightRect = { plusLeft - gap - arrowWidth, top, plusLeft - gap, bottom };

        const int maxOffset = (contentWidth > available) ? (contentWidth - available) : 0;

        HBRUSH arrowBrush = ::CreateSolidBrush(RGB(246, 247, 249));
        ::FillRect(dc, &m_tabLeftRect, arrowBrush);
        ::FillRect(dc, &m_tabRightRect, arrowBrush);
        ::DeleteObject(arrowBrush);

        HGDIOBJ oldArrowFont = ::SelectObject(dc, m_tabCloseFont != nullptr
                                                       ? m_tabCloseFont
                                                       : m_hUiFont);

        ::SetTextColor(dc, (m_tabScrollOffset > 0) ? RGB(60, 68, 76) : RGB(190, 195, 200));
        ::DrawTextW(dc, L"‹", -1, &m_tabLeftRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

        ::SetTextColor(dc, (m_tabScrollOffset < maxOffset) ? RGB(60, 68, 76) : RGB(190, 195, 200));
        ::DrawTextW(dc, L"›", -1, &m_tabRightRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

        ::SelectObject(dc, oldArrowFont);
    }

    DrawWindowButtons(dc);

    // 标签和导航条之间的 1px 分隔线；当前选中的标签下方断开
    HBRUSH lineBrush = ::CreateSolidBrush(RGB(227, 227, 227));
    const int lineY = tabHeight - 1;
    const bool hasActiveRect = (m_activeTab < m_tabRects.size() &&
                                !::IsRectEmpty(&m_tabRects[m_activeTab]));

    if (hasActiveRect)
    {
        const RECT& activeRect = m_tabRects[m_activeTab];

        RECT leftLine = { 0, lineY, activeRect.left, lineY + 1 };
        if (leftLine.right > leftLine.left)
        {
            ::FillRect(dc, &leftLine, lineBrush);
        }

        RECT rightLine = { activeRect.right, lineY, clientRect.right, lineY + 1 };
        if (rightLine.right > rightLine.left)
        {
            ::FillRect(dc, &rightLine, lineBrush);
        }
    }
    else
    {
        RECT lineRect = { 0, lineY, clientRect.right, lineY + 1 };
        ::FillRect(dc, &lineRect, lineBrush);
    }

    ::DeleteObject(lineBrush);
    ::SelectObject(dc, oldFont);
}

int MainWindow::HitTestTab(POINT pt, bool& closeButton) const
{
    closeButton = false;

    for (size_t i = 0; i < m_tabRects.size(); ++i)
    {
        if (::PtInRect(&m_tabCloseRects[i], pt))
        {
            closeButton = true;
            return static_cast<int>(i);
        }
        if (::PtInRect(&m_tabRects[i], pt))
        {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void MainWindow::UpdateTabHover(POINT pt)
{
    int hover = -1;
    bool hoverClose = false;

    if (pt.y < TabBarHeight())
    {
        bool closeButton = false;
        const int index = HitTestTab(pt, closeButton);
        if (index >= 0)
        {
            hover = index;
            hoverClose = closeButton;
        }
    }

    if (hover != m_tabHover || hoverClose != m_tabHoverClose)
    {
        const int oldHover = m_tabHover;
        m_tabHover = hover;
        m_tabHoverClose = hoverClose;

        // 只重画旧/新标签，不要连带整条标题栏和三个窗口按钮
        RECT dirty = {};
        bool hasDirty = false;

        auto addTabRect = [&](int index)
        {
            if (index >= 0 && index < static_cast<int>(m_tabRects.size()) &&
                !::IsRectEmpty(&m_tabRects[index]))
            {
                if (!hasDirty)
                {
                    dirty = m_tabRects[index];
                    hasDirty = true;
                }
                else
                {
                    RECT merged = {};
                    ::UnionRect(&merged, &dirty, &m_tabRects[index]);
                    dirty = merged;
                }
            }
        };

        addTabRect(oldHover);
        addTabRect(hover);

        if (hasDirty)
        {
            ::InvalidateRect(m_hWnd, &dirty, FALSE);
        }
    }

    if (!m_tabTracking && pt.y < TabBarHeight())
    {
        TRACKMOUSEEVENT track = {};
        track.cbSize = sizeof(track);
        track.dwFlags = TME_LEAVE;
        track.hwndTrack = m_hWnd;
        ::TrackMouseEvent(&track);
        m_tabTracking = true;
    }
}

void MainWindow::ScrollTabs(int delta)
{
    if (m_tabs.empty() || TabBarHeight() <= 0)
    {
        return;
    }

    m_tabScrollOffset += delta;
    if (m_tabScrollOffset < 0)
    {
        m_tabScrollOffset = 0;
    }

    RECT strip = {};
    ::GetClientRect(m_hWnd, &strip);
    strip.bottom = TabBarHeight();
    ::InvalidateRect(m_hWnd, &strip, FALSE);
}

void MainWindow::UpdateTabDrag(POINT pt)
{
    if (m_tabDragIndex < 0)
    {
        return;
    }

    if (!m_tabDragging && ::abs(pt.x - m_tabDragStartX) > Scale(4))
    {
        m_tabDragging = true;
    }
    if (!m_tabDragging)
    {
        return;
    }

    int target = m_tabDragIndex;
    int bestDistance = INT_MAX;

    for (size_t i = 0; i < m_tabRects.size(); ++i)
    {
        const RECT& rect = m_tabRects[i];
        if (::IsRectEmpty(&rect))
        {
            continue;
        }

        const int center = (rect.left + rect.right) / 2;
        const int distance = ::abs(center - pt.x);
        if (distance < bestDistance)
        {
            bestDistance = distance;
            target = static_cast<int>(i);
        }
    }

    if (target == m_tabDragIndex)
    {
        return;
    }

    TabState moved = std::move(m_tabs[m_tabDragIndex]);
    m_tabs.erase(m_tabs.begin() + m_tabDragIndex);
    m_tabs.insert(m_tabs.begin() + target, std::move(moved));

    if (m_activeTab == static_cast<size_t>(m_tabDragIndex))
    {
        m_activeTab = static_cast<size_t>(target);
    }
    else if (m_tabDragIndex < static_cast<int>(m_activeTab) &&
             target >= static_cast<int>(m_activeTab))
    {
        --m_activeTab;
    }
    else if (m_tabDragIndex > static_cast<int>(m_activeTab) &&
             target <= static_cast<int>(m_activeTab))
    {
        ++m_activeTab;
    }

    m_tabDragIndex = target;
    m_tabDragStartX = pt.x;

    RECT strip = {};
    ::GetClientRect(m_hWnd, &strip);
    strip.bottom = TabBarHeight();
    ::InvalidateRect(m_hWnd, &strip, FALSE);
}

// ----------------------------------------------------------------------------
// 记下"这个目录是从哪儿点进来的、叫什么名字"
// 只由列表里的双击调用。地址栏、后退、前进、左栏都不记，
// 这样"从主文件夹点进文档"和"从 C:\Users\user 点进 Documents"互不干扰。
// ----------------------------------------------------------------------------
void MainWindow::RecordNavigationOrigin(const std::wstring& path,
                                        const std::wstring& displayName,
                                        const std::wstring& parentPath)
{
    if (path.empty())
    {
        return;
    }

    // 表别无限长大：超过 300 条就清空重记（都是导航缓存，丢了也不影响功能）
    if (m_navOrigins.size() > 300)
    {
        m_navOrigins.clear();
    }

    // key 用统一小写，避免同一个目录因大小写不同记成两条
    std::wstring key = path;
    for (wchar_t& ch : key)
    {
        ch = static_cast<wchar_t>(::towlower(ch));
    }

    NavigationOrigin origin;
    origin.displayName = displayName;

    // 没有明确指定"上一级"时（从列表里双击进来的那种），
    // 就用进来之前待着的那个目录。
    origin.parentPath = parentPath.empty() ? m_history.Current() : parentPath;

    m_navOrigins[key] = origin;
}

// ----------------------------------------------------------------------------
// 当前目录给人看的名字
//   有来源记录（从列表里双击进来的）→ 用记录的名字，」文档」就显示「文档」
//   没有记录（地址栏输入、左栏点击、后退到更早的目录…）→ 按路径推导
// ----------------------------------------------------------------------------
std::wstring MainWindow::DisplayNameFor(const std::wstring& path)
{
    std::wstring key = path;
    for (wchar_t& ch : key)
    {
        ch = static_cast<wchar_t>(::towlower(ch));
    }

    auto it = m_navOrigins.find(key);
    if (it != m_navOrigins.end() && !it->second.displayName.empty())
    {
        return it->second.displayName;
    }

    return DisplayNameForPath(path);
}

void MainWindow::GoBack()
{
    if (!m_history.CanGoBack())
    {
        return;
    }
    StartEnumeration(m_history.GoBack());
}

void MainWindow::GoForward()
{
    if (!m_history.CanGoForward())
    {
        return;
    }
    StartEnumeration(m_history.GoForward());
}

void MainWindow::GoUp()
{
    std::wstring current = m_history.Current();
    if (current.empty())
    {
        return;
    }

    // 先看"这个目录是从哪儿进来的"：
    //   从「主文件夹」双击进「文档」，向上就回「主文件夹」，
    //   而不是它的真实父目录 C:\Users\user（系统资源管理器就是这么走的）。
    {
        std::wstring key = current;
        for (wchar_t& ch : key)
        {
            ch = static_cast<wchar_t>(::towlower(ch));
        }

        auto it = m_navOrigins.find(key);
        if (it != m_navOrigins.end() && !it->second.parentPath.empty())
        {
            Logger::Info(L"向上（按来源）：" + current + L" → " + it->second.parentPath);
            NavigateToPath(it->second.parentPath);
            return;
        }
    }

    // 没有来源记录时，上一级交给 Shell 命名空间自己算（和资源管理器那个「向上」按钮同一套逻辑）：
    //   下载 → user（用户主文件夹）→ 用户 → 本地磁盘 (C:) → 此电脑
    //   此电脑 → 顶层「桌面」（里面含此电脑、主文件夹、音乐、图片等）→ 再向上就没有了
    // 这里不能用 NavigationHistory::ParentPath 那种字符串截断：
    // 它对 "C:\" 只会原地返回，永远走不到「此电脑」和「桌面」这两层。
    std::wstring parent = shell::GetParentPath(current);
    if (parent.empty())
    {
        Logger::Info(L"向上：已经在命名空间顶层，路径=" + current);
        return;   // 已经在顶层（例如顶层「桌面」），什么都不做
    }

    Logger::Info(L"向上：" + current + L" → " + parent);
    NavigateToPath(parent);
}

// ============================================================================
// 枚举
// ============================================================================

// 按路径类型把地址栏切成对应写法：
//   1) 虚拟命名空间（「此电脑」这种，路径是 ::{GUID}）：整条显示系统给的名字；
//   2) 在系统文件夹（桌面 / 下载 / 文档 / 图片 / 音乐 / 视频）之下的目录：
//      折叠成「下载 > 2025 > …」，第一段点着能回那个系统文件夹；
//   3) 其它普通目录：完整的 C: > Users > … > 当前目录，每段都能点。
void MainWindow::ApplyAddressBar(const std::wstring& path)
{
    std::wstring displayPath = DisplayNameFor(path);

    const bool isShellNamespace = (path.compare(0, 2, L"::") == 0 ||
                                   path.compare(0, 6, L"shell:") == 0);

    if (isShellNamespace)
    {
        m_addressBar.SetPathWithLabel(path, displayPath, true);
    }
    else
    {
        std::wstring prefixPath;
        std::wstring prefixLabel;

        if (shell::KnownFolderAncestor(path, prefixPath, prefixLabel))
        {
            m_addressBar.SetPathWithPrefix(path, prefixPath, prefixLabel);
        }
        else
        {
            m_addressBar.SetPathWithLabel(path, displayPath, false);
        }
    }
}

void MainWindow::StartEnumeration(const std::wstring& path, bool pushHistory)
{
    m_enumToken.Cancel();
    // 先撤掉上一轮的慢加载定时器：缓存复用分支不起线程，不能让残留定时器到点误弹。
    ::KillTimer(m_hWnd, kLoadingHintTimerId);

    // A1：切目录不再死等上一轮枚举线程。旧线程若还在跑（典型：掉线盘卡在系统
    // API 十几秒，中途掐不断），移入后台收尾列表自然跑完；新枚举马上起，界面不被
    // 堵住。迟到结果靠世代号作废，盖不到新目录。析构 / 关窗时统一 join 兜底。
    if (m_enumThread.joinable())
    {
        m_bgEnumThreads.emplace_back(std::move(m_enumThread));
    }

    // 作废旧一批后台容量任务：旧任务查到的结果回来时批次号对不上，直接丢弃，
    // 不会贴到已经切换后的新目录上。
    ++m_driveBatch;

    // 本次枚举的世代号：后台线程结果回传时带上这个号，落地时和当前号比对，
    // 旧目录迟到的结果（号已过期）直接丢弃，不再覆盖新目录。
    const unsigned long long enumBatch = ++m_enumBatch;

    // 不再等待后台文件作业收尾：复制 / 移动 / 删除在各自线程跑，
    // 导航、开标签、切标签都不该被它堵住。作业完成会自己发
    // WM_APP_OPERATION_DONE 刷新当前目录；写盘途中枚举可能看到中间态，
    // 半成品的过滤 / 冻结口径后续阶段再处理。
    m_enumToken.Reset();
    m_snapshotAligning = false;
    m_binHintShowing   = false;   // 新一轮枚举开始：清掉上一轮的拦截提示横条
    m_loadingHintShowing = false; // 新一轮枚举开始：清掉上一轮的慢加载提示横条

    // 回收站这次要在重新枚举：置「读取中」标志，状态栏据此显示「正在读取…」。
    // 打开回收站、按 F5、外部改动触发的自动刷新，走的都是这里，用户要求这些
    // 场景都要有提示，不能只在换目录时才显示。普通路径不看这个标志。
    m_enumInFlight = true;

    // 清槽前先抓一份旧结果：回收站增量刷新时拿它做命中沿用的只读快照，
    // 必须在下面清 m_result 之前拷出 shared_ptr，否则同目录刷新槽位已空。
    std::shared_ptr<shell::EnumerateResult> oldResult;
    bool                                     oldReady = false;

    {
        std::lock_guard<std::mutex> lock(m_resultMutex);
        m_enumPath    = path;
        // 目标是不是回收站，供状态栏判断「读取中提示」用。这里按目标路径判，
        // 不按历史栈：首次打开回收站时历史还没压栈，按历史会判错。
        m_enumPathIsRecycleBin = ::_wcsicmp(path.c_str(), kRecycleBinPath) == 0;
        oldResult     = m_result;
        oldReady      = m_resultReady;

        // 主动跳转在成功前不动旧结果槽：先把上一次成功的结果备份起来，万一
        // 枚举失败就回填，状态栏 / 导航状态跟着保留的旧窗口退回旧目录。
        // 刷新 / 切标签 / 后退前进维持原来的口径，先清空槽等待新结果。
        if (pushHistory)
        {
            m_pendingOldResult = m_result;
            m_pendingOldReady  = m_resultReady;
        }
        else
        {
            m_result      = nullptr;
            m_resultReady = false;
        }
    }

    // 仅回收站构造旧条目快照映射（键为小写 fullPath）：枚举命中已存在的条目就
    // 整项沿用旧属性，跳过大小 / 删除时间等重复 COM 查询。普通目录不传，走原逻辑。
    std::shared_ptr<const shell::RecycledEntryMap> oldEntries;
    const bool isRecycleBinTarget = ::_wcsicmp(path.c_str(), kRecycleBinPath) == 0;
    if (isRecycleBinTarget && oldReady && oldResult != nullptr)
    {
        auto map = std::make_shared<shell::RecycledEntryMap>();
        for (const auto& entry : oldResult->entries)
        {
            // 分组标题行 / 占位格不是真条目，不进映射
            if (entry.isGroupHeader || entry.isSpacer || entry.fullPath.empty())
            {
                continue;
            }
            std::wstring key = entry.fullPath;
            for (auto& ch : key) ch = static_cast<wchar_t>(::towlower(ch));
            map->emplace(std::move(key), entry);
        }
        oldEntries = std::move(map);
    }

    // 本次枚举的落地口径：主动跳转成功后才入历史栈；非编辑来源（刷新 / 切标签 /
    // 后退前进）不可能来自地址栏编辑框，失败也不需要染红编辑框。
    m_pendingPushHistory = pushHistory;
    if (!pushHistory)
    {
        m_navFromEdit = false;
    }

    // 换目录就先切壳：列表清空占位、地址栏 / 标题 / 状态栏先显示新目录的「正在读取」，
    // 后台枚举回来再填内容。这样大目录点开立刻有反应，不会卡在旧窗口上等几秒。
    // 同一个目录刷新（F5、粘贴完成、增删之后）保留现有内容，等新结果到了做局部更新，
    // 否则列表会先空一下再填满，看着就是整表刷新。
    std::wstring shownPath = m_fileListView.CurrentPath();
    bool         isSameDir = !shownPath.empty() && _wcsicmp(shownPath.c_str(), path.c_str()) == 0;

    if (!isSameDir)
    {
        m_fileListView.SetResult(nullptr);
    }

    if (!isSameDir)
    {
        ApplyAddressBar(path);
    }

    // 切标签时如果这个目录有缓存，直接复用，不再起枚举线程。
    const bool cachedMatch = m_pendingCachedResult != nullptr &&
        _wcsicmp(m_pendingCachedResult->path.c_str(), path.c_str()) == 0;

    if (cachedMatch && !isRecycleBinTarget)
    {
        // 普通目录：新鲜快照直接复用，不起枚举线程（原口径）。
        {
            std::lock_guard<std::mutex> lock(m_resultMutex);
            m_result      = m_pendingCachedResult;
            m_resultReady = true;
            m_elapsedMs   = 0.0;
            m_enumPath    = path;
        }
        m_pendingCachedResult.reset();
        ::PostMessageW(m_hWnd, WM_APP_ENUM_DONE, static_cast<WPARAM>(m_enumBatch.load()), 0);
        return;
    }

    if (cachedMatch)
    {
        // 回收站稳妥版：旧快照先贴上兜底（切回不白屏），置「对齐中」标志；后台仍起
        // 枚举线程拉最新，回来走 MergeResult 局部校正，不靠手动 F5。
        {
            std::lock_guard<std::mutex> lock(m_resultMutex);
            m_result      = m_pendingCachedResult;
            m_resultReady = true;
            m_elapsedMs   = 0.0;
            m_enumPath    = path;
        }
        m_fileListView.SetResult(m_pendingCachedResult);
        m_snapshotAligning = true;
    }
    m_pendingCachedResult.reset();

    // 标题只在"真的换了目录"时改一次，而且这一次先不带项数：
    //   换目录 → 「文件管理器 - C:\」，等结果回来再补成「（14 项）」
    //   同目录刷新（F5 / 自动感知变化 / 粘贴完成 / 新建之后重扫）→ 标题一个字都不动
    if (!isSameDir)
    {
        std::wstring displayPath = DisplayNameFor(path);
        m_lastTitle = std::wstring(kWindowTitleBase) + L" - " + displayPath;
        ::SetWindowTextW(m_hWnd, m_lastTitle.c_str());
    }

    // 状态栏：换目录时切成「正在读取…」；同一目录刷新期间普通路径保持原来的
    // 「14 个项目」不动。回收站例外——打开、F5、外部改动触发重扫都要让用户看到
    // 「正在读取…」，所以回收站无论是不是同目录都刷一次状态栏。
    if (!isSameDir || m_enumPathIsRecycleBin)
    {
        UpdateStatusBar();
        // 回收站读取中提示横条随状态出现：作废横条区域重绘（UpdateStatusBar 只写状态栏文字，不重绘横条）。
        RefreshStatusStrip();
    }

    UpdateNavigationState();

    // 挂 1 秒单次慢加载提示定时器：到点枚举还没落地就弹通用加载横条。缓存复用分支
    // 不起线程，走不到这里；结果落地（含失败 / 空结果）时在 OnEnumerationDone 撤掉。
    ::KillTimer(m_hWnd, kLoadingHintTimerId);
    ::SetTimer(m_hWnd, kLoadingHintTimerId, kLoadingHintDelayMs, nullptr);

    HWND hwnd = m_hWnd;

    m_enumThread = std::thread([this, path, hwnd, enumBatch, oldEntries]()
    {
        auto startTime = std::chrono::steady_clock::now();

        auto enumResult = shell::EnumerateFolder(path, &m_enumToken, oldEntries.get());

        const auto enumEndTime = std::chrono::steady_clock::now();
        const long long enumMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            enumEndTime - startTime).count();

        // 先把枚举结果发回去显示：用户要的是"点开就有内容"，角标慢不能拖住列表。
        // 这里必须复制一份交给 UI：UI 会按当前排序就地 std::sort 这份 entries，
        // 而本线程接着还要往自己的 enumResult 里写 overlayIndex，共用会打架。
        {
            std::lock_guard<std::mutex> lock(m_resultMutex);
            m_result      = std::make_shared<shell::EnumerateResult>(enumResult);
            m_elapsedMs   = static_cast<double>(enumMs);
            m_resultReady = true;
        }

        if (hwnd != nullptr)
        {
            // wParam 带本次枚举世代号：落地时对不上当前号就丢弃过期结果
            ::PostMessageW(hwnd, WM_APP_ENUM_DONE, static_cast<WPARAM>(enumBatch), 0);
        }

        // ------------------------------------------------------------
        // 列表已经在屏幕上了，这里再补同步状态角标（慢的部分）。
        // 用户切走目录时 StartEnumeration 会 Cancel 令牌并 join 本线程，
        // Annotate 内部逐条目检查取消，所以最多几十毫秒就能收手。
        // ------------------------------------------------------------
        HRESULT overlayInit = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        const auto overlayStart = std::chrono::steady_clock::now();
        shell::OverlayManager::Instance().Annotate(enumResult.entries, &m_enumToken);
        if (overlayInit == S_OK || overlayInit == S_FALSE)
        {
            ::CoUninitialize();
        }

        Logger::Info(L"[角标后台] " + std::to_wstring(enumResult.entries.size()) + L" 项判定" +
                     (m_enumToken.IsCancelled() ? L"被取消" : L"完成") + L"，用时 " +
                     std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - overlayStart).count()) +
                     L" ms（已先交给界面，不挡列表显示）");

        // 把判定结果按完整路径打包，交给 UI 线程按路径套到列表项上
        auto updates = std::make_shared<std::vector<std::pair<std::wstring, int>>>();
        updates->reserve(enumResult.entries.size());
        for (const auto& entry : enumResult.entries)
        {
            if (!entry.fullPath.empty())
            {
                updates->emplace_back(entry.fullPath, entry.overlayIndex);
            }
        }

        {
            std::lock_guard<std::mutex> lock(m_resultMutex);
            m_overlayUpdates = std::move(updates);
            m_overlayPath    = path;
        }

        if (hwnd != nullptr)
        {
            ::PostMessageW(hwnd, WM_APP_OVERLAY_DONE, 0, 0);
        }
    });
}

// ============================================================================
// 刷新当前目录
// ============================================================================

void MainWindow::RefreshCurrentFolder()
{
    std::wstring current = m_history.Current();
    if (current.empty())
    {
        return;
    }

    // 重枚举前清掉当前目录的缩略图负缓存：早先偶发失败被永久拉黑的文件，
    // 刷新时给一次重新提取的机会。成品缩略图与图标缓存保持不动。
    m_iconCache.ClearThumbnailNegativeUnderPath(current);
    // 同时清空关联 ProgId 内存表：重枚举重读当前默认程序关联，换过打开方式的图标能按新关联重取。
    m_iconCache.ClearAssociationCache();

    StartEnumeration(current);
}

// ============================================================================
// 文件操作（阶段 4）
// ============================================================================

void MainWindow::DoCopy()
{
    // 回收站加载中：拦 Ctrl+C 快捷键（右键菜单此时已被 ShowContextMenu 整体挡住，进不到这里）。
    if (BinBusy())
    {
        m_binHintShowing = true;
        RefreshStatusStrip();
        return;
    }

    std::vector<std::wstring> selected = m_fileListView.GetSelectedPaths();

    // 控制面板、"此电脑"里的控制项这类虚拟对象（没有真实文件系统路径）
    // 不能复制：复制它们没有意义（粘不出东西），资源管理器里也是禁用的。
    selected.erase(std::remove_if(selected.begin(), selected.end(),
                                  [](const std::wstring& path)
                                  {
                                      return !shell::IsFileSystemPath(path);
                                  }),
                   selected.end());

    if (selected.empty())
    {
        return;
    }

    m_clipboardPaths = selected;
    m_clipboardIsCut = false;

    // 复制：列表里的行保持正常显示（只有剪切才变淡）
    m_fileListView.SetCutPaths({});

    // 写进系统剪贴板：这样在资源管理器、桌面里也能直接粘贴。
    // 回收站项的磁盘路径是 $R 内部编号名，按路径写出去落地会错名；
    // 改走 PIDL 数据对象（带 ID 列表），由 Shell 按原名落地。
    bool written;
    if (IsRecycleBinPath())
    {
        const auto pidls = m_fileListView.GetSelectedPidlBytes();
        written = shellclip::WriteFilesByPidl(pidls, false, m_hWnd);
    }
    else
    {
        written = shellclip::WriteFiles(selected, false, m_hWnd);
    }

    if (!written)
    {
        Logger::Warn(L"写入系统剪贴板失败（可能被别的程序占用）");
        return;
    }

    Logger::Info(L"已复制 " + std::to_wstring(selected.size()) + L" 项（已写入系统剪贴板）");
}

// ---------------------------------------------------------------------------
// 复制文件路径（右键菜单 + Ctrl+Shift+C）
//
// 和资源管理器一致：多条的话一行一条，整段文字进系统剪贴板，
// 粘到记事本、聊天窗口、命令行里都能直接用。
// ---------------------------------------------------------------------------
void MainWindow::DoCopyPath()
{
    const std::vector<std::wstring> selected = m_fileListView.GetSelectedPaths();
    if (selected.empty())
    {
        return;
    }

    std::wstring text;

    for (const auto& path : selected)
    {
        if (!text.empty())
        {
            text += L"\r\n";
        }
        text += path;
    }

    if (!shellclip::WriteText(text, m_hWnd))
    {
        Logger::Warn(L"复制文件路径失败（剪贴板可能被别的程序占用）");
        return;
    }

    Logger::Info(L"已复制 " + std::to_wstring(selected.size()) + L" 条文件路径到剪贴板");
}

void MainWindow::DoCut()
{
    // 回收站加载中：拦 Ctrl+X 快捷键（右键菜单此时已被 ShowContextMenu 整体挡住，进不到这里）。
    if (BinBusy())
    {
        m_binHintShowing = true;
        RefreshStatusStrip();
        return;
    }

    // 压缩包内部：暂不支持剪切
    //
    // 容器里的项是虚拟项，剪贴板里放 CF_HDROP（真实路径清单）对被剪的那一项
    // 无效，粘贴端只会失败。要支持得把剪贴板改成 IDList 通道，这一步还在做，
    // 所以这里先挡住快捷键，避免"剪了粘不动"的假成功。
    if (m_currentIsContainer)
    {
        Logger::Info(L"剪切：当前在压缩包内部，暂不支持");
        return;
    }

    std::vector<std::wstring> selected = m_fileListView.GetSelectedPaths();

    // 这里要踢掉两类项：
    //   1. 驱动器（D:\ 这种盘符根）—— 资源管理器里驱动器不允许剪切（搬不走整盘）；
    //   2. 控制面板等虚拟对象（没有真实文件系统路径）—— 既不能复制也不能剪切。
    // 压缩包文件本身不在此列：和系统一致，zip/rar 文件都能剪。
    const size_t beforeCount = selected.size();
    selected.erase(std::remove_if(selected.begin(), selected.end(),
                                  [](const std::wstring& path)
                                  {
                                      return !shell::IsFileSystemPath(path) ||
                                             shell::IsDriveRootPath(path);
                                  }),
                   selected.end());

    if (selected.size() != beforeCount)
    {
        Logger::Info(L"剪切：跳过 " + std::to_wstring(beforeCount - selected.size()) +
                     L" 项（驱动器 / 虚拟对象）");
    }

    if (selected.empty())
    {
        return;
    }

    m_clipboardPaths = selected;
    m_clipboardIsCut = true;

    // 剪切：被剪切的这些行显示成半透明灰（和资源管理器一致），
    // 提示用户"这些已经被拿走了，还没落地"
    m_fileListView.SetCutPaths(selected);

    // 剪切要多写一个"首选效果 = 移动"，接收方才知道粘完要删源。
    // 回收站同样走 PIDL 通道，避免落地成 $R 内部编号名。
    bool written;
    if (IsRecycleBinPath())
    {
        const auto pidls = m_fileListView.GetSelectedPidlBytes();
        written = shellclip::WriteFilesByPidl(pidls, true, m_hWnd);
    }
    else
    {
        written = shellclip::WriteFiles(selected, true, m_hWnd);
    }

    if (!written)
    {
        Logger::Warn(L"写入系统剪贴板失败（可能被别的程序占用）");
        return;
    }

    Logger::Info(L"已剪切 " + std::to_wstring(selected.size()) + L" 项（已写入系统剪贴板）");
}

void MainWindow::DoPaste()
{
    std::wstring targetDirectory = m_history.Current();
    if (targetDirectory.empty())
    {
        return;
    }

    // ------------------------------------------------------------------
    // 只读压缩包内部（rar / 7z / tar）：粘贴一定写不进去
    //
    // WinRAR 提供的这类处理器只读（实测四种"外部→内部"只有 zip 成功），
    // 按定好的做法：Ctrl+V 按了什么都不做，不弹窗、不写状态栏，
    // 只留一条日志方便排查。菜单里也不会出现「粘贴」（见 BuildBackgroundMenu）。
    // ------------------------------------------------------------------
    if (!shell::IsWritableTargetDirectory(targetDirectory))
    {
        Logger::Info(L"粘贴：目标是只读压缩包内部，忽略本次粘贴（" + targetDirectory + L"）");
        return;
    }

    // 每次都从系统剪贴板读，而不是用程序自己记的：
    // 这样从资源管理器、桌面复制过来的东西也能粘进来
    std::vector<std::wstring>       paths;
    std::vector<std::vector<unsigned char>> pidls;
    bool                            isCut = false;

    if (!shellclip::ReadFiles(paths, pidls, isCut, m_hWnd))
    {
        // 真实路径一条都没读到：可能是远程桌面（3389）里复制过来的那种"虚拟文件"
        // —— 文件还在远程电脑上，剪贴板里只有一份清单（名字/大小/属性）
        // 和一条内容流，本来就没有路径。
        //
        // 先把剪贴板里到底有什么记下来：用户测试反馈日志时，
        // 一眼就能分清是"剪贴板里根本没有文件清单"，还是"有清单但没处理成功"
        Logger::Info(std::wstring(L"粘贴：剪贴板里没有真实路径（CF_HDROP），虚拟文件清单") +
                     (shellclip::HasVirtualFiles() ? L"：有" : L"：没有"));

        if (DoPasteVirtualFiles(targetDirectory))
        {
            return;
        }

        Logger::Warn(L"剪贴板里没有可粘贴的文件");
        return;
    }

    // 带 PIDL（回收站等虚拟命名空间）：按 ID 列表走 Shell 复制/移动，落地用原名；
    // 只有路径：维持现有路径通道。
    const bool fromPidl = !pidls.empty();

    HWND owner = m_hWnd;

    auto job = std::make_shared<FileOperationJob>();
    job->kind                   = isCut ? FileOperationKind::Move : FileOperationKind::Copy;
    // PIDL 通道源没有文件系统路径，sourcePaths 留空：按现有口径不进撤销栈，
    // 不出一条撤不回来的假撤销菜单。
    job->sourcePaths            = fromPidl ? std::vector<std::wstring>{} : paths;
    job->targetDirectory        = targetDirectory;
    // 剪切的话，等操作真的成功了再清空剪贴板（失败还能重试）
    job->clearClipboardWhenDone = isCut;

    // 复制时由后台线程回传真实副本路径（同目录复制带「 - 副本」后缀），供撤销记录用；
    // 剪切不涉及副本，置空，避免上一次复制的残留被误用。
    auto copyResults = std::make_shared<std::vector<std::wstring>>();
    job->copyResults = isCut ? nullptr : copyResults;

    const size_t pasteCount = fromPidl ? pidls.size() : paths.size();
    Logger::Info(L"开始粘贴 " + std::to_wstring(pasteCount) + L" 项到 " + targetDirectory +
                 (isCut ? L"（移动）" : L"（复制）"));

    StartFileOperation(job, [paths, pidls, targetDirectory, owner, isCut, copyResults, fromPidl, job]() -> HRESULT
    {
        if (fromPidl)
        {
            // PIDL 虚拟通道本轮不接逐项结果，维持整批码口径
            return isCut
                   ? shellops::MoveItemsByPidls(pidls, targetDirectory, owner)
                   : shellops::CopyItemsByPidls(pidls, targetDirectory, owner, copyResults.get());
        }

        return isCut
               ? shellops::MoveItems(paths, targetDirectory, owner, &job->opResult)
               : shellops::CopyItems(paths, targetDirectory, owner, copyResults.get(), &job->opResult);
    });
}

// ============================================================================
// 粘贴「虚拟文件」：远程桌面（3389）里复制过来的那种
//
// 这类文件在本机没有路径。剪贴板里给的是：
//    FileGroupDescriptorW —— 一张清单（名字、大小、属性、修改时间）
//    FileContents         —— 内容流，要第几个就现传第几个
// 资源管理器认这一套，所以能粘；我们原来只读 CF_HDROP（真实路径），所以粘不了。
//
// 为什么不能像普通粘贴那样交给 IFileOperation：
//     IFileOperation 只接受"路径"，这里根本没有路径，内容是边传边写的，
//     只能自己跑线程 + 自己写盘 + 自己做进度。
//
// 流程：
//    界面线程：确认是这类格式 → 占上"文件操作中"标志 → 状态栏切成"正在粘贴…"
//    后台线程：逐项算不重名的目标名 → 建中间目录 → 从剪贴板取内容写盘 → 补属性/时间
//    进度：每写一块发 WM_APP_PASTE_PROGRESS，界面线程刷新状态栏
//    取消：界面线程收到 ESC 置 m_pasteCancelRequested，后台看到就删掉写了一半的文件
//    完成：WM_APP_OPERATION_DONE（原来的通用收尾：刷新列表 + 记撤销）
// ============================================================================
bool MainWindow::DoPasteVirtualFiles(const std::wstring& targetDirectory)
{
    // 不是这类格式（比如剪贴板里就是一段文字）就什么都不做，让调用方走原来的日志
    if (!shellclip::HasVirtualFiles())
    {
        return false;
    }

    // 这类粘贴的进度条是单例，已有一个在跑就不再并发（避免两个进度互相盖）
    if (VirtualPasteRunning())
    {
        Logger::Warn(L"上一个虚拟文件粘贴还没结束，本次粘贴忽略");
        return true;
    }

    // 上一次的取消标志复位
    if (m_pasteCancelRequested != nullptr)
    {
        m_pasteCancelRequested->store(false);
    }

    // 撤销记录要用的"操作后在哪"，由后台线程填；先挂一个空的
    auto virtualResults = std::make_shared<std::vector<std::wstring>>();
    auto virtualMessage = std::make_shared<std::wstring>();

    // 进度条要用的数据：清单每项字节数 + 已写字节。都由后台线程填
    m_pasteItemSizes = std::make_shared<std::vector<LONGLONG>>();
    m_pasteDoneBytes = std::make_shared<std::atomic<LONGLONG>>(0);

    // 远程剪贴板不传"剪切"语义（源文件还在远程电脑上），一律按复制处理，
    // 也不清空剪贴板（用户可能还想粘第二次）
    auto job = std::make_shared<FileOperationJob>();
    job->kind            = FileOperationKind::Copy;
    job->virtualPaste    = true;
    job->targetDirectory = targetDirectory;
    job->virtualResults  = virtualResults;
    job->virtualMessage  = virtualMessage;

    // 状态栏切成进度显示（左文字 / 条 / 右文字），把 ESC 取消打开，
    // 任务栏按钮上也挂一条进度（切到别的程序也能看到剩多少）
    m_pasteInProgress.store(true);
    m_lastStatusText.clear();   // 让收尾时能立刻把"N 个项目"写回去

    m_pasteBar.Begin(m_pasteItemSizes, m_pasteDoneBytes, 0, 0);

    HWND                                      notifyWindow = m_hWnd;
    const std::wstring                        target       = targetDirectory;
    std::shared_ptr<std::atomic<bool>>        cancelFlag   = m_pasteCancelRequested;
    std::shared_ptr<std::vector<std::wstring>> results      = virtualResults;
    std::shared_ptr<std::wstring>             messageOut  = virtualMessage;
    std::shared_ptr<std::vector<LONGLONG>>    itemSizes    = m_pasteItemSizes;
    std::shared_ptr<std::atomic<LONGLONG>>    doneBytes     = m_pasteDoneBytes;

    Logger::Info(L"开始粘贴剪贴板里的虚拟文件（远程桌面那类）到 " + target);

    StartFileOperation(job, [target, notifyWindow, cancelFlag, results, messageOut, itemSizes, doneBytes]() -> HRESULT
    {
        // ------------------------------------------------------------
        // 以下都在后台线程上跑。
        // StartFileOperation 已经给线程做过 CoInitializeEx(STA)，
        // OleGetClipboard / IDataObject 正需要这个。
        // ------------------------------------------------------------
        shellclip::VirtualFileSession session;

        if (!session.Open())
        {
            Logger::Error(L"粘贴虚拟文件：打开剪贴板失败：" + session.LastError());

            if (messageOut != nullptr)
            {
                *messageOut = L"读不到剪贴板里的文件：" + session.LastError();
            }

            return E_FAIL;
        }

        const size_t total = session.Count();
        Logger::Info(L"剪贴板虚拟文件清单：" + std::to_wstring(total) + L" 项");

        // ----------------------------------------------------------------
        // 给界面准备"清单大小表"。
        //
        // 进度条按"一格 = 相同字节量"来画：大文件占的格多、走得慢，小文件占的
        // 格少、走得快 —— 视觉效果就是一个文件一格、文件越大格子越宽。
        //
        // 一次写完再通知界面，界面之后只读不写，不用加锁。
        // ----------------------------------------------------------------
        if (itemSizes != nullptr)
        {
            std::vector<LONGLONG> sizes(total, 0);

            for (size_t i = 0; i < total; ++i)
            {
                const shellclip::VirtualFileInfo& info = session.Item(i);
                const bool isFolder = info.hasAttributes &&
                                      (info.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;

                // 文件夹没有内容、来源没给大小的项，都记 0（不占进度条的格子）
                if (!isFolder && info.hasSize && info.size > 0)
                {
                    sizes[i] = info.size;
                }
            }

            *itemSizes = std::move(sizes);
        }

        if (doneBytes != nullptr)
        {
            doneBytes->store(0);
        }

        // 通知界面"清单表好了"。这条消息排在后面的进度消息前面，
        // 所以界面收到它之后再读 m_pasteItemSizes 一定读到的是完整内容。
        ::PostMessageW(notifyWindow, WM_APP_PASTE_PLAN, 0, 0);

        size_t done      = 0;   // 成功写出来的项数
        size_t failures  = 0;   // 失败的项数
        bool   cancelled = false;

        // ---- 中途被打断的保险 ----
        // 实测：从远程桌面粘上千个小文件时，任务可能在某一项之后整体断掉
        // （最常见的原因是传输期间有人在接收端复制/剪切，剪贴板被换掉），
        // 之后每一项都会报"读剪贴板数据失败"。
        // 连续失败到这个数就提前停下并说清还剩多少，别白跑几百项。
        const size_t kMaxConsecutiveFailures = 5;

        size_t consecutiveFailures = 0;
        bool   sourceLost          = false;

        for (size_t i = 0; i < total; ++i)
        {
            if (cancelFlag != nullptr && cancelFlag->load())
            {
                cancelled = true;
                break;
            }

            const shellclip::VirtualFileInfo& info = session.Item(i);
            const bool isFolder = info.hasAttributes &&
                                  (info.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;

            // 进度消息的两个字段。
            // 单独取出来是因为 MAKELONG 是宏，参数里直接写带逗号的表达式会被当成两个参数。
            const WORD progressIndex = static_cast<WORD>(std::min<size_t>(i + 1, 0xFFFF));
            const WORD progressTotal = static_cast<WORD>(std::min<size_t>(total, 0xFFFF));

            // 目标路径：中间目录照清单里的相对路径建，只有最后一段要防重名
            const std::wstring destination = MakeUniqueTargetPath(target, info.name, isFolder);

            // 逐项记一条：用户从日志就能看出清单里是什么、写到哪、多大
            Logger::Info(L"粘贴清单第 " + std::to_wstring(i + 1) + L"/" + std::to_wstring(total) +
                         L" 项：「" + info.name + L"」" +
                         (isFolder ? L"（文件夹）"
                                   : (info.hasSize ? L"（" + std::to_wstring(info.size) + L" 字节）"
                                                   : L"（大小未知）")));

            if (destination.empty())
            {
                ++failures;
                Logger::Warn(L"粘贴「" + info.name + L"」：生成目标路径失败");
                continue;
            }

            // "子目录\文件" 这种清单项：先把中间目录建出来
            const std::wstring parent = NavigationHistory::ParentPath(destination);
            if (!parent.empty() && !CreateDirectoriesRecursive(parent))
            {
                ++failures;
                Logger::Warn(L"粘贴「" + info.name + L"」：建目录失败 " + parent);
                continue;
            }

            // 这一项开始：报 0%，界面显示"第 i+1/N 项"
            ::PostMessageW(notifyWindow, WM_APP_PASTE_PROGRESS,
                           static_cast<WPARAM>(1),
                           static_cast<LPARAM>(MAKELONG(progressIndex, progressTotal)));

            std::wstring error;

            const bool ok = session.Extract(i, destination,
                [&](int percent) -> bool
                {
                    // 用户按了 ESC：让 Extract 把半截文件删掉
                    if (cancelFlag != nullptr && cancelFlag->load())
                    {
                        return false;
                    }

                    ::PostMessageW(notifyWindow, WM_APP_PASTE_PROGRESS,
                                   static_cast<WPARAM>(percent < 0 ? 0 : percent + 1),
                                   static_cast<LPARAM>(MAKELONG(progressIndex, progressTotal)));
                    return true;
                },
                error);

            if (ok)
            {
                consecutiveFailures = 0;   // 成功了就清零连续失败计数
                results->push_back(destination);
                ++done;

                // 进度条按字节推进：这一项写完了就把它的字节数记进"已完成"
                if (doneBytes != nullptr && !isFolder && info.hasSize && info.size > 0)
                {
                    doneBytes->fetch_add(info.size);
                }

                Logger::Info(L"  已写入：" + destination);
                continue;
            }

            if (error == L"已取消")
            {
                cancelled = true;
                break;
            }

            ++failures;
            Logger::Warn(L"粘贴「" + info.name + L"」失败：" + error);

            // 连续失败太多了：不再一项一项硬跑，提前停
            ++consecutiveFailures;

            if (consecutiveFailures >= kMaxConsecutiveFailures)
            {
                sourceLost = true;

                Logger::Error(L"连续 " + std::to_wstring(consecutiveFailures) +
                              L" 项都读不出剪贴板数据，判定传输已中断，提前停止");
                break;
            }
        }

        Logger::Info(L"粘贴虚拟文件结束：成功 " + std::to_wstring(done) + L" 项，失败 " +
                     std::to_wstring(failures) + L" 项" + (cancelled ? L"（已取消）" : L""));

        // 给界面留一句提示（一项都没成功 / 有失败项 / 被取消 才需要弹窗）
        if (messageOut != nullptr)
        {
            // "没粘出来"的项数：失败项 + 取消后没处理的项，统一按"总数 - 成功数"算
            const size_t notDone = (total > done) ? (total - done) : 0;

            if (cancelled)
            {
                *messageOut = L"已粘贴成功 " + std::to_wstring(done) + L" 项（" +
                              std::to_wstring(notDone) + L" 项被取消）";
            }
            else if (sourceLost)
            {
                *messageOut = L"粘贴过程中断：" +
                              std::to_wstring(notDone) + L" 项没能粘贴（已成功 " +
                              std::to_wstring(done) + L" 项）。\n"
                              L"注意：传输过程使用复制/剪切会中断传输。";
            }
            else if (failures > 0)
            {
                *messageOut = L"有 " + std::to_wstring(failures) +
                              L" 项没能粘贴成功（成功的 "
                              + std::to_wstring(done) + L" 项已经在目标目录里）。";
            }
            else if (done == 0)
            {
                *messageOut = L"剪贴板里没有可以粘出来的文件。";
            }
        }

        // 一项都没成功：算失败，让通用收尾别刷新、别记撤销
        if (done == 0)
        {
            return E_FAIL;
        }

        // 有失败或取消：按"部分成功"处理（SUCCEEDED 为真，界面照样刷新）
        return (failures > 0 || cancelled) ? S_FALSE : S_OK;
    });

    return true;
}

// ----------------------------------------------------------------------------
// 按 Windows 命令行规则把一个路径包成"能安全塞进命令行"的参数
//
// 关键坑：路径以反斜杠结尾时（盘符根 "C:\" 就是），如果直接写 "\"" 包起来，
// 末尾那个反斜杠会把结束引号转义成字面的引号（命令行里 \" 表示一个真引号），
// 对方拿到的路径就是坏的。标准做法是把末尾的反斜杠翻倍：
//     "C:\"   → "C:\\"        （对方解析出来仍然是 C:\）
//     "D:\abc\" → "D:\abc\\"
// 实测：Windows Terminal 收到坏的盘符根路径会报 0x8007010b「无法访问启动目录」。
// ----------------------------------------------------------------------------
static std::wstring QuoteCommandLineArg(const std::wstring& value)
{
    std::wstring result = L"\"";

    // 数一下末尾连着有几个反斜杠
    size_t trailingBackslashes = 0;
    while (trailingBackslashes < value.size() &&
           value[value.size() - 1 - trailingBackslashes] == L'\\')
    {
        ++trailingBackslashes;
    }

    result.append(value);
    result.append(trailingBackslashes, L'\\');   // 末尾反斜杠翻倍，避免转义掉结束引号
    result.append(L"\"");
    return result;
}

// ============================================================================
// 在指定文件夹里开一个终端窗口（右键「在终端中打开」）
//
// 优先用 Windows 11 的 Windows Terminal（wt.exe -d <目录>），没装就退回
// 系统自带的 cmd.exe。两者都是新开一个独立窗口，工作目录就是目标文件夹。
//
// 只在"点了这一项"的时候才去查 wt.exe 在不在（一次 GetFileAttributes），
// 右键菜单弹出时不做任何探测，依旧零成本。
// ============================================================================
void MainWindow::DoOpenTerminalIn(const std::wstring& folderPath)
{
    // 目录可能在弹出菜单之后被删掉/改名了：先确认一次，免得开出一个错误的工作目录
    const DWORD attributes = ::GetFileAttributesW(folderPath.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        Logger::Warn(L"在终端中打开：目录不存在或不是文件夹 " + folderPath);
        ::MessageBoxW(m_hWnd, L"这个文件夹已经不存在了，无法在其中打开终端。",
                      L"在终端中打开", MB_OK | MB_ICONWARNING);
        return;
    }

    // UNC 路径（\\server\share）不能直接当进程的当前目录，cmd 得靠 pushd 切进去
    const bool isUncPath = (folderPath.size() >= 2 && folderPath[0] == L'\\' && folderPath[1] == L'\\');

    // ---- 1. 先试 Windows Terminal ----
    // Store 版终端的入口是 WindowsApps 下的别名文件，按固定路径拼出来看一眼就够了，
    // 不查注册表、不碰 COM（符合"右键菜单相关操作都轻量"的约定）。
    std::wstring wtPath;
    {
        wchar_t localAppData[MAX_PATH] = {};
        if (::GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) > 0)
        {
            wtPath = std::wstring(localAppData) + L"\\Microsoft\\WindowsApps\\wt.exe";
        }
    }

    if (!wtPath.empty() && ::GetFileAttributesW(wtPath.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        // wt -d "目录"：直接在该目录打开一个标签页
        // 盘符根 "C:\" 这种以反斜杠结尾的路径必须按命令行规则加引号（见 QuoteCommandLineArg）
        const std::wstring arguments = L"-d " + QuoteCommandLineArg(folderPath);

        // lpDirectory 也指向目标目录：万一 -d 没生效，wt 的启动目录也落在正确的位置
        const HINSTANCE result = ::ShellExecuteW(m_hWnd, L"open", wtPath.c_str(), arguments.c_str(),
                                                 isUncPath ? nullptr : folderPath.c_str(), SW_SHOWNORMAL);

        // ShellExecute 返回值大于 32 才算成功（32 及以下都是错误码）
        if (reinterpret_cast<INT_PTR>(result) > 32)
        {
            Logger::Info(L"在终端中打开（Windows Terminal）：" + folderPath);
            return;
        }

        // 终端启动失败就把球踢给 cmd，别让用户白点一次
        Logger::Warn(L"在终端中打开：Windows Terminal 启动失败，改用 cmd");
    }

    // ---- 2. 退回 cmd.exe ----
    std::wstring comspec = L"C:\\Windows\\System32\\cmd.exe";
    {
        wchar_t buffer[MAX_PATH] = {};
        if (::GetEnvironmentVariableW(L"COMSPEC", buffer, MAX_PATH) > 0)
        {
            comspec = buffer;
        }
    }

    const std::wstring commandLine = isUncPath
        ? (QuoteCommandLineArg(comspec) + L" /k pushd " + QuoteCommandLineArg(folderPath))
        : QuoteCommandLineArg(comspec);

    // CreateProcessW 会改动命令行缓冲区，必须传一份可写的拷贝（不能直接传 const 串）
    std::vector<wchar_t> commandLineBuffer(commandLine.begin(), commandLine.end());
    commandLineBuffer.push_back(L'\0');

    STARTUPINFOW startupInfo = {};
    startupInfo.cb          = sizeof(startupInfo);
    startupInfo.dwFlags     = STARTF_USESHOWWINDOW;
    startupInfo.wShowWindow = SW_SHOWNORMAL;

    PROCESS_INFORMATION processInfo = {};

    const BOOL created = ::CreateProcessW(comspec.c_str(),
                                          commandLineBuffer.data(),
                                          nullptr, nullptr, FALSE,
                                          CREATE_NEW_CONSOLE,
                                          nullptr,
                                          isUncPath ? nullptr : folderPath.c_str(),
                                          &startupInfo, &processInfo);

    if (!created)
    {
        const DWORD error = ::GetLastError();
        Logger::Warn(L"在终端中打开：cmd 启动失败，错误码 " + std::to_wstring(error) + L"，目录 " + folderPath);
        ::MessageBoxW(m_hWnd, L"打开终端失败，请检查该文件夹是否存在或是否有访问权限。",
                      L"在终端中打开", MB_OK | MB_ICONERROR);
        return;
    }

    // 进程/线程句柄用完就关，不然每开一次终端就漏两个句柄
    ::CloseHandle(processInfo.hThread);
    ::CloseHandle(processInfo.hProcess);

    Logger::Info(L"在终端中打开（cmd）：" + folderPath);
}

// ============================================================================
// 批量重命名（右键「批量重命名」）
//
// 改名的"落盘"和"失败回滚"都在 BatchRenameDialog 里做完了，这里只负责两件事：
//   1. 全部成功之后把列表局部更新（不重扫目录），并选中改完名的那几项；
//   2. 把整批改名压成一条撤销记录 —— 一次 Ctrl+Z 就把整批改回原名。
// ============================================================================
void MainWindow::DoBatchRename()
{
    const std::vector<std::wstring> selected = m_fileListView.GetSelectedPaths();

    if (selected.size() < 2)
    {
        return;
    }

    // 只认文件系统里的真实文件/文件夹：控制面板、此电脑里的项没法改名
    std::vector<std::wstring> paths;
    paths.reserve(selected.size());

    for (const auto& path : selected)
    {
        if (shell::IsFileSystemPath(path))
        {
            paths.push_back(path);
        }
    }

    if (paths.size() < 2)
    {
        return;
    }

    BatchRenameDialog dialog;
    std::vector<BatchRenameResult> results;

    // 返回 true 只代表"整批都改成功了"；中途失败时窗口会自己留着提示，
    // 走的是 false 这条路（文件一个都没变，这里也不用做什么）
    if (!dialog.ShowModal(m_hWnd, paths, results))
    {
        return;
    }

    if (results.empty())
    {
        return;
    }

    Logger::Info(L"批量重命名：已改名 " + std::to_wstring(results.size()) + L" 项");

    // ---- 整批压一条撤销记录 ----
    // 用户拍板：批量重命名进撤销栈，右键菜单「撤销 批量重命名」能撤整批，
    // 但 Ctrl+Z / Ctrl+Y 不响应它（靠 batchRename 这个标记拦，见 PerformUndo）。
    // results 里只有**真正改过名**的项（名字没变的、被跳过异常的都不在里面），
    // 所以撤销时不会去动没改过的文件，也不会出现"原名和目标名相同"。
    {
        UndoRecord record;
        record.kind        = UndoKind::Rename;
        record.batchRename = true;

        record.beforePaths.reserve(results.size());
        record.afterPaths.reserve(results.size());

        for (const auto& rename : results)
        {
            record.beforePaths.push_back(rename.oldPath);
            record.afterPaths.push_back(
                JoinDirectoryFile(NavigationHistory::ParentPath(rename.oldPath), rename.newName));
        }

        PushUndoRecord(record);
    }

    // ---- 局部更新：只换名字和路径，再按当前的排序规则重排，不重扫目录 ----
    std::shared_ptr<shell::EnumerateResult> result = CurrentResult();

    if (result != nullptr)
    {
        std::vector<std::wstring> renamedPaths;
        renamedPaths.reserve(results.size());

        for (const auto& rename : results)
        {
            const std::wstring newPath =
                JoinDirectoryFile(NavigationHistory::ParentPath(rename.oldPath), rename.newName);

            for (auto& entry : result->entries)
            {
                if (_wcsicmp(entry.fullPath.c_str(), rename.oldPath.c_str()) == 0)
                {
                    entry.name     = rename.newName;
                    entry.fullPath = newPath;
                    renamedPaths.push_back(newPath);
                    break;
                }
            }
        }

        SortEntries();
        m_fileListView.SetSortState(m_sortColumn, m_sortAscending);
        m_fileListView.SetResult(result);

        // 改完名还把这批项选着，方便接着操作（也能一眼看出是它们变了）
        if (!renamedPaths.empty())
        {
            m_fileListView.SelectPaths(renamedPaths);
            m_fileListView.EnsureVisiblePath(renamedPaths.front());
        }

        UpdateTitle();
        UpdateStatusBar();
    }
}

// 按路径把当前枚举结果里对应条目的绝对 PIDL 取出来（压缩包内部操作用）
// 返回 false = 有哪一项找不到 PIDL（这时宁可不做，也不要退化成按路径操作）
bool MainWindow::SelectedEntryPidls(const std::vector<std::wstring>& paths,
                                    std::vector<std::vector<unsigned char>>& pidls)
{
    std::shared_ptr<shell::EnumerateResult> result = CurrentResult();

    if (result == nullptr)
    {
        return false;
    }

    pidls.clear();
    pidls.reserve(paths.size());

    for (const std::wstring& path : paths)
    {
        bool found = false;

        for (const shell::ShellEntry& entry : result->entries)
        {
            if (::_wcsicmp(entry.fullPath.c_str(), path.c_str()) == 0)
            {
                if (entry.pidl.empty())
                {
                    return false;
                }

                pidls.push_back(entry.pidl);
                found = true;
                break;
            }
        }

        if (!found)
        {
            return false;
        }
    }

    return !pidls.empty();
}

// 回收站「还原」：走 Shell restore 动词把选中项搬回原位置；不进撤销栈
void MainWindow::RestoreSelection()
{
    if (!IsRecycleBinPath())
    {
        return;
    }

    // 回收站读取中：还原单项先拦掉，弹出拦截提示横条。
    if (BinBusy())
    {
        m_binHintShowing = true;
        RefreshStatusStrip();
        return;
    }

    auto pidls = m_fileListView.GetSelectedPidlBytes();

    // 诊断：还原入口把关键输入照出来，便于区分「没走到这里」「选中项没 pidl」
    // 「pidl 为空被入口挡掉」三种情况（不改行为）。
    Logger::Info(L"还原入口：当前路径=" + m_history.Current() +
                 L"，选中 pidl 数=" + std::to_wstring(pidls.size()) +
                 L"，列表项数=" + std::to_wstring(m_fileListView.ItemCount()));

    if (pidls.empty())
    {
        Logger::Warn(L"还原入口：选中项没有可用 pidl，直接返回");
        return;
    }

    // 横条反馈：项数达到阈值才出条（方案 A，不足阈值完全不反馈）；文案在此定好。
    if (pidls.size() >= kStatusStripThreshold)
    {
        m_restoreRunning = true;
        m_restoreText = L"正在还原 " + std::to_wstring(pidls.size()) + L" 项…";
    }
    UpdateStatusBar();
    RefreshStatusStrip();

    HWND owner = m_hWnd;
    std::thread([pidls, owner]()
    {
        // 后台线程自己初始化 COM（STA）：IFileOperation 必须在 STA 公寓里跑；
        // 不初始化时进度框能弹出、背后操作却落空（实测还原 0x80004005）。
        HRESULT initHr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

        HRESULT hr = E_FAIL;

        // 还原结果的分类计数：原文件夹重建、原盘不可用、没权限建目录……
        // 这些要带回界面说清楚，不能一声不吭把项跳过（用户会以为功能坏了）。
        auto outcome = std::make_unique<shellops::RestoreOutcome>();

        if (SUCCEEDED(initHr) || initHr == RPC_E_CHANGED_MODE)
        {
            // 批量还原：多个 MoveItem 攒进一个 FileOperation，整批只出一个进度框
            hr = shellops::RestoreItemsByPidls(pidls, owner, outcome.get());
            if (FAILED(hr))
            {
                Logger::Warn(L"回收站还原失败：" + Logger::FormatHresult(hr));
            }
        }
        else
        {
            Logger::Error(L"还原线程 COM 初始化失败：" + Logger::FormatHresult(initHr));
        }

        if (SUCCEEDED(initHr))
        {
            ::CoUninitialize();
        }

        // 结果指针交给界面（界面用完 delete）：lParam 为空表示「没有统计要报」，
        // 清空回收站那条路走的就是空指针。
        ::PostMessageW(owner, WM_APP_BIN_ACTION_DONE,
                       static_cast<WPARAM>(hr),
                       reinterpret_cast<LPARAM>(outcome.release()));
    }).detach();
}

// 回收站「还原所有项目」：把回收站全部条目（不依赖选中项）搬回原位置。
// 数据通道、后台线程、结果反馈都复用选中项还原那一套，差别只在 PIDL 取全量。
void MainWindow::RestoreAll()
{
    if (!IsRecycleBinPath())
    {
        return;
    }

    // 回收站读取中：还原全部先拦掉，弹出拦截提示横条。
    if (BinBusy())
    {
        m_binHintShowing = true;
        RefreshStatusStrip();
        return;
    }

    // 从当前枚举结果里收集全部条目的绝对 PIDL（跳过组标题 / 占位格）
    std::vector<std::vector<unsigned char>> pidls;
    std::shared_ptr<shell::EnumerateResult> result = CurrentResult();
    if (result != nullptr)
    {
        for (const shell::ShellEntry& entry : result->entries)
        {
            if (entry.isGroupHeader || entry.isSpacer)
            {
                continue;
            }
            if (entry.pidl.empty())
            {
                continue;
            }
            pidls.push_back(entry.pidl);
        }
    }

    Logger::Info(L"还原所有项目：当前路径=" + m_history.Current() +
                 L"，全量 pidl 数=" + std::to_wstring(pidls.size()) +
                 L"，列表项数=" + std::to_wstring(m_fileListView.ItemCount()));

    if (pidls.empty())
    {
        Logger::Warn(L"还原所有项目：没有可还原的条目，直接返回");
        return;
    }

    // 横条反馈：项数达到阈值才出条（复用还原通道，青色调）；不足阈值完全不反馈
    if (pidls.size() >= kStatusStripThreshold)
    {
        m_restoreRunning = true;
        m_restoreText = L"正在还原 " + std::to_wstring(pidls.size()) + L" 项…";
    }
    UpdateStatusBar();
    RefreshStatusStrip();

    HWND owner = m_hWnd;
    std::thread([pidls, owner]()
    {
        // 后台线程自己初始化 COM（STA）：IFileOperation 必须在 STA 公寓里跑
        HRESULT initHr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

        HRESULT hr = E_FAIL;
        auto outcome = std::make_unique<shellops::RestoreOutcome>();

        if (SUCCEEDED(initHr) || initHr == RPC_E_CHANGED_MODE)
        {
            hr = shellops::RestoreItemsByPidls(pidls, owner, outcome.get());
            if (FAILED(hr))
            {
                Logger::Warn(L"还原所有项目失败：" + Logger::FormatHresult(hr));
            }
        }
        else
        {
            Logger::Error(L"还原所有项目线程 COM 初始化失败：" + Logger::FormatHresult(initHr));
        }

        if (SUCCEEDED(initHr))
        {
            ::CoUninitialize();
        }

        // 结果指针交给界面（非空 = 还原，走 ReportRestoreOutcome）
        ::PostMessageW(owner, WM_APP_BIN_ACTION_DONE,
                       static_cast<WPARAM>(hr),
                       reinterpret_cast<LPARAM>(outcome.release()));
    }).detach();
}

// ----------------------------------------------------------------------------
// 还原结果反馈
//
// 口径：
//   全成功、也没重建过目录 → 什么都不说（不打扰）
//   全成功、但重建过目录   → 状态栏说一句，让用户知道硬盘上多了文件夹
//   有跳过项               → 弹窗把各类原因列清楚，不能点了没反应
// ----------------------------------------------------------------------------
void MainWindow::ReportRestoreOutcome(const shellops::RestoreOutcome& outcome)
{
    const long long restored = outcome.restored + outcome.recreated;
    const long long skipped  = outcome.noProperty + outcome.volumeGone +
                               outcome.noPermission + outcome.otherFailed;

    if (restored > 0 && skipped == 0)
    {
        if (outcome.recreated > 0)
        {
            ShowStatusHint(L"已还原 " + std::to_wstring(restored) + L" 项，其中 " +
                           std::to_wstring(outcome.recreated) + L" 项重建了原文件夹");
        }
        return;
    }

    // 有跳过项（或者一项都没还原上）：弹窗说清原因
    std::wstring body;

    if (restored > 0)
    {
        body += L"已还原 " + std::to_wstring(restored) + L" 项";
        if (outcome.recreated > 0)
        {
            body += L"（其中 " + std::to_wstring(outcome.recreated) + L" 项重建了原文件夹）";
        }
        body += L"。\r\n\r\n另有 " + std::to_wstring(skipped) + L" 项没能还原：\r\n";
    }
    else
    {
        body += L"没有项目被还原，" + std::to_wstring(skipped) + L" 项被跳过：\r\n";
    }

    if (outcome.volumeGone > 0)
    {
        body += L"　· 原文件所在的盘当前不可用（U 盘未插 / 网络盘断开）：" +
                std::to_wstring(outcome.volumeGone) + L" 项\r\n";
    }
    if (outcome.noPermission > 0)
    {
        body += L"　· 原文件夹建不出来（权限不足等）：" +
                std::to_wstring(outcome.noPermission) + L" 项\r\n";
    }
    if (outcome.noProperty > 0)
    {
        body += L"　· 读不到删除前的位置：" +
                std::to_wstring(outcome.noProperty) + L" 项\r\n";
    }
    if (outcome.otherFailed > 0)
    {
        body += L"　· 其他原因：" + std::to_wstring(outcome.otherFailed) + L" 项\r\n";
    }

    ::MessageBoxW(m_hWnd, body.c_str(), L"还原结果", MB_OK | MB_ICONINFORMATION);
}

// 回收站「清空回收站」：系统自带确认框与进度；彻底删除、不可撤销
void MainWindow::EmptyRecycleBin()
{
    if (!IsRecycleBinPath())
    {
        return;
    }

    // 回收站读取中：清空回收站先拦掉，弹出拦截提示横条。
    if (BinBusy())
    {
        m_binHintShowing = true;
        RefreshStatusStrip();
        return;
    }

    // 横条反馈：整批清空拿不到项数，无条件出条（不受阈值限制）。
    m_emptyBinRunning = true;
    UpdateStatusBar();
    RefreshStatusStrip();

    HWND owner = m_hWnd;
    std::thread([owner]()
    {
        // 后台线程自己初始化 COM（STA）：SHEmptyRecycleBinW 内部走 Shell 组件，
        // 不初始化时确认框 / 进度框能弹出，但清理操作落空（实测文件一个没删）。
        HRESULT initHr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

        HRESULT hr = E_FAIL;
        if (SUCCEEDED(initHr) || initHr == RPC_E_CHANGED_MODE)
        {
            // flags=0：保留系统"确实要清空"确认框、进度条与提示音
            hr = static_cast<HRESULT>(::SHEmptyRecycleBinW(owner, nullptr, 0));
            if (FAILED(hr))
            {
                Logger::Warn(L"清空回收站失败：" + Logger::FormatHresult(hr));
            }
        }
        else
        {
            Logger::Error(L"清空线程 COM 初始化失败：" + Logger::FormatHresult(initHr));
        }

        if (SUCCEEDED(initHr))
        {
            ::CoUninitialize();
        }

        ::PostMessageW(owner, WM_APP_BIN_ACTION_DONE, 0, 0);
    }).detach();
}

void MainWindow::DoDelete(bool permanent)
{
    // 回收站读取中：删除（回收站内即永久删除）先拦掉，弹出拦截提示横条。
    if (BinBusy())
    {
        m_binHintShowing = true;
        RefreshStatusStrip();
        return;
    }

    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::wstring> selected = m_fileListView.GetSelectedPaths();
    const auto tPick = std::chrono::steady_clock::now();
    if (selected.empty())
    {
        return;
    }

    HWND owner = m_hWnd;

    // ------------------------------------------------------------
    // 压缩包内部：暂不执行删除
    //
    // 容器里的项磁盘上不存在，路径字符串交给 Shell 解析不出来（实测报
    // "参数错误"）。真正可行的 PIDL 删除通道还在做，这里先挡住，
    // 避免出现"点了没反应/报错"，更重要的是避免误删整个压缩包。
    // ------------------------------------------------------------
    if (m_currentIsContainer)
    {
        Logger::Info(L"删除：压缩包内部项暂不支持，已忽略");
        return;
    }

    // 回收站里删掉的是彻底删除（不再进回收站、找不回），视同永久删除：
    // 走永久删除通道（系统弹确认框），并且不进撤销栈。
    const bool inRecycleBin = IsRecycleBinPath();
    permanent = permanent || inRecycleBin;

    // 回收站项的 fullPath 是 $Recycle.Bin 内部 $R 路径，路径通道不可靠，
    // 按 PIDL 定位删除；这里先在 UI 线程把选中项的 PIDL 字节取好。
    std::vector<std::vector<unsigned char>> pidls;
    if (inRecycleBin)
    {
        SelectedEntryPidls(selected, pidls);
    }

    // 回收站永久删除：整批先弹一次确认（对齐 Shift+Delete「删之前必须确认一次」）。
    // FileOperation 对回收站命名空间项不挂原生确认框，这里由程序补这一次确认；
    // 整批只问一遍，不逐项弹。默认聚焦「否」，防止误删。选「否」直接中止，
    // 不记撤销、不动文件。普通删除（进回收站）保持原样，不弹这个框。
    if (inRecycleBin)
    {
        std::wstring message = L"确实要永久删除这 " + std::to_wstring(selected.size()) +
                               L" 项吗？\n此操作无法撤销。";
        if (::MessageBoxW(m_hWnd, message.c_str(), L"永久删除",
                         MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
        {
            Logger::Info(L"回收站永久删除：用户在确认框选了否，已取消");
            return;
        }
    }

    // 记下删的是哪些，成功之后直接从列表里摘掉这几行，不用重扫目录
    auto job = std::make_shared<FileOperationJob>();
    job->kind         = FileOperationKind::Delete;
    job->sourcePaths  = selected;
    // 永久删除不进撤销栈（文件已经不在回收站里，撤销也还原不了）
    job->permanent    = permanent;

    // 普通删除里，若有文件落在不支持回收站的卷（网络盘等），系统会永久删掉、
    // 撤销也还原不回来。这里视同永久删除记账：不压撤销栈，避免菜单出现一条点了
    // 也撤不回来的假撤销。删除调用仍走 DeleteItems（它内部会对这类卷放开确认框）。
    // 按卷去重判断：同一卷只查一次，不逐项重复问。
    if (!permanent)
    {
        const auto tVolume = std::chrono::steady_clock::now();
        if (shellops::HasUnsupportedRecycleBinVolume(selected))
        {
            job->permanent = true;
            Logger::Info(L"删除：目标卷不提供回收站，按不可撤销处理（不记撤销）");
        }
        const auto tAfterVolume = std::chrono::steady_clock::now();
        Logger::Info(L"[删除计时] 主线程 取选中=" +
                     std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(tPick - t0).count()) +
                     L"ms 卷判断=" +
                     std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(tAfterVolume - tVolume).count()) +
                     L"ms 项数=" + std::to_wstring(selected.size()));
    }

    Logger::Info(std::wstring(permanent ? L"开始永久删除 " : L"开始删除 ") +
                 std::to_wstring(selected.size()) + L" 项");

    StartFileOperation(job, [selected, pidls, owner, inRecycleBin, permanent, job]() -> HRESULT
    {
        // 回收站：整批 PIDL 交 IFileOperation 一次删除；确认框已在上面 UI 线程弹过
        if (inRecycleBin)
        {
            return shellops::DeleteItemsByPidls(pidls, owner);
        }

        // permanent = true：不进回收站，Shell 会弹"确实要永久删除"确认框
        if (permanent)
        {
            return shellops::DeleteItemsPermanently(selected, owner, &job->opResult);
        }

        return shellops::DeleteItems(selected, owner, &job->opResult);
    });
}

// ============================================================================
// 后台执行文件操作（多作业并发）
//
// 为什么要放后台：
//   复制 1G 文件要几秒钟，如果直接在界面线程里等，整个窗口就卡住不能点。
//   每个作业一条后台 STA 线程去等，界面线程照常处理消息，用户能继续浏览别的目录。
//   并发数量不在我方设上限，超量由系统自行调度；操作结束后线程往主窗口
//   发一条带作业 ID 的消息，主窗口按 ID 取自己的上下文刷新列表、记撤销。
// ============================================================================

// 按作业类型拼状态栏“正在处理”文案：删除 / 移动 / 复制各一句，带上总项数；
// 类型未知（None）时退成通用的“正在处理”。
std::wstring MainWindow::BuildOperationStatusText(const FileOperationJob& job) const
{
    const std::wstring count = std::to_wstring(job.sourcePaths.size()) + L" 项…";

    switch (job.kind)
    {
        case FileOperationKind::Delete: return L"正在删除 " + count;
        case FileOperationKind::Move:   return L"正在移动 " + count;
        case FileOperationKind::Copy:   return L"正在复制 " + count;
        default:                        return L"正在处理 " + count;
    }
}

// 汇总当前需要显示的作业横条条目：
//   正向作业从 m_jobs 派生（正向、非虚拟粘贴、清单非空、项数达阈值）；
//   还原 / 清空各按在跑标志追加一条。条目顺序即横条自上而下的顺序。
std::vector<MainWindow::StatusStripItem> MainWindow::CollectStatusStripItems()
{
    std::vector<StatusStripItem> items;

    {
        std::lock_guard<std::mutex> lock(m_jobsMutex);
        for (const auto& job : m_jobs)
        {
            // 只统计正向作业；撤销 / 重做、虚拟粘贴、空清单不进横条
            if (job->direction != FileOperationJob::JobDirection::Forward)
            {
                continue;
            }
            if (job->virtualPaste || job->sourcePaths.empty())
            {
                continue;
            }
            // 方案 A：不足阈值的小批量完全不出条
            if (job->sourcePaths.size() < kStatusStripThreshold)
            {
                continue;
            }

            StatusStripKind kind;
            switch (job->kind)
            {
                case FileOperationKind::Copy:
                    kind = StatusStripKind::Copy;
                    break;
                case FileOperationKind::Move:
                    kind = StatusStripKind::Move;
                    break;
                case FileOperationKind::Delete:
                    kind = job->permanent ? StatusStripKind::DeletePermanent
                                           : StatusStripKind::DeleteTrash;
                    break;
                default:
                    continue;   // None 等未归类作业不进横条
            }

            items.push_back({ kind, BuildOperationStatusText(*job) });
        }
    }

    if (m_restoreRunning)
    {
        items.push_back({ StatusStripKind::Restore, m_restoreText });
    }

    if (m_emptyBinRunning)
    {
        items.push_back({ StatusStripKind::EmptyBin, L"正在清空回收站…" });
    }

    // 加载提示横条（两者互斥，不叠两条）：
    // · 回收站被拦过操作 → 回收站专属提醒；
    // · 否则枚举超 1 秒未落地 → 通用「目录正在加载，请稍候…」。
    if (m_binHintShowing)
    {
        items.push_back({ StatusStripKind::ReadingBin,
                          L"回收站项目越多加载越慢，请等待加载完成再进行操作！" });
    }
    else if (m_loadingHintShowing)
    {
        items.push_back({ StatusStripKind::Loading,
                          L"目录正在加载，请稍候…" });
    }

    return items;
}

bool MainWindow::StartFileOperation(std::shared_ptr<FileOperationJob> job,
                                    std::function<HRESULT()> operation)
{
    // 并发数量不在我方设上限：多个复制 / 移动 / 删除各自起后台线程，
    // 超量部分由系统（IFileOperation / Shell）自行调度排队。
    job->id = ++m_nextJobId;
    const int    jobId        = job->id;
    HWND         notifyWindow = m_hWnd;

    // 先入列表再起线程，避免回传消息到达时作业还没登记
    {
        std::lock_guard<std::mutex> lock(m_jobsMutex);
        m_jobs.push_back(job);
    }

    // 横条反馈不在此处登记：正向作业条目由 CollectStatusStripItems() 从 m_jobs 派生，
    // 过滤口径为 正向(Forward)、非虚拟粘贴、清单非空、项数达到阈值；不足阈值不出条。
    // 撤销 / 重做、虚拟文件粘贴、清单为空的作业（如建快捷方式）不进横条。
    RefreshStatusStrip();

    job->thread = std::thread([operation, notifyWindow, job, jobId]()
    {
        // 后台线程要自己初始化 COM（每个线程独立，不能借用主线程的）
        HRESULT initHr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

        HRESULT result = E_FAIL;

        if (SUCCEEDED(initHr) || initHr == RPC_E_CHANGED_MODE)
        {
            result = operation();
        }
        else
        {
            Logger::Error(L"后台线程 COM 初始化失败：" + Logger::FormatHresult(initHr));
        }

        if (SUCCEEDED(initHr))
        {
            ::CoUninitialize();
        }

        job->result   = result;
        job->running.store(false);

        // 把结果带回界面线程；窗口若已关闭，这条消息会被系统丢弃，不会出问题
        ::PostMessageW(notifyWindow, WM_APP_OPERATION_DONE,
                       static_cast<WPARAM>(result), static_cast<LPARAM>(jobId));
    });

    // 按方向挂撤销 / 重做占位：
    //   正向 → 发起即占撤销位（永久删除 / 建快捷方式在内部判断跳过）
    //   撤销 → 标记 undo 栈顶为进行中，回传成功才移栈压 redo；失败解除标记留原栈
    //   重做 → 标记 redo 栈顶为进行中，回传成功才压回 undo；失败解除标记留原栈
    if (job->direction == FileOperationJob::JobDirection::Undo)
    {
        UndoRecord* topUndo = m_undo.TopUndoMutable();
        if (topUndo != nullptr)
        {
            topUndo->pending = true;
            topUndo->jobId  = job->id;
        }
    }
    else if (job->direction == FileOperationJob::JobDirection::Redo)
    {
        UndoRecord* topRedo = m_undo.TopRedoMutable();
        if (topRedo != nullptr)
        {
            topRedo->pending = true;
            topRedo->jobId  = job->id;
        }
    }
    else
    {
        PushPendingUndo(*job);
    }

    return true;
}

bool MainWindow::AnyOperationRunning()
{
    std::lock_guard<std::mutex> lock(m_jobsMutex);
    for (const auto& j : m_jobs)
    {
        if (j->running.load())
        {
            return true;
        }
    }
    return false;
}

bool MainWindow::VirtualPasteRunning()
{
    std::lock_guard<std::mutex> lock(m_jobsMutex);
    for (const auto& j : m_jobs)
    {
        if (j->running.load() && j->virtualPaste)
        {
            return true;
        }
    }
    return false;
}


// ============================================================================
// 撤销（和资源管理器一样：单步，只记最近一次操作）
//
// 文案跟系统同步，显示成「撤销 删除」「撤销 重命名」「撤销 移动」
// 「撤销 复制」「撤销 新建」；没有可撤销的操作时整项不出现。
//
// 各种操作怎么反做：
//   新建 / 复制 → 把多出来的那几项删掉（进回收站，安全，删错还能再捡回来）
//   移动       → 从目标目录搬回原目录
//   重命名     → 改回原来的名字
//   删除       → 从回收站按原路径还原
// ============================================================================

// 把目录和文件名拼成完整路径（目录末尾补反斜杠）
static std::wstring JoinDirectoryFile(const std::wstring& directory, const std::wstring& fileName)
{
    if (directory.empty())
    {
        return fileName;
    }

    std::wstring result = directory;
    if (result.back() != L'\\' && result.back() != L'/')
    {
        result += L'\\';
    }
    result += fileName;
    return result;
}

// 从完整路径里取文件名
static std::wstring FileNameOf(const std::wstring& path)
{
    size_t slash = path.find_last_of(L"\\/");
    return (slash == std::wstring::npos) ? path : path.substr(slash + 1);
}

// 把 (源路径, 目标目录) 配对按目标目录分组：同目标的源归一组，
// 供一次 MoveItems / CopyItems 批量调用；跨目录时自然分成几组，不逐项循环。
static std::map<std::wstring, std::vector<std::wstring>> GroupByTargetDirectory(
    const std::vector<std::wstring>& sources,
    const std::vector<std::wstring>& targetDirectories)
{
    std::map<std::wstring, std::vector<std::wstring>> groups;
    const size_t count = std::min(sources.size(), targetDirectories.size());
    for (size_t i = 0; i < count; ++i)
    {
        groups[targetDirectories[i]].push_back(sources[i]);
    }
    return groups;
}

// ---------------------------------------------------------------------------
// 逐级创建目录（"子目录\文件" 这种剪贴板清单项要用）
//
// 用 SHCreateDirectoryEx 一步到位：它会把中间缺的层级都建出来，
// 已经存在也返回成功（ERROR_ALREADY_EXISTS），不用自己切段循环。
// ---------------------------------------------------------------------------
static bool CreateDirectoriesRecursive(const std::wstring& directory)
{
    if (directory.empty())
    {
        return false;
    }

    const DWORD result = static_cast<DWORD>(
        ::SHCreateDirectoryExW(nullptr, pathutil::MakeLongPath(directory).c_str(), nullptr));

    return result == ERROR_SUCCESS || result == ERROR_FILE_EXISTS || result == ERROR_ALREADY_EXISTS;
}

// ---------------------------------------------------------------------------
// 给"清单里的相对路径"算一个不重名的目标全路径
//
//   directory    目标目录
//   relativeName 清单里的相对路径（可能带 "子目录\文件"，已清过非法字符）
//   isFolder     是不是目录项（决定" - 副本"加在扩展名前还是末尾）
//
// 规则和资源管理器一致：重名就 "名字 - 副本"、"名字 - 副本 (2)"……
// 只有最后一段参与防重名，中间目录照原样复用（同一个压缩/远程文件夹里的
// 多个文件不该各自生成一套目录）。
// ---------------------------------------------------------------------------
static std::wstring MakeUniqueTargetPath(const std::wstring& directory,
                                         const std::wstring& relativeName,
                                         bool isFolder)
{
    if (directory.empty() || relativeName.empty())
    {
        return std::wstring();
    }

    // 拆出"中间目录"和"最后一段"
    std::wstring folderPart;    // 以反斜杠结尾；没有中间目录就是空
    std::wstring leafName = relativeName;

    const size_t lastSlash = relativeName.find_last_of(L'\\');
    if (lastSlash != std::wstring::npos)
    {
        folderPart = relativeName.substr(0, lastSlash + 1);
        leafName   = relativeName.substr(lastSlash + 1);
    }

    if (leafName.empty())
    {
        return std::wstring();
    }

    // 拆扩展名（"." 在开头的不算扩展名，和系统规则一致）
    std::wstring baseName = leafName;
    std::wstring extension;

    if (!isFolder)
    {
        const size_t lastDot = leafName.find_last_of(L'.');
        if (lastDot != std::wstring::npos && lastDot > 0)
        {
            baseName  = leafName.substr(0, lastDot);
            extension = leafName.substr(lastDot);
        }
    }

    // 先试原名：不存在就直接用
    const std::wstring firstChoice = JoinDirectoryFile(directory, relativeName);

    if (::GetFileAttributesW(pathutil::MakeLongPath(firstChoice).c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        return firstChoice;
    }

    // 同名存在：按 " - 副本" 往后排（最多试 1000 次，和 shellops::MakeCopyName 一致）
    for (int index = 1; index <= 1000; ++index)
    {
        std::wstring candidateName;

        if (index == 1)
        {
            candidateName = baseName + L" - 副本" + extension;
        }
        else
        {
            candidateName = baseName + L" - 副本 (" + std::to_wstring(index) + L")" + extension;
        }

        const std::wstring candidate =
            JoinDirectoryFile(directory, folderPart + candidateName);

        if (::GetFileAttributesW(pathutil::MakeLongPath(candidate).c_str()) == INVALID_FILE_ATTRIBUTES)
        {
            return candidate;
        }
    }

    // 一千个副本都撞上了（基本不可能）：返回空，让调用方记为失败，别乱覆盖
    return std::wstring();
}

// ---------------------------------------------------------------------------
// 从回收站还原若干项（按原路径匹配）
//
// 回收站里的每一项都有 System.Recycle.DeletedFrom 属性（它原来在哪个目录），
// 配合项的名字就能还原出完整原路径。匹配上就 MoveItem 搬回原目录。
//
// 这个属性键在 SDK 的 propkey.h 里没有定义（只在系统属性系统里登记），
// 所以运行时用 PSGetPropertyKeyFromName 按名字取，取不到就当成"不支持还原"。
//
// 找不到（用户清空过回收站、或者在同一目录里又删过同名文件）就什么都不做，
// 调用方刷新一下列表即可。
// ---------------------------------------------------------------------------
static PROPERTYKEY RecycleDeletedFromKey()
{
    static PROPERTYKEY key;
    static bool        resolved = false;

    if (!resolved)
    {
        ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);   // 已初始化过也无所谓
        ::PSGetPropertyKeyFromName(L"System.Recycle.DeletedFrom", &key);
        resolved = true;
    }

    return key;
}

// 只数回收站全部条目数，不读还原属性、不做匹配；失败返回 -1。
// 供需求八判断条目是否超阈值：跳转分支后台纯计数用，比自动还原轻。
static long long CountRecycleBinItems()
{
    IShellItem* binItem = nullptr;
    HRESULT hr = ::SHGetKnownFolderItem(FOLDERID_RecycleBinFolder, KF_FLAG_DEFAULT, nullptr,
                                        IID_IShellItem, reinterpret_cast<void**>(&binItem));
    if (FAILED(hr) || binItem == nullptr)
    {
        return -1;
    }

    IShellFolder* binFolder = nullptr;
    hr = binItem->BindToHandler(nullptr, BHID_SFObject, IID_IShellFolder,
                                reinterpret_cast<void**>(&binFolder));
    binItem->Release();
    if (FAILED(hr) || binFolder == nullptr)
    {
        return -1;
    }

    IEnumIDList* idList = nullptr;
    hr = binFolder->EnumObjects(nullptr, SHCONTF_FOLDERS | SHCONTF_NONFOLDERS, &idList);
    if (FAILED(hr) || idList == nullptr)
    {
        binFolder->Release();
        return -1;
    }

    long long count = 0;
    LPITEMIDLIST child = nullptr;
    while (idList->Next(1, &child, nullptr) == S_OK)
    {
        ++count;
        ::CoTaskMemFree(child);
    }
    idList->Release();
    binFolder->Release();
    return count;
}

static HRESULT RestoreDeletedFromRecycleBin(const std::vector<std::wstring>& originalPaths,
                                             HWND owner, long long* outEnumCount)
{
    if (originalPaths.empty())
    {
        return E_INVALIDARG;
    }

    // 没数到时保持 -1；下面枚举成功后再回填真实条目数
    if (outEnumCount != nullptr)
    {
        *outEnumCount = -1;
    }

    const auto t0 = std::chrono::steady_clock::now();

    // ---- 1. 拿回收站这个虚拟文件夹 ----
    IShellItem* binItem = nullptr;
    HRESULT     hr      = ::SHGetKnownFolderItem(FOLDERID_RecycleBinFolder, KF_FLAG_DEFAULT, nullptr,
                                                 IID_IShellItem, reinterpret_cast<void**>(&binItem));
    if (FAILED(hr) || binItem == nullptr)
    {
        Logger::Warn(L"打开回收站失败：" + Logger::FormatHresult(hr));
        return hr;
    }

    IShellFolder* binFolder = nullptr;
    hr = binItem->BindToHandler(nullptr, BHID_SFObject, IID_IShellFolder,
                                reinterpret_cast<void**>(&binFolder));
    binItem->Release();

    if (FAILED(hr) || binFolder == nullptr)
    {
        Logger::Warn(L"取回收站文件夹失败：" + Logger::FormatHresult(hr));
        return hr;
    }
    const auto tBind = std::chrono::steady_clock::now();

    IEnumIDList* idList  = nullptr;
    BOOL         matched = FALSE;
    hr = binFolder->EnumObjects(owner, SHCONTF_FOLDERS | SHCONTF_NONFOLDERS, &idList);
    const auto tEnum = std::chrono::steady_clock::now();

    IFileOperation* operation = nullptr;
    if (SUCCEEDED(hr))
    {
        hr = ::CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL,
                                IID_IFileOperation, reinterpret_cast<void**>(&operation));
    }

    long long enumCount  = 0;   // 回收站枚举到的总条目数
    long long matchCount = 0;   // 本次命中要还原的条目数

    if (SUCCEEDED(hr) && operation != nullptr)
    {
        operation->SetOwnerWindow(owner);
        // 撞名时交给原生冲突框（替换 / 跳过 / 比较后保留两者），不自动确认、不隐藏错误 UI
        operation->SetOperationFlags(FOF_ALLOWUNDO);

        LPITEMIDLIST child = nullptr;
        while (idList->Next(1, &child, nullptr) == S_OK)
        {
            ++enumCount;
            IShellItem2* item = nullptr;
            if (SUCCEEDED(::SHCreateItemWithParent(nullptr, binFolder, child,
                                                   IID_IShellItem2, reinterpret_cast<void**>(&item))))
            {
                LPWSTR deletedFrom = nullptr;

                if (SUCCEEDED(item->GetString(RecycleDeletedFromKey(), &deletedFrom)) && deletedFrom != nullptr)
                {
                    LPWSTR displayName = nullptr;

                    if (SUCCEEDED(item->GetDisplayName(SIGDN_PARENTRELATIVE, &displayName)) &&
                        displayName != nullptr)
                    {
                        const std::wstring origin = JoinDirectoryFile(deletedFrom, displayName);

                        auto found = std::find_if(originalPaths.begin(), originalPaths.end(),
                                                  [&origin](const std::wstring& path)
                                                  {
                                                      return _wcsicmp(path.c_str(), origin.c_str()) == 0;
                                                  });

                        if (found != originalPaths.end())
                        {
                            // 目标目录要包成 IShellItem，IFileOperation 只认这个
                            IShellItem* destination = nullptr;

                            if (SUCCEEDED(::SHCreateItemFromParsingName(deletedFrom, nullptr,
                                                                        IID_IShellItem,
                                                                        reinterpret_cast<void**>(&destination))) &&
                                destination != nullptr)
                            {
                                // 搬回原目录 = 还原
                                operation->MoveItem(item, destination, nullptr, nullptr);
                                destination->Release();
                                matched = TRUE;
                                ++matchCount;
                            }
                        }

                        ::CoTaskMemFree(displayName);
                    }

                    ::CoTaskMemFree(deletedFrom);
                }

                item->Release();
            }

            ::CoTaskMemFree(child);
        }

        const auto tScan = std::chrono::steady_clock::now();

        auto elapsedMs = [](const std::chrono::steady_clock::time_point& a,
                             const std::chrono::steady_clock::time_point& b)
        {
            return std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count());
        };

        if (matched)
        {
            const auto tPerform0 = std::chrono::steady_clock::now();
            hr = operation->PerformOperations();
            const auto tPerform = std::chrono::steady_clock::now();
            Logger::Info(L"撤销删除：已从回收站还原，HRESULT=" + Logger::FormatHresult(hr));
            Logger::Info(L"[撤销计时] 绑定=" + elapsedMs(t0, tBind) + L"ms 枚举=" + elapsedMs(tBind, tEnum) +
                         L"ms 扫 " + std::to_wstring(enumCount) + L" 项 命中=" +
                         std::to_wstring(matchCount) + L" 扫描=" + elapsedMs(tEnum, tScan) +
                         L"ms Perform=" + elapsedMs(tPerform0, tPerform) + L"ms 总=" +
                         elapsedMs(t0, tPerform) + L"ms");
        }
        else
        {
            Logger::Warn(L"撤销删除：回收站里找不到这些项（可能已被清空）");
            Logger::Info(L"[撤销计时] 绑定=" + elapsedMs(t0, tBind) + L"ms 枚举=" + elapsedMs(tBind, tEnum) +
                         L"ms 扫 " + std::to_wstring(enumCount) + L" 项 未命中 扫描=" +
                         elapsedMs(tEnum, tScan) + L"ms 总=" + elapsedMs(t0, tScan) + L"ms");
        }

        // 回填本次遍历数到的全部条目数（还原前口径），供阈值判断
        if (outEnumCount != nullptr)
        {
            *outEnumCount = enumCount;
        }

        operation->Release();
    }

    if (idList != nullptr)
    {
        idList->Release();
    }
    binFolder->Release();

    return hr;
}

// ---------------------------------------------------------------------------
// 撤销栈的维护（栈本身在 core::UndoStack，这里只做转发）
// ---------------------------------------------------------------------------
void MainWindow::PushUndoRecord(const UndoRecord& record)
{
    m_undo.Push(record);
}

void MainWindow::ClearUndoHistory()
{
    m_undo.Clear();
}

// ---------------------------------------------------------------------------
// 后台作业撤销占位
//
// 发起时先在撤销栈占一条"进行中"记录（pending=true）；作业成功回传后由
// CompletePendingUndo 回填真实路径、解除 pending；失败 / 取消由 DropPendingUndo 摘掉。
// 这样菜单能按发起顺序看到这条，没跑完就置灰，而不是跑完全程才冒出来。
// ---------------------------------------------------------------------------
void MainWindow::PushPendingUndo(const FileOperationJob& job)
{
    // 永久删除：绕过回收站，没法还原，不占撤销位
    if (job.kind == FileOperationKind::Delete && job.permanent)
    {
        return;
    }

    // 拖放建快捷方式：没有源路径、也不回传副本结果，按原口径不进撤销栈
    if (job.sourcePaths.empty() && !job.virtualPaste)
    {
        return;
    }

    UndoRecord record;
    record.jobId      = job.id;
    record.pending    = true;
    record.beforePaths = job.sourcePaths;

    switch (job.kind)
    {
    case FileOperationKind::Delete: record.kind = UndoKind::Delete; break;
    case FileOperationKind::Move:  record.kind = UndoKind::Move;   break;
    case FileOperationKind::Copy:  record.kind = UndoKind::Copy;    break;
    default: return;
    }

    m_undo.Push(record);
}

void MainWindow::CompletePendingUndo(int jobId, const std::vector<std::wstring>& afterPaths)
{
    UndoRecord* record = m_undo.FindUndoByJobId(jobId);
    if (record == nullptr)
    {
        return;
    }

    // 删除按原路径从回收站还原，撤销只用 beforePaths（占位时已填），本来就没有 afterPaths；
    // 复制 / 移动一项结果都没记下来才不留假撤销，直接摘掉。
    const bool hasResult = !afterPaths.empty() || record->kind == UndoKind::Delete;
    if (!hasResult)
    {
        m_undo.RemoveUndoByJobId(jobId);
        return;
    }

    record->afterPaths = afterPaths;
    record->pending    = false;
}

void MainWindow::DropPendingUndo(int jobId)
{
    m_undo.RemoveUndoByJobId(jobId);
}

// 状态栏临时提示：写一句提示，几秒后由定时器自动恢复成"N 个项目"计数
void MainWindow::ShowStatusHint(const std::wstring& text)
{
    if (m_hStatusBar == nullptr)
    {
        return;
    }

    // 记下提示文案，挡住 UpdateStatusBar 在定时器触发前把它盖掉
    m_lastStatusText = text;
    ::SendMessageW(m_hStatusBar, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(text.c_str()));

    ::KillTimer(m_hWnd, kStatusHintTimerId);
    ::SetTimer(m_hWnd, kStatusHintTimerId, kStatusHintDelayMs, nullptr);
}


// 判断一条路径在磁盘上是否还在（文件、文件夹都算存在）；找不到返回 false。
static bool UndoSourceExists(const std::wstring& path)
{
    if (path.empty()) return false;
    const DWORD attr = ::GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES;
}

// 从一批路径里筛出磁盘上仍存在的；缺失的逐条写日志。返回存在项（保持原顺序）。
// missingLog：缺失条目的日志前缀（末尾不带路径，函数自动拼上路径）。
static std::vector<std::wstring> FilterExistingPaths(
    const std::vector<std::wstring>& paths, const std::wstring& missingLog)
{
    std::vector<std::wstring> alive;
    for (const std::wstring& p : paths)
    {
        if (UndoSourceExists(p))
        {
            alive.push_back(p);
        }
        else
        {
            Logger::Info(missingLog + p);
        }
    }
    return alive;
}

// 配对过滤：source 仍存在的保留对应 (source, paired)；source 缺失的跳过写日志。
// 用于移动 / 改名这类"源路径 + 配对目标"平行的撤销 / 重做分支。
static void FilterExistingPairs(
    const std::vector<std::wstring>& sources,
    const std::vector<std::wstring>& paired,
    std::vector<std::wstring>& aliveSources,
    std::vector<std::wstring>& alivePaired,
    const std::wstring& missingLog)
{
    const size_t count = std::min(sources.size(), paired.size());
    for (size_t i = 0; i < count; ++i)
    {
        if (UndoSourceExists(sources[i]))
        {
            aliveSources.push_back(sources[i]);
            alivePaired.push_back(paired[i]);
        }
        else
        {
            Logger::Info(missingLog + sources[i]);
        }
    }
}

// ---------------------------------------------------------------------------
// 后台线程里执行一条撤销记录（不碰界面控件，只调 Shell / 文件 API）。
// 移动按目标目录分组批量；删除整批；批量改名走两段式。返回整批成败。
// ---------------------------------------------------------------------------
HRESULT MainWindow::ExecuteUndoRecord(const UndoRecord& record, HWND owner,
                                     long long* outRecycleCount, bool* outAllMissing)
{
    HRESULT lastHr = S_OK;

    // 非删除撤销没有回收站条目数，先置 -1；删除分支遍历成功后回填
    if (outRecycleCount != nullptr)
    {
        *outRecycleCount = -1;
    }
    // 默认存在可执行项；只有下面各分支筛完一个都不剩时，才置 true
    if (outAllMissing != nullptr)
    {
        *outAllMissing = false;
    }

    switch (record.kind)
    {
    case UndoKind::Create:
    case UndoKind::Copy:
    {
        // 先筛掉已经不存在的副本：它们当初是"多出来的项"，现在已经没了，
        // 等于这步撤销的目的已经达到，不必再删；仍在的项整批删进回收站。
        std::vector<std::wstring> targets =
            FilterExistingPaths(record.afterPaths, L"撤销：副本已不存在，跳过：");
        if (outAllMissing != nullptr)
        {
            *outAllMissing = targets.empty();
        }
        if (!targets.empty())
        {
            lastHr = shellops::DeleteItems(targets, owner);
        }
        break;
    }

    case UndoKind::Move:
    {
        // 从目标目录搬回原目录：目标 = 各 beforePaths 的父目录，按目标分组批量。
        // 源（afterPaths）已经不在的配对跳过：搬不回去，等于这步撤销的目的已达到。
        std::vector<std::wstring> pairedTargets;
        const size_t count = std::min(record.afterPaths.size(), record.beforePaths.size());
        for (size_t i = 0; i < count; ++i)
        {
            pairedTargets.push_back(NavigationHistory::ParentPath(record.beforePaths[i]));
        }

        std::vector<std::wstring> sources;
        std::vector<std::wstring> targets;
        FilterExistingPairs(record.afterPaths, pairedTargets, sources, targets,
                            L"撤销：移动源已不存在，跳过：");

        if (outAllMissing != nullptr)
        {
            *outAllMissing = sources.empty();
        }

        const auto groups = GroupByTargetDirectory(sources, targets);
        for (const auto& entry : groups)
        {
            HRESULT hr = shellops::MoveItems(entry.second, entry.first, owner);
            if (FAILED(hr))
            {
                lastHr = hr;
            }
        }
        break;
    }

    case UndoKind::Rename:
    {
        if (record.batchRename)
        {
            // 批量改名：两段式互换名字；失败项内部尽力回退，返回的失败数只记日志，不算整批失败
            std::vector<std::wstring> oldNames(record.beforePaths.size());
            for (size_t i = 0; i < record.beforePaths.size(); ++i)
            {
                oldNames[i] = FileNameOf(record.beforePaths[i]);
            }
            RenameManyTwoStage(record.afterPaths, oldNames);
            lastHr = S_OK;
            break;
        }

        std::vector<std::wstring> aliveAfter;
        std::vector<std::wstring> aliveBefore;
        FilterExistingPairs(record.afterPaths, record.beforePaths, aliveAfter, aliveBefore,
                            L"撤销：重命名源已不存在，跳过：");
        for (size_t i = 0; i < aliveAfter.size(); ++i)
        {
            HRESULT hr = shellops::RenameItem(aliveAfter[i],
                                              FileNameOf(aliveBefore[i]), owner);
            if (FAILED(hr))
            {
                lastHr = hr;
            }
        }
        if (outAllMissing != nullptr)
        {
            *outAllMissing = aliveAfter.empty();
        }
        break;
    }

    case UndoKind::Delete:
        lastHr = RestoreDeletedFromRecycleBin(record.beforePaths, owner, outRecycleCount);
        break;

    default:
        return E_NOTIMPL;
    }

    return lastHr;
}

// 后台线程里执行一条重做记录，口径和撤销对称。
HRESULT MainWindow::ExecuteRedoRecord(const UndoRecord& record, HWND owner, bool* outAllMissing)
{
    HRESULT lastHr = S_OK;

    // 默认存在可执行项；只有下面各分支筛完一个都不剩时，才置 true
    if (outAllMissing != nullptr)
    {
        *outAllMissing = false;
    }

    switch (record.kind)
    {
    case UndoKind::Rename:
    {
        if (record.batchRename)
        {
            std::vector<std::wstring> newNames(record.afterPaths.size());
            for (size_t i = 0; i < record.afterPaths.size(); ++i)
            {
                newNames[i] = FileNameOf(record.afterPaths[i]);
            }
            RenameManyTwoStage(record.beforePaths, newNames);
            lastHr = S_OK;
            break;
        }

        // 重做源 = beforePaths；源缺失的项跳过，改不回去等于这步重做的目的已达到。
        std::vector<std::wstring> aliveBefore;
        std::vector<std::wstring> aliveAfter;
        FilterExistingPairs(record.beforePaths, record.afterPaths, aliveBefore, aliveAfter,
                            L"重做：重命名源已不存在，跳过：");
        for (size_t i = 0; i < aliveBefore.size(); ++i)
        {
            HRESULT hr = shellops::RenameItem(aliveBefore[i],
                                              FileNameOf(aliveAfter[i]), owner);
            if (FAILED(hr))
            {
                lastHr = hr;
            }
        }
        if (outAllMissing != nullptr)
        {
            *outAllMissing = aliveBefore.empty();
        }
        break;
    }

    case UndoKind::Move:
    {
        // 再搬到 afterPaths 所在目录：按目标目录分组批量；重做源 = beforePaths。
        std::vector<std::wstring> pairedTargets;
        const size_t count = std::min(record.afterPaths.size(), record.beforePaths.size());
        for (size_t i = 0; i < count; ++i)
        {
            pairedTargets.push_back(NavigationHistory::ParentPath(record.afterPaths[i]));
        }

        std::vector<std::wstring> sources;
        std::vector<std::wstring> targets;
        FilterExistingPairs(record.beforePaths, pairedTargets, sources, targets,
                            L"重做：移动源已不存在，跳过：");
        if (outAllMissing != nullptr)
        {
            *outAllMissing = sources.empty();
        }

        const auto groups = GroupByTargetDirectory(sources, targets);
        for (const auto& entry : groups)
        {
            HRESULT hr = shellops::MoveItems(entry.second, entry.first, owner);
            if (FAILED(hr))
            {
                lastHr = hr;
            }
        }
        break;
    }

    case UndoKind::Copy:
    {
        // 再复制到 afterPaths 所在目录：按目标目录分组批量；重做源 = beforePaths。
        std::vector<std::wstring> pairedTargets;
        const size_t count = std::min(record.afterPaths.size(), record.beforePaths.size());
        for (size_t i = 0; i < count; ++i)
        {
            pairedTargets.push_back(NavigationHistory::ParentPath(record.afterPaths[i]));
        }

        std::vector<std::wstring> sources;
        std::vector<std::wstring> targets;
        FilterExistingPairs(record.beforePaths, pairedTargets, sources, targets,
                            L"重做：复制源已不存在，跳过：");
        if (outAllMissing != nullptr)
        {
            *outAllMissing = sources.empty();
        }

        const auto groups = GroupByTargetDirectory(sources, targets);
        for (const auto& entry : groups)
        {
            HRESULT hr = shellops::CopyItems(entry.second, entry.first, owner, nullptr);
            if (FAILED(hr))
            {
                lastHr = hr;
            }
        }
        break;
    }

    case UndoKind::Delete:
        // 再删回回收站，整批一次
        if (!record.beforePaths.empty())
        {
            lastHr = shellops::DeleteItems(record.beforePaths, owner);
        }
        break;

    default:
        return E_NOTIMPL;
    }

    return lastHr;
}

void MainWindow::PerformUndo(bool fromKeyboard)
{
    if (!m_undo.CanUndo())
    {
        Logger::Info(L"撤销：没有可撤销的步骤");
        return;
    }

    const UndoRecord* topUndo = m_undo.TopUndo();

    // 栈顶那步还在后台跑：整条锁住（不跳过它去撤更早的，免得顺序对不上），
    // 状态栏提示一句，不弹框。
    if (topUndo->pending)
    {
        ShowStatusHint(L"操作尚未完成，暂不能撤销");
        Logger::Info(L"撤销：栈顶操作进行中，先不执行");
        return;
    }

    // 批量重命名：只能在右键菜单里撤，Ctrl+Z 不响应（用户拍板）。
    // 这里是"整条不执行"，不是"跳过这条去撤上一条"——跳过去会让撤销和用户看到的
    // 操作顺序对不上，太容易误删。
    if (fromKeyboard && topUndo->batchRename)
    {
        Logger::Info(L"撤销：批量重命名不支持 Ctrl+Z，请用右键菜单里的「撤销 批量重命名」");
        return;
    }

    // 取记录副本，起后台撤销作业；栈上那条先占位标 pending，回传成功才移栈压 redo。
    const UndoRecord record = *topUndo;

    auto job = std::make_shared<FileOperationJob>();
    job->direction = FileOperationJob::JobDirection::Undo;
    job->record    = record;

    HWND owner = m_hWnd;

    // 需求八：删除撤销处于跳转分支（A=1）时，不跑自动还原——导航到本程序自己的
    // 回收站视图，计数放后台慢慢扫、扫完回主线程翻分支；当前步在作业收尾时消耗。
    // 其余类型 / 自动撤销分支照旧走 ExecuteUndoRecord。
    const bool jumpToBin = (record.kind == UndoKind::Delete) && (m_recycleBranch == 1);
    job->recycleJump = jumpToBin;

    if (jumpToBin)
    {
        StartFileOperation(job, [job, owner]() -> HRESULT
        {
            // 后台线程不能直接碰界面：PostMessage 回主线程，由主线程打开（或复用
            // 已有的）回收站标签。新标签先切壳、后台再枚举条目，不在当前标签里
            // 阻塞导航；已有回收站标签则激活它，不重复开。
            if (!::PostMessageW(owner, ui::kShellWindowOpenBinTabMessage, 0, 0))
            {
                Logger::Warn(L"撤销跳转：PostMessage 打开回收站标签失败");
            }

            // 后台纯枚举回收站条目数；失败保持 -1，收尾时保守停留跳转分支
            job->recycleCount = CountRecycleBinItems();
            return S_OK;
        });
    }
    else
    {
        StartFileOperation(job, [this, job, record, owner]() -> HRESULT
        {
            return ExecuteUndoRecord(record, owner, &job->recycleCount, &job->allSourceMissing);
        });
    }
}

// ---------------------------------------------------------------------------
// 恢复（重做）：把撤销过的那一步再正向做一遍
//
// 每类操作"正向"怎么做，和它撤销正好相反：
//   重命名 → 改成 afterPaths 里的新名字
//   移动   → 搬到 afterPaths 所在的目录
//   复制   → 复制到 afterPaths 所在的目录
//   删除   → 再删一次
//   （新建没有重做：撤销时原有的文件内容已经进回收站，重做不出同一个文件）
// ---------------------------------------------------------------------------
void MainWindow::PerformRedo(bool fromKeyboard)
{
    if (!m_undo.CanRedo())
    {
        Logger::Info(L"恢复：没有可恢复的步骤");
        return;
    }

    const UndoRecord* topRedo = m_undo.TopRedo();

    // 和撤销对称：栈顶那步还在跑就整条锁住，状态栏提示一句
    if (topRedo->pending)
    {
        ShowStatusHint(L"操作尚未完成，暂不能恢复");
        Logger::Info(L"恢复：栈顶操作进行中，先不执行");
        return;
    }

    // 和撤销对称：批量重命名的重做也只能走右键菜单，Ctrl+Y 不碰它
    if (fromKeyboard && topRedo->batchRename)
    {
        Logger::Info(L"恢复：批量重命名不支持 Ctrl+Y，请用右键菜单里的「恢复 批量重命名」");
        return;
    }

    // 取记录副本，起后台重做作业；栈上那条先占位标 pending，回传成功才压回 undo。
    const UndoRecord record = *topRedo;

    auto job = std::make_shared<FileOperationJob>();
    job->direction = FileOperationJob::JobDirection::Redo;
    job->record    = record;

    HWND owner = m_hWnd;
    StartFileOperation(job, [this, job, record, owner]() -> HRESULT
    {
        return ExecuteRedoRecord(record, owner, &job->allSourceMissing);
    });
}

// ---------------------------------------------------------------------------
// 批量改名的撤销 / 重做：两段式批量改名
//
//   fromPaths 里的项 → 各自先挪到同目录下的临时名 → 再改成 toNames 里的名字
//
// 为什么要两段：批量改名经常出现 a→b、b→a 这种互换，直接改会撞上"目标名已存在"。
// 为什么不走 shellops::RenameItem：那个每项起一次 IFileOperation，几十上百项太慢，
// 而且撤销批量改名不需要进回收站。
// 失败项尽量回退到"改之前的名字"，实在回不去就留在临时名上（日志里有记录，文件不会丢）。
// ---------------------------------------------------------------------------
int MainWindow::RenameManyTwoStage(const std::vector<std::wstring>& fromPaths,
                                   const std::vector<std::wstring>& toNames)
{
    const size_t count = std::min(fromPaths.size(), toNames.size());

    if (count == 0)
    {
        return 0;
    }

    std::vector<std::wstring> tempPaths(count, std::wstring());
    const ULONGLONG tick = ::GetTickCount64();
    int failures = 0;

    // 第一段：原名 → 临时名（temp 带下标 + tick，同一个目录里不会撞；只保留扩展名）
    for (size_t i = 0; i < count; ++i)
    {
        const std::wstring parent = NavigationHistory::ParentPath(fromPaths[i]);
        const std::wstring name   = FileNameOf(fromPaths[i]);

        std::wstring extension;
        const size_t dot = name.find_last_of(L'.');
        if (dot != std::wstring::npos && dot + 1 < name.size())
        {
            extension = name.substr(dot);   // 含那个点
        }

        const std::wstring temp = JoinDirectoryFile(
            parent,
            L"~urex_" + std::to_wstring(i) + L"_" + std::to_wstring(tick % 100000) + extension);

        if (::MoveFileExW(pathutil::MakeLongPath(fromPaths[i]).c_str(),
                          pathutil::MakeLongPath(temp).c_str(), 0))
        {
            tempPaths[i] = temp;
        }
        else
        {
            ++failures;   // 这一项没挪走，第二段跳过它
        }
    }

    // 第二段：临时名 → 目标名；失败就尽量挪回原名，别留一个 ~urex_ 名字
    for (size_t i = 0; i < count; ++i)
    {
        if (tempPaths[i].empty())
        {
            continue;
        }

        const std::wstring target =
            JoinDirectoryFile(NavigationHistory::ParentPath(fromPaths[i]), toNames[i]);

        if (::MoveFileExW(pathutil::MakeLongPath(tempPaths[i]).c_str(), pathutil::MakeLongPath(target).c_str(), 0))
        {
            continue;
        }

        ++failures;

        if (!::MoveFileExW(pathutil::MakeLongPath(tempPaths[i]).c_str(),
                           pathutil::MakeLongPath(fromPaths[i]).c_str(), 0))
        {
            Logger::Warn(L"批量改名撤销/重做失败，文件停在临时名：" + tempPaths[i]);
        }
    }

    return failures;
}

// ============================================================================
// 自绘菜单项的绘制（开关打开后「打开方式」「新建」子菜单里的每一行都走这里）
//
// 和系统菜单保持一致的观感：
//   选中行 → 系统高亮色底 + 高亮字色
//   普通行 → 菜单底色 + 菜单字色
//   左侧固定 16px 图标位，没有图标就留空（图标都是提前缓存好的，这里不取）
// ============================================================================

// ---------------------------------------------------------------------------
// 弹一个"多项目属性"窗口（系统的「多个项目属性」对话框）
//
// 系统的做法是：把选中的多个对象装进一个 IDataObject，再交给
// SHMultiFileProperties() 弹出合并后的属性窗口（顶部会显示"N 个文件"、
// 有"计算大小"按钮、第二页能改只读/隐藏这些公共属性）。
//
// 这里照做：先把每个路径解析成 PIDL，再用同一父目录的 PIDL 组一个
// IDataObject。解析失败（比如虚拟项）就直接返回 false，交给调用方兜底。
// ---------------------------------------------------------------------------
static bool ShowMultiPropertiesForPaths(const std::vector<std::wstring>& paths)
{
    if (paths.size() < 2)
    {
        return false;
    }

    // ---- 1. 取第一个文件的父目录 PIDL（多选都在同一个目录里）----
    std::wstring parentPath = paths.front();
    {
        size_t slash = parentPath.find_last_of(L"\\/");
        if (slash == std::wstring::npos)
        {
            return false;
        }
        parentPath = parentPath.substr(0, slash);
        if (parentPath.size() == 2 && parentPath[1] == L':')
        {
            parentPath += L"\\";        // "C:" 要补成 "C:\"
        }
    }

    PIDLIST_ABSOLUTE folderPidl = nullptr;
    if (FAILED(::SHParseDisplayName(parentPath.c_str(), nullptr, &folderPidl, 0, nullptr)) ||
        folderPidl == nullptr)
    {
        return false;
    }

    // ---- 2. 每个文件解析成完整 PIDL，只取最后一段（相对父目录的子项 ID）----
    std::vector<PIDLIST_ABSOLUTE> fullPidls;        // 负责释放
    std::vector<PCUITEMID_CHILD>  children;         // 传给 SHCreateDataObject

    for (const std::wstring& path : paths)
    {
        PIDLIST_ABSOLUTE fullPidl = nullptr;
        if (SUCCEEDED(::SHParseDisplayName(path.c_str(), nullptr, &fullPidl, 0, nullptr)) &&
            fullPidl != nullptr)
        {
            fullPidls.push_back(fullPidl);
            children.push_back(::ILFindLastID(fullPidl));
        }
    }

    IDataObject* dataObject = nullptr;
    HRESULT      hr         = E_FAIL;

    if (children.size() >= 2)
    {
        hr = ::SHCreateDataObject(folderPidl,
                                  static_cast<UINT>(children.size()),
                                  children.data(),
                                  nullptr,
                                  IID_IDataObject,
                                  reinterpret_cast<void**>(&dataObject));
    }

    if (SUCCEEDED(hr) && dataObject != nullptr)
    {
        ::SHMultiFileProperties(dataObject, 0);      // 模态，用户关掉才返回
        dataObject->Release();
    }

    for (PIDLIST_ABSOLUTE pidl : fullPidls)
    {
        ::CoTaskMemFree(pidl);
    }
    ::CoTaskMemFree(folderPidl);

    return SUCCEEDED(hr);
}

// ---------------------------------------------------------------------------
// 按一组绝对 PIDL 字节弹系统「多项目属性」窗口（回收站等虚拟命名空间专用）
//
// 回收站项没有可解析的磁盘路径，没法走 SHParseDisplayName；这里直接复用拖拽 / 剪贴板
// 那套「PIDL 字节 → 带 Shell IDList Array 的 IDataObject」封装，再交给
// SHMultiFileProperties 弹出合并属性窗。造不出对象就返回 false，交给调用方兜底。
// ---------------------------------------------------------------------------
static bool ShowMultiPropertiesForPidls(
    const std::vector<std::vector<unsigned char>>& pidlBytes)
{
    if (pidlBytes.size() < 2)
    {
        return false;
    }

    IDataObject* dataObject = nullptr;
    if (!shell::CreateShellDataObjectFromPidlBytes(pidlBytes, &dataObject) ||
        dataObject == nullptr)
    {
        return false;
    }

    ::SHMultiFileProperties(dataObject, 0);   // 模态，用户关掉才返回
    dataObject->Release();
    return true;
}

void MainWindow::ShowPropertiesForSelection()
{
    const std::vector<std::wstring> selected = m_fileListView.GetSelectedPaths();

    // 回收站：项是虚拟命名空间，拿不到磁盘路径，按枚举时存下的绝对 PIDL 定位。
    // 单选直调原生属性窗；多选按 PIDL 组壳对象弹系统「多项目属性」；空白区属性给回收站根。
    if (IsRecycleBinPath())
    {
        const std::vector<std::vector<unsigned char>> pidls =
            m_fileListView.GetSelectedPidlBytes();

        if (pidls.size() == 1)
        {
            ShowPropertiesByPidl(pidls.front());
            return;
        }
        if (pidls.size() >= 2)
        {
            ShowMultiPropertiesForPidls(pidls);
            return;
        }

        ShowPropertiesForPath(m_history.Current());
        return;
    }

    // ---- 普通目录：多选弹系统的「多个项目属性」窗口（和资源管理器一样）----
    if (selected.size() >= 2 && ShowMultiPropertiesForPaths(selected))
    {
        return;
    }

    // ---- 单选 / 没选中：显示一个对象的属性（没选中就是当前目录）----
    const std::wstring target = selected.empty() ? m_history.Current() : selected.front();
    ShowPropertiesForPath(target);
}

// ---------------------------------------------------------------------------
// 按指定路径弹系统的「属性」窗口
// （列表里选中一项、左栏右键某个节点，都走这里，保证和资源管理器一样是原生属性窗）
// ---------------------------------------------------------------------------
void MainWindow::ShowPropertiesForPath(const std::wstring& path)
{
    if (path.empty())
    {
        return;
    }

    SHELLEXECUTEINFOW info = {};
    info.cbSize = sizeof(info);
    info.fMask  = SEE_MASK_INVOKEIDLIST;   // 走 shell 的"属性"动词，弹系统原生属性窗口
    info.lpVerb = L"properties";
    info.lpFile = path.c_str();
    info.nShow  = SW_SHOW;
    info.hwnd   = m_hWnd;

    if (!::ShellExecuteExW(&info))
    {
        Logger::Warn(L"打开属性窗口失败：" + path);
    }
}

// ---------------------------------------------------------------------------
// 按绝对 PIDL 弹系统的「属性」窗口
//
// 回收站等虚拟项拿不到磁盘路径（SIGDN_FILESYSPATH 取不到 $R 路径），
// 只能用枚举时存下的绝对 PIDL 定位；动词同样走 Shell 原生的 properties。
// ---------------------------------------------------------------------------
void MainWindow::ShowPropertiesByPidl(const std::vector<unsigned char>& pidlBytes)
{
    if (pidlBytes.size() < sizeof(USHORT) * 2)
    {
        return;
    }

    PCIDLIST_ABSOLUTE pidl =
        reinterpret_cast<PCIDLIST_ABSOLUTE>(const_cast<unsigned char*>(pidlBytes.data()));

    SHELLEXECUTEINFOW info = {};
    info.cbSize = sizeof(info);
    // SEE_MASK_IDLIST(0x4) | SEE_MASK_INVOKEIDLIST(0xC)：用 lpIDList 定位目标项
    info.fMask   = 0x00000004 | 0x0000000C;
    info.lpVerb  = L"properties";
    info.lpIDList = const_cast<ITEMIDLIST*>(pidl);
    info.hwnd    = m_hWnd;
    info.nShow   = SW_SHOW;

    if (!::ShellExecuteExW(&info))
    {
        Logger::Warn(L"按 PIDL 打开属性窗口失败：" +
                     Logger::FormatHresult(static_cast<HRESULT>(::GetLastError())));
    }
}

// ---------------------------------------------------------------------------
// 在新窗口中打开
//
// 先问一圈"是不是已经有一个窗口停在这个目录了"：
//   · 有（包括自己就在这个目录）→ 把那个窗口拉到前台，不再开新窗口；
//   · 没有 → 再启动一个自己（带目录参数），两个窗口各看各的。
//
// 这个"问一圈"只发生在真的要开新窗口的那一下，日常导航不碰。
// ---------------------------------------------------------------------------
void MainWindow::OpenFolderInNewWindow(const std::wstring& folderPath, bool forceNewWindow)
{
    if (folderPath.empty())
    {
        return;
    }

    // 单实例模式：所有"新窗口"请求都变成现有窗口里的新标签
    if (core::Settings::Instance().SingleInstance() &&
        core::Settings::Instance().TabsEnabled())
    {
        NewTab(folderPath);
        return;
    }

    // 已经有窗口停在这个目录：拉起来就够了，别重复开。
    // forceNewWindow = true（Ctrl+N / Ctrl+T）时跳过这一步：用户明确要求再开一个。
    if (!forceNewWindow &&
        ui::RelayOpenFolderToExistingWindow(folderPath, std::wstring(), m_hWnd))
    {
        Logger::Info(L"该目录已有窗口，已拉起到前台：" + folderPath);
        return;
    }

    wchar_t exePath[MAX_PATH * 2] = {};
    if (::GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath)) == 0)
    {
        Logger::Warn(L"取自身路径失败，无法在新窗口中打开");
        return;
    }

    std::wstring parameters = L"\"" + folderPath + L"\"";

    if (forceNewWindow)
    {
        // 开头那个 --new-window 是给新进程看的：告诉它"别因为该目录已有窗口就拉前台"，
        // 一定真的开一个（main.cpp 里读这个开关）。
        parameters += L" --new-window";
    }

    HINSTANCE result = ::ShellExecuteW(m_hWnd, L"open", exePath, parameters.c_str(),
                                       nullptr, SW_SHOWNORMAL);

    // ShellExecuteW 返回值 > 32 才算成功
    if (reinterpret_cast<INT_PTR>(result) <= 32)
    {
        Logger::Warn(L"在新窗口中打开失败：" + folderPath);
    }
    else
    {
        Logger::Info(L"已在新窗口中打开：" + folderPath);
    }
}

// ---------------------------------------------------------------------------
// 按住 Ctrl 双击：只有文件夹才在新窗口打开；文件仍按默认程序打开（跟系统一致）。
// 返回 true = 这个双击已经被"开新窗口"这条处理掉了，别再走默认的导航/打开。
// ---------------------------------------------------------------------------
bool MainWindow::ActivateItemInNewWindow(size_t index)
{
    std::shared_ptr<shell::EnumerateResult> result;
    {
        std::lock_guard<std::mutex> lock(m_resultMutex);
        result = m_result;
    }

    if (result == nullptr || index >= result->entries.size())
    {
        return false;
    }

    const shell::ShellEntry& entry = result->entries[index];

    if (entry.isGroupHeader || entry.isSpacer)
    {
        return true;    // 标题行、占位格：吞掉，什么都不做
    }

    // 判断要不要"进去"，看 canEnter 而不是 isFolder：压缩包（zip / rar …）
    // 显示上算文件，但 Shell 能当容器打开，Ctrl+双击同样应该在新窗口里进去看。
    // 文件不在这儿处理：交给默认程序打开，和系统一致
    if (!entry.canEnter || entry.fullPath.empty())
    {
        return false;
    }

    Logger::Info(L"Ctrl+双击：在新窗口中打开 [" + entry.name + L"] " + entry.fullPath);
    OpenFolderInNewWindow(entry.fullPath);
    return true;
}

// ---------------------------------------------------------------------------
// 别的窗口把"打开这个目录"的请求转过来，而且当前目录正好就是它：
//   1) 把自己拉到前台（最小化就还原）；
//   2) 请求里带了要选中的文件，就选中它并滚到可见。
// ---------------------------------------------------------------------------
void MainWindow::ActivateFromRelay(const std::wstring& selectFile)
{
    // 前台锁会让普通的 SetForegroundWindow 静默失效，统一走这个更稳的版本
    const bool foreground = ui::ForceForegroundWindow(m_hWnd);

    if (selectFile.empty())
    {
        Logger::Info(std::wstring(L"收到其它窗口的请求，已尝试置前（成功=") +
                     (foreground ? L"是" : L"否") + L"）");
        return;
    }

    // 列表还没枚举完（比如刚启动的窗口）就先记下来，OnEnumerationDone 里会选中
    if (RealItemCount() == 0)
    {
        m_startupSelectFile = selectFile;
    }
    else
    {
        m_fileListView.SelectPaths({ selectFile });
        m_fileListView.EnsureVisiblePath(selectFile);
    }

    Logger::Info(L"收到其它窗口的请求，已选中文件：" + selectFile);
}

void MainWindow::OpenSelection()
{
    HWND listView = m_fileListView.Handle();

    // 只选了一项：保持原来的行为（文件夹是"进入"，文件是"打开"）
    if (ListView_GetSelectedCount(listView) <= 1)
    {
        const int singleIndex = ListView_GetNextItem(listView, -1, LVNI_SELECTED);

        if (singleIndex >= 0)
        {
            OnItemActivated(static_cast<size_t>(singleIndex));
        }
        return;
    }

    // 多选：和资源管理器一致，把所有选中的文件都打开
    //
    // 压缩包内部的项也一项一项来 —— 每一项都会先解到临时目录再打开，
    // 状态栏会依次显示各自的解压进度（以前这里只处理了第一个，所以"多选只开一个"）。
    //
    // 文件夹跳过：多选打开多个文件夹只会让当前窗口来回跳，没有意义。
    //
    // 失败先攒着，整个循环结束只弹一条汇总：压缩包在打开前被删/读不了时，
    // 每项都会解压失败，逐项弹框会连弹好几个。
    m_batchOpenFailures.clear();
    m_collectBatchOpenFailures = true;

    int index = ListView_GetNextItem(listView, -1, LVNI_SELECTED);

    while (index >= 0)
    {
        bool isFolder = false;

        {
            std::lock_guard<std::mutex> lock(m_resultMutex);

            if (m_result != nullptr && static_cast<size_t>(index) < m_result->entries.size())
            {
                isFolder = m_result->entries[index].isFolder;
            }
        }

        if (!isFolder)
        {
            OnItemActivated(static_cast<size_t>(index));
        }

        index = ListView_GetNextItem(listView, index, LVNI_SELECTED);
    }

    m_collectBatchOpenFailures = false;
    ShowBatchOpenFailures();
}

// ----------------------------------------------------------------------------
// 多选打开失败：合并成一条提示
// 逐项弹框实测很折磨人（8 项失败 = 8 个框，8 秒才点得完），
// 这里最多列 8 条，剩下的折成"等共 N 项"。
// ----------------------------------------------------------------------------
void MainWindow::ShowBatchOpenFailures()
{
    if (m_batchOpenFailures.empty())
    {
        return;
    }

    const size_t total = m_batchOpenFailures.size();
    const size_t shown = (total < 8) ? total : 8;

    std::wstring message = L"有 " + std::to_wstring(total) + L" 项打开失败：\r\n\r\n";

    for (size_t i = 0; i < shown; ++i)
    {
        message += L"· " + m_batchOpenFailures[i].name;

        if (!m_batchOpenFailures[i].reason.empty())
        {
            message += L" —— " + m_batchOpenFailures[i].reason;
        }

        message += L"\r\n";
    }

    if (total > shown)
    {
        message += L"……等共 " + std::to_wstring(total) + L" 项\r\n";
    }

    Logger::Warn(L"多选打开：共 " + std::to_wstring(total) + L" 项失败，已合并提示（不再逐项弹框）");

    ::MessageBoxW(m_hWnd, message.c_str(), L"打开文件", MB_OK | MB_ICONWARNING);

    m_batchOpenFailures.clear();
}

// ============================================================================
// 「打开方式」（自研账本）
//
// 规则回顾（和用户对齐过的）：
//   · 双击 / 右键「打开」永远用账本里记的默认程序，不受系统关联影响；
//   · 某个扩展名第一次用时弹一次设置窗口，设好就固定；
//   · 设置窗口里点「跳过」= 这次按系统默认打开、不记录、下次还会问；
//   · 默认程序被卸载 → 提示并让用户重选；
//   · 右键子菜单只读内存里的账本，绝不在弹出时去查注册表。
// ============================================================================


// ============================================================================
// 「新建」二级菜单
//
// 内容和系统资源管理器一样：文件夹 + 这台机器上注册过「新建」模板的文件类型。
// 清单是启动时后台枚举好的快照（m_shellNewItems），这里只读内存，零成本。
// 开关打开时每一项都按自绘菜单画（前面带 16px 图标）。
// ============================================================================

// ============================================================================
// 按「新建」快照里第 index 项真的建一个出来
//
// 和资源管理器一致：建完立刻选中它、直接进入改名状态，
// 用户不用再点一下 F2。
// ============================================================================
void MainWindow::DoNewItem(size_t index)
{
    std::vector<shell::ShellNewItem> items;

    {
        std::lock_guard<std::mutex> lock(m_shellNewMutex);
        items = m_shellNewItems;
    }

    if (index >= items.size())
    {
        return;
    }

    const std::wstring current = m_history.Current();
    if (current.empty())
    {
        return;
    }

    // 虚拟文件夹（此电脑、控制面板）里不能建文件
    if (current.compare(0, 2, L"::") == 0 || current.compare(0, 6, L"shell:") == 0)
    {
        return;
    }

    std::wstring created;
    std::wstring error;

    if (!shell::CreateShellNewItem(items[index], current, created, error))
    {
        if (!error.empty())
        {
            ::MessageBoxW(m_hWnd, error.c_str(), L"新建", MB_OK | MB_ICONWARNING);
        }
        return;
    }

    Logger::Info(L"新建项：" + items[index].displayName +
                 L"，结果=" + (created.empty() ? std::wstring(L"（向导）") : created));

    if (created.empty())
    {
        // 快捷方式向导：它自己会建，建完目录监视会触发刷新；
        // 这里仍然主动刷一次，免得监视消息来得慢
        RefreshCurrentFolder();
        return;
    }

    // 记进撤销栈：撤销「新建」= 把刚建出来的这个文件删掉
    {
        UndoRecord record;
        record.kind = UndoKind::Create;
        record.afterPaths.assign(1, created);
        PushUndoRecord(record);
    }

    // 不做局部插入：局部插一条而不整表对齐，会让命中行号和快照下标错位一位
    // （双击新项打开下一项，排在末尾则双击无反应）。改为全量重扫对齐，
    // 重扫完成后按路径选中新项并进改名。
    m_pendingSelection   = { created };
    m_renameNewAfterEnum = true;
    RefreshCurrentFolder();
}

// ============================================================================
// 启动后准备菜单数据（全部在后台，不占启动时间，弹菜单时零成本）
//   · 「新建」项清单：读一次注册表（ShellNew）
//   · 菜单小图标：程序图标 + 新建项图标
// ============================================================================
void MainWindow::StartBackgroundMenuData()
{
    // ---- 1. 已有账本里的程序图标先取一遍（主线程拿快照，后台去取）----
    {
        std::vector<core::OpenWithItem> programs;

        for (const core::OpenWithEntry& entry : core::Settings::Instance().OpenWithEntries())
        {
            for (const core::OpenWithItem& item : entry.items)
            {
                programs.push_back(item);
            }
        }

        m_menuIcons.PrefetchPrograms(programs);
    }

    // ---- 2. 「新建」项清单（后台线程读注册表）----
    if (m_shellNewThread.joinable())
    {
        return;
    }

    HWND hwnd = m_hWnd;

    m_shellNewThread = std::thread([this, hwnd]()
    {
        // 后台线程里 SHGetFileInfo 读类型名要用 COM
        ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

        std::vector<shell::ShellNewItem> items = shell::EnumerateShellNew();

        {
            std::lock_guard<std::mutex> lock(m_shellNewMutex);
            m_shellNewItems = items;
        }

        if (::IsWindow(hwnd))
        {
            ::PostMessageW(hwnd, WM_APP_SHELLNEW_READY, 0, 0);
        }

        ::CoUninitialize();
    });
}

void MainWindow::SetOpenWithProgramAlive(const std::wstring& extension,
                                         const std::wstring& programKey,
                                         int alive)
{
    core::OpenWithEntry& entry = core::Settings::Instance().EnsureOpenWith(extension);

    bool changed = false;
    for (core::OpenWithItem& item : entry.items)
    {
        if (core::OpenWithKey(item) == programKey && item.alive != alive)
        {
            item.alive = alive;
            changed = true;
        }
    }

    // 只在真的变了才落盘：打开文件很频繁，每次都写一遍配置没必要
    if (changed)
    {
        core::Settings::Instance().Save();
    }
}

void MainWindow::ShowOpenWithSettings(const std::wstring& extension, bool firstTime,
                                      const std::wstring& filePath)
{
    ui::OpenWithDialog dialog(m_hWnd, &m_iconCache);
    dialog.ShowModal(extension, firstTime, filePath);

    // 用户在窗口里可能加了新程序：后台补一次图标，下次右键菜单就有它的图标了
    {
        std::vector<core::OpenWithItem> programs;

        for (const core::OpenWithEntry& entry : core::Settings::Instance().OpenWithEntries())
        {
            for (const core::OpenWithItem& item : entry.items)
            {
                programs.push_back(item);
            }
        }

        m_menuIcons.PrefetchPrograms(programs);
    }

    const auto action = dialog.UserAction();

    // 关闭：不打开；没传本次文件（兜底保护）也不开
    if (action == ui::OpenWithDialog::Action::Close || filePath.empty())
    {
        return;
    }

    core::OpenWithItem chosen;

    if (action == ui::OpenWithDialog::Action::Always)
    {
        // 「始终」：对话框已把选中项写进账本默认，这里按账本默认取出来打开
        const core::OpenWithEntry* entry = core::Settings::Instance().FindOpenWith(extension);

        if (entry == nullptr || entry->defaultKey.empty())
        {
            return;
        }

        for (const core::OpenWithItem& item : entry->items)
        {
            if (core::OpenWithKey(item) == entry->defaultKey)
            {
                chosen = item;
                break;
            }
        }
    }
    else
    {
        // 「仅一次」：用选中项打开，不读账本默认、不写账本
        if (!dialog.SelectedProgram(chosen))
        {
            return;
        }
    }

    std::wstring error;
    if (!shell::Launch(m_hWnd, chosen, filePath, error))
    {
        ::MessageBoxW(m_hWnd, error.c_str(), L"打开方式", MB_OK | MB_ICONERROR);
    }
}

void MainWindow::OpenSelectionWithProgram(size_t programIndex)
{
    std::vector<std::wstring> selected = m_fileListView.GetSelectedPaths();
    if (selected.empty())
    {
        return;
    }

    const std::wstring extension = shell::ExtensionKeyForPath(selected.front());

    const core::OpenWithEntry* entry = core::Settings::Instance().FindOpenWith(extension);
    if (entry == nullptr || programIndex >= entry->items.size())
    {
        return;
    }

    // 拷贝一份：下面写配置可能让 vector 重新分配，指针会失效
    const core::OpenWithItem program = entry->items[programIndex];
    const std::wstring programKey = core::OpenWithKey(program);

    // 打开前先确认程序还在（时机 D）
    // 不在的话不弹消息框，直接打开设置窗口重选（用户要求）
    bool diskMissing = false;
    if (!shell::IsAvailable(program, diskMissing))
    {
        SetOpenWithProgramAlive(extension, programKey, 0);

        ShowOpenWithSettings(extension, false, selected.front());
        return;
    }

    for (const std::wstring& filePath : selected)
    {
        if (filePath.empty())
        {
            continue;
        }

        std::wstring error;
        if (!shell::Launch(m_hWnd, program, filePath, error))
        {
            // 注意：这里不把 alive 标成 0。
            // 「启动失败」不等于「程序被卸载」——文件被占用、参数不对都可能失败；
            // 真正"不在"由上面的 IsAvailable 判定，那个结论才写进配置。
            std::wstring message = error + L"\n\n要重新选择打开程序吗？";
            if (::MessageBoxW(m_hWnd, message.c_str(), L"打开方式",
                              MB_OKCANCEL | MB_ICONWARNING) == IDOK)
            {
                ShowOpenWithSettings(extension, false, selected.front());
            }
            return;
        }
    }

    SetOpenWithProgramAlive(extension, programKey, 1);
}

bool MainWindow::TryOpenFileWithOurChoice(const std::wstring& filePath,
                                          const std::wstring& extension)
{
    if (filePath.empty() || !shell::IsExtensionHandled(extension))
    {
        return false;
    }

    // ---- 1. 查账本里这个扩展名的默认程序 ----
    core::OpenWithItem program;          // 拷贝一份，后面配置变动不会影响它
    bool haveProgram = false;

    const core::OpenWithEntry* entry = core::Settings::Instance().FindOpenWith(extension);
    const bool neverConfigured = (entry == nullptr || entry->defaultKey.empty());

    if (!neverConfigured)
    {
        for (const core::OpenWithItem& item : entry->items)
        {
            if (core::OpenWithKey(item) == entry->defaultKey)
            {
                program     = item;
                haveProgram = true;
                break;
            }
        }
    }

    // ---- 2. 没设过（或设的那个已经从账本里被删掉了）→ 让用户设一次 ----
    // 用户要求：不再弹"原来的默认程序已经不在列表里了"这种消息框，直接打开设置窗口
    if (!haveProgram)
    {
        ui::OpenWithDialog dialog(m_hWnd, &m_iconCache);
        dialog.ShowModal(extension, neverConfigured, filePath);

        const auto action = dialog.UserAction();

        // 点关闭 / ESC / 点窗外：不打开这个文件，也不记账，下次再双击还会问。
        // 返回 true 表示这次已处理，外层不会再走系统默认兜底打开。
        if (action == ui::OpenWithDialog::Action::Close)
        {
            return true;
        }

        core::OpenWithItem chosen;
        if (!dialog.SelectedProgram(chosen))
        {
            return true;
        }

        // 打开前最后确认一次程序还在（时机 D）
        bool chosenMissing = false;
        if (!shell::IsAvailable(chosen, chosenMissing))
        {
            // 「始终」记下的默认程序不在了：把存活标记置 0，再弹设置窗口重选；
            // 「仅一次」不写账本，不改存活标记。
            if (action == ui::OpenWithDialog::Action::Always)
            {
                SetOpenWithProgramAlive(extension, core::OpenWithKey(chosen), 0);
            }
            ShowOpenWithSettings(extension, false, filePath);
            return true;
        }

        std::wstring error;
        if (!shell::Launch(m_hWnd, chosen, filePath, error))
        {
            // 启动失败不等于程序被卸载，不写 alive=0
            std::wstring message = error + L"\n\n要重新选择打开程序吗？";
            if (::MessageBoxW(m_hWnd, message.c_str(), L"打开方式",
                              MB_OKCANCEL | MB_ICONWARNING) == IDOK)
            {
                ShowOpenWithSettings(extension, false, filePath);
            }
            return true;
        }

        // 只有「始终」把这次选择记进了账本，成功后更新存活标记；「仅一次」不写账本
        if (action == ui::OpenWithDialog::Action::Always)
        {
            SetOpenWithProgramAlive(extension, core::OpenWithKey(chosen), 1);
        }
        return true;
    }

    // ---- 3. 打开前最后确认一次程序还在（时机 D）----
    // 程序不在了（卸载/移动/磁盘没插）：不再弹消息框，直接把设置窗口弹出来让用户重选
    bool diskMissing = false;
    if (!shell::IsAvailable(program, diskMissing))
    {
        SetOpenWithProgramAlive(extension, core::OpenWithKey(program), 0);

        ShowOpenWithSettings(extension, false, filePath);
        return true;
    }

    // ---- 4. 打开 ----
    std::wstring error;
    if (!shell::Launch(m_hWnd, program, filePath, error))
    {
        // 同上：启动失败不当作"程序被卸载"，不写 alive=0
        std::wstring message = error + L"\n\n要重新选择打开程序吗？";
        if (::MessageBoxW(m_hWnd, message.c_str(), L"打开方式",
                          MB_OKCANCEL | MB_ICONWARNING) == IDOK)
        {
            ShowOpenWithSettings(extension, false, filePath);
        }
        return true;
    }

    SetOpenWithProgramAlive(extension, core::OpenWithKey(program), 1);
    return true;
}

// ============================================================================
// 压缩包（zip / rar / 7z…）双击的打开判定
//
// 走和普通文件同一本「打开方式」账本，但默认项不一样：
//   1. 账本里设过默认程序
//        · 设的是「本程序」→ 就在这个窗口里进去浏览（等同资源管理器双击 zip）
//        · 设的是别的程序  → 用那个程序打开（.rar 用 WinRAR 这类场景）
//   2. 没设过 → 弹「打开方式」窗口，候选里多一条「Yexplorer（本程序）」并默认选中；
//      用户点「打开」就按选中的走；点「关闭」/X 则不进包、不打开，下次再双击还会问。
// ============================================================================
void MainWindow::OpenContainerEntry(const shell::ShellEntry& entry)
{
    Logger::Info(L"双击压缩包：[" + entry.name + L"] " + entry.fullPath);

    const std::wstring extension = shell::ExtensionKeyForPath(entry.fullPath);

    // 账本里设过的那一项（拷贝一份，后面配置变动不影响它）
    auto findConfiguredProgram = [&extension](core::OpenWithItem& program) -> bool
    {
        const core::OpenWithEntry* ledger = core::Settings::Instance().FindOpenWith(extension);

        if (ledger == nullptr || ledger->defaultKey.empty())
        {
            return false;
        }

        for (const core::OpenWithItem& item : ledger->items)
        {
            if (core::OpenWithKey(item) == ledger->defaultKey)
            {
                program = item;
                return true;
            }
        }

        return false;
    };

    core::OpenWithItem program;
    bool haveProgram = findConfiguredProgram(program);

    if (!haveProgram)
    {
        // 没设过（或设的那个已经被删）：弹设置窗口，候选里带「Yexplorer（本程序）」
        const bool neverConfigured =
            core::Settings::Instance().FindOpenWith(extension) == nullptr;

        ui::OpenWithDialog dialog(m_hWnd, &m_iconCache);
        dialog.ShowModal(extension, neverConfigured, entry.fullPath, /*preferSelf=*/true);

        const auto action = dialog.UserAction();

        // 点关闭 / ESC / 点窗外：不进包、不打开，也不记账；下次再双击还会问
        if (action == ui::OpenWithDialog::Action::Close)
        {
            return;
        }

        core::OpenWithItem chosen;
        if (!dialog.SelectedProgram(chosen))
        {
            return;
        }

        // 本程序 → 进容器里浏览
        if (chosen.kind == L"self")
        {
            NavigateContainerEntry(entry);
            return;
        }

        // 别的程序：先确认还在，再启动
        bool chosenMissing = false;
        if (!shell::IsAvailable(chosen, chosenMissing))
        {
            if (action == ui::OpenWithDialog::Action::Always)
            {
                SetOpenWithProgramAlive(extension, core::OpenWithKey(chosen), 0);
            }
            ShowOpenWithSettings(extension, false, entry.fullPath);
            return;
        }

        std::wstring error;
        if (!shell::Launch(m_hWnd, chosen, entry.fullPath, error))
        {
            std::wstring message = error + L"\n\n要重新选择打开程序吗？";
            if (::MessageBoxW(m_hWnd, message.c_str(), L"打开压缩包",
                              MB_OKCANCEL | MB_ICONWARNING) == IDOK)
            {
                ShowOpenWithSettings(extension, false, entry.fullPath);
            }
            return;
        }

        if (action == ui::OpenWithDialog::Action::Always)
        {
            SetOpenWithProgramAlive(extension, core::OpenWithKey(chosen), 1);
        }
        return;
    }

    // ---- 本程序：进容器里浏览 ----
    if (program.kind == L"self")
    {
        NavigateContainerEntry(entry);
        return;
    }

    // ---- 别的程序：先确认还在，再启动 ----
    bool diskMissing = false;
    if (!shell::IsAvailable(program, diskMissing))
    {
        SetOpenWithProgramAlive(extension, core::OpenWithKey(program), 0);
        ShowOpenWithSettings(extension, false, entry.fullPath);
        return;
    }

    std::wstring error;
    if (!shell::Launch(m_hWnd, program, entry.fullPath, error))
    {
        std::wstring message = error + L"\n\n要重新选择打开程序吗？";
        if (::MessageBoxW(m_hWnd, message.c_str(), L"打开压缩包",
                          MB_OKCANCEL | MB_ICONWARNING) == IDOK)
        {
            ShowOpenWithSettings(extension, false, entry.fullPath);
        }
        return;
    }

    SetOpenWithProgramAlive(extension, core::OpenWithKey(program), 1);
}

// 进压缩包容器里浏览（地址栏写它的名字，向上按钮能回到进来之前的目录）
void MainWindow::NavigateContainerEntry(const shell::ShellEntry& entry)
{
    RecordNavigationOrigin(entry.fullPath, entry.name);
    NavigateToPath(entry.fullPath);
}

// ============================================================================
// 压缩包内部项的解压：入口 + 状态栏
//
// 执行侧（解压、缓存判断、临时目录、进度轮询）全部在 shell::ContainerExtract；
// 这里只做界面这一半：给解压模块提供列表快照里的元数据，并把进度接到状态栏。
// ============================================================================

// ----------------------------------------------------------------------------
// 解压时状态栏：整条一格，文字里自带「(按 ESC 取消)」
//
// 曾经切成"左文字 / 右侧固定(按 ESC 取消)"两格，用户要求取消提示就跟在百分比
// 后面，所以又回到一格。这里的整段文字由 shell::RunExtraction 拼好传进来。
// ----------------------------------------------------------------------------
void MainWindow::ShowExtractStatus(const std::wstring& text)
{
    if (m_hStatusBar == nullptr)
    {
        return;
    }

    if (!m_extractStatusShown)
    {
        // 第一次进来：把状态栏复位成一整格（粘贴进度可能刚把它切成了几段）
        int parts[1] = { -1 };
        ::SendMessageW(m_hStatusBar, SB_SETPARTS, 1, reinterpret_cast<LPARAM>(parts));
        ::SendMessageW(m_hStatusBar, SB_SETTEXTW, 1, 0);

        m_extractStatusShown = true;
        m_extractStatusText.clear();
    }

    // 文字没变就不重写（每写一次状态栏都要重绘一次）
    if (text == m_extractStatusText)
    {
        return;
    }

    m_extractStatusText = text;
    ::SendMessageW(m_hStatusBar, SB_SETTEXTW, 0,
                   reinterpret_cast<LPARAM>(m_extractStatusText.c_str()));

    // 解压期间主线程在轮询，状态栏自己收不到重绘消息，得推它一把才看得见
    ::InvalidateRect(m_hStatusBar, nullptr, FALSE);
    ::UpdateWindow(m_hStatusBar);
}

// ----------------------------------------------------------------------------
// 解压结束：状态栏恢复成一整格，并把"N 个项目…"写回去
// ----------------------------------------------------------------------------
void MainWindow::HideExtractStatus()
{
    m_extractInProgress = false;
    m_extractStatusText.clear();

    if (m_hStatusBar != nullptr && m_extractStatusShown)
    {
        int parts[1] = { -1 };
        ::SendMessageW(m_hStatusBar, SB_SETPARTS, 1, reinterpret_cast<LPARAM>(parts));
        ::SendMessageW(m_hStatusBar, SB_SETTEXTW, 1, 0);
    }

    m_extractStatusShown = false;

    // 缓存里还是刚才那串解压文字，清掉才能真的把"N 个项目"写回去
    m_lastStatusText.clear();
    UpdateStatusBar();
}

// ============================================================================
// 把容器内路径解成真实文件（双击打开 / 往外拖 共用）
//
// 解压本身在 shell::ContainerExtract 里；这里只负责：
//   · 从当前列表快照给解压模块提供"大小 / 修改时间 / 是不是文件夹"
//   · 把进度回调接到状态栏，并在解压期间立起 m_extractInProgress
// 返回 false = 用户中途取消（ESC / 松开鼠标）；
// 返回 true 但 realPaths 为空 = 一项都没解出来，原因在 lastError。
// ============================================================================
bool MainWindow::ExtractContainerPaths(const std::vector<std::wstring>& paths,
                                       bool showMouseTip,
                                       std::vector<std::wstring>& realPaths,
                                       std::wstring& lastError)
{
    std::vector<shell::ContainerExtractItem> items;
    unsigned long long                       totalBytes = 0;

    shell::ContainerMetaProvider meta = [this](const std::wstring& path,
                                               shell::ContainerEntryMeta& entryMeta)
    {
        entryMeta.size     = m_fileListView.SizeOfPath(path);
        entryMeta.modified = m_fileListView.ModifiedOfPath(path);
        entryMeta.isFolder = m_fileListView.IsFolderPath(path);
        return true;
    };

    if (!shell::BuildItems(paths, meta, items, totalBytes))
    {
        lastError = L"算不出这一项的解压落点（包可能已经不在了）";
        return true;
    }

    (void)totalBytes;   // 进度由执行器内部按"需要解的项"自己算

    const auto onBegin = [this]()
    {
        m_extractInProgress  = true;
        m_extractStatusShown = false;
        m_extractStatusText.clear();
    };

    const auto onProgress = [this](const std::wstring& text)
    {
        ShowExtractStatus(text);
    };

    const auto onEnd = [this]()
    {
        HideExtractStatus();
    };

    return shell::RunExtraction(items, showMouseTip, onBegin, onProgress, onEnd,
                                realPaths, lastError);
}

// ============================================================================
// 拖出压缩包内部的项
// ============================================================================

std::vector<std::wstring> MainWindow::PrepareDragPaths(const std::vector<std::wstring>& paths)
{
    // ---- 1) 先看这一批里有没有压缩包内部的项 ----
    //
    // 普通磁盘文件走的还是原来的路（路径原样交给拖动循环），
    // 这里只查文件属性、不碰 COM，所以来回拖动不会变慢。
    bool hasContainerEntry = false;
    for (const auto& path : paths)
    {
        if (shell::IsPathInsideContainer(path))
        {
            hasContainerEntry = true;
            break;
        }
    }

    if (!hasContainerEntry)
    {
        return paths;
    }

    // ---- 2) 交给解压执行器（和双击共用同一套），拖拽要显示鼠标提示条 ----
    std::vector<std::wstring> realPaths;
    std::wstring              lastError;

    if (!ExtractContainerPaths(paths, true, realPaths, lastError))
    {
        // 松开左键 / 按 ESC 取消：不进拖动循环（已解完的项留在临时目录当缓存）
        return std::vector<std::wstring>();
    }

    // 一项都没成功：返回空，调用方据此放弃这次拖动
    return realPaths;
}

// ============================================================================
// 排序
// ============================================================================

std::shared_ptr<shell::EnumerateResult> MainWindow::CurrentResult()
{
    std::lock_guard<std::mutex> lock(m_resultMutex);
    return m_result;
}

// 当前目录里「真正有多少项」：分组标题行只是画出来的一行字，不算一个项目
size_t MainWindow::RealItemCount()
{
    std::lock_guard<std::mutex> lock(m_resultMutex);

    if (!m_resultReady || m_result == nullptr)
    {
        return 0;
    }

    size_t count = 0;
    for (const auto& entry : m_result->entries)
    {
        // 分组标题行和占位格都不是真项目，不计数
        if (!entry.isGroupHeader && !entry.isSpacer)
        {
            ++count;
        }
    }

    return count;
}

void MainWindow::UpdateTitle()
{
    std::wstring path = DisplayNameFor(m_history.Current());

    std::wstring title = std::wstring(kWindowTitleBase) + L" - " + path +
                         L"（" + std::to_wstring(RealItemCount()) + L" 项）";

    // 标题没变就不要重设：频繁改窗口标题会让任务栏按钮重新生成，
    // 视觉上就是窗口"闪一下"，像失去了焦点
    if (title != m_lastTitle)
    {
        m_lastTitle = title;
        ::SetWindowTextW(m_hWnd, title.c_str());
    }
}

void MainWindow::SortEntries()
{
    std::shared_ptr<shell::EnumerateResult> result = CurrentResult();
    if (result == nullptr)
    {
        return;
    }

    // 枚举进行中、槽里仍是上个目录的旧结果时，不重排：避免旧条目被排完刷上屏。
    // 改名等局部更新场景下结果必然归属当前目录，不会被这里误拦。
    if (!ResultReadyForInteraction())
    {
        return;
    }

    // 平铺 / 小图标是多列网格：按格宽算一行几格，标题后补占位格把行填满；
    // 详细 / 列表一行一条，perRow=1。
    const FileListView::ViewMode gv  = CurrentGroupingViewMode();
    const bool grid = (gv == FileListView::ViewMode::Tiles ||
                       gv == FileListView::ViewMode::SmallIcon);
    const int perRow = grid ? m_fileListView.TilesPerRow() : 1;
    SortAndGroupEntries(result->entries, perRow);
}

void MainWindow::SortAndGroupEntries(std::vector<shell::ShellEntry>& entries, int perRow)
{
    // 剔掉标题行 / 占位格再排序：分组开启后标题穿插在条目中间，
    // 不能再只切「开头连续一段标题」。排完真条目后再由 ApplyGrouping 重新聚合插标题。
    std::vector<shell::ShellEntry> items;
    items.reserve(entries.size());
    for (auto& entry : entries)
    {
        if (!entry.isGroupHeader && !entry.isSpacer)
        {
            items.push_back(std::move(entry));
        }
    }

    std::sort(items.begin(), items.end(),
              [this](const shell::ShellEntry& left, const shell::ShellEntry& right)
              {
                  return CompareEntries(left, right, m_sortColumn, m_sortAscending, IsRecycleBinPath());
              });

    entries = std::move(items);

    // 分组生效：按当前分组键重新聚合、插标题行（含平铺占位格）
    if (IsGroupingApplicable() && IsGroupingView(CurrentGroupingViewMode()))
    {
        ApplyGrouping(entries, perRow, perRow == 1);
    }
}

// 窗口宽度变化后：普通目录分组按新的一行格数重算占位格。
// 此电脑走 RefreshThisPcGrouping（自带分组形态），这里只处理普通目录。
void MainWindow::RelayoutGroupingAfterResize()
{
    if (!IsGroupingApplicable() || !ResultReadyForInteraction() || m_result == nullptr)
    {
        return;
    }

    // 平铺 / 小图标按新格数重算占位；详细 / 列表一行一条。
    const FileListView::ViewMode gvR = CurrentGroupingViewMode();
    const bool  gridR = (gvR == FileListView::ViewMode::Tiles ||
                         gvR == FileListView::ViewMode::SmallIcon);
    const int   perRow = gridR ? m_fileListView.TilesPerRow() : 1;

    const std::vector<std::wstring> selectedPaths = m_fileListView.GetSelectedPaths();
    const std::wstring topPath                   = m_fileListView.GetTopItemPath();

    SortAndGroupEntries(m_result->entries, perRow);
    m_fileListView.SetResult(CurrentResult());

    m_fileListView.SelectPaths(selectedPaths);
    if (!topPath.empty())
    {
        m_fileListView.EnsureVisiblePath(topPath);
    }
}

// 当前分组应采用的视图模式：枚举刚回来时 m_viewMode 可能还是旧值，
// 普通目录按默认视图兜底，避免分组在不该生效的视图里插标题。
FileListView::ViewMode MainWindow::CurrentGroupingViewMode() const
{
    if (m_viewMode == FileListView::ViewMode::Details ||
        m_viewMode == FileListView::ViewMode::List ||
        m_viewMode == FileListView::ViewMode::SmallIcon ||
        m_viewMode == FileListView::ViewMode::Tiles)
    {
        return m_viewMode;
    }

    // 大图标 / 96/128/256 档位不参与分组：兜底回一个非分组视图，
    // 别被默认详情视图误判成分组视图。
    if (m_viewMode == FileListView::ViewMode::LargeIcon ||
        m_viewMode == FileListView::ViewMode::Icon96 ||
        m_viewMode == FileListView::ViewMode::Icon128 ||
        m_viewMode == FileListView::ViewMode::Icon256)
    {
        return FileListView::ViewMode::LargeIcon;
    }

    return DefaultViewModeForCurrentPath();
}

bool MainWindow::IsGroupingView(FileListView::ViewMode mode)
{
    return mode == FileListView::ViewMode::Details ||
           mode == FileListView::ViewMode::List ||
           mode == FileListView::ViewMode::SmallIcon ||
           mode == FileListView::ViewMode::Tiles;
}

// 当前路径是不是回收站（删除时间字段、「删除日期」文案都按这一位切换）
bool MainWindow::IsRecycleBinPath() const
{
    const std::wstring& path = m_history.Current();
    return ::_wcsicmp(path.c_str(), kRecycleBinPath) == 0;
}

// 回收站读取中：在回收站标签且（枚举读取中 或 旧快照兜底对齐中）。
// 与状态栏「正在读取」同一口径，避免两处判断分叉。
bool MainWindow::BinBusy() const
{
    return IsRecycleBinPath() && (m_enumInFlight || m_snapshotAligning);
}

// 目录是否适合叠加自动分组（不看当前选没选分组）：
// 普通磁盘目录；此电脑走自带形态分组，压缩包内部是虚拟项，::/shell: 是虚拟命名空间，都排除。
// 回收站单独放行：它按「删除日期」分组，走的是普通日期分组流程。
bool MainWindow::IsGroupingPath() const
{
    const std::wstring& path = m_history.Current();
    if (path.empty())
    {
        return false;
    }

    if (IsRecycleBinPath())
    {
        return true;
    }

    if (_wcsicmp(path.c_str(), shell::kThisPcPath) == 0)
    {
        return false;
    }
    if (m_currentIsContainer)
    {
        return false;
    }
    if (path.compare(0, 2, L"::") == 0 || path.compare(0, 6, L"shell:") == 0)
    {
        return false;
    }

    return shell::IsFileSystemPath(path);
}

// 当前分组是否真正生效：已经选了分组键，且当前目录适合分组。
// 菜单可用性只看 IsGroupingPath()（否则没选分组时入口会被一起藏掉，鸡生蛋）。
bool MainWindow::IsGroupingApplicable() const
{
    return m_groupBy != core::GroupBy::None && IsGroupingPath();
}

// ============================================================================
// 分组键计算（纯内存，不碰磁盘）
// ============================================================================

// 修改日期分段序号：0 今天 1 昨天 2 本周 3 本月 4 上个月 5 更早
static int DateBucketOrder(const FILETIME& ft)
{
    const uint64_t v = FileTimeValue(ft);
    if (v == 0)
    {
        return 5; // 取不到时间归「更早」
    }

    SYSTEMTIME nowSt = {};
    ::GetLocalTime(&nowSt);

    // 今天 0 点（本地时间转 FILETIME；比较两边用同一转换，时区偏移自动抵消）
    SYSTEMTIME daySt = nowSt;
    daySt.wHour = 0; daySt.wMinute = 0; daySt.wSecond = 0; daySt.wMilliseconds = 0;
    FILETIME dayFt = {};
    ::SystemTimeToFileTime(&daySt, &dayFt);
    const uint64_t todayZero = FileTimeValue(dayFt);

    if (v >= todayZero)
    {
        return 0; // 今天
    }

    // FILETIME 一天的 100ns 计数
    const uint64_t oneDay = 86400ull * 10000000ull;

    // 昨天 0 点：直接在 FILETIME 上减一天，避免把 wDay 减到 0 造成非法时间
    if (v >= todayZero - oneDay)
    {
        return 1; // 昨天
    }

    // 本周一 0 点：周日回退 6 天，周一回退 0 天，其余回退 dow-1 天
    const int dow = daySt.wDayOfWeek;              // 0 = 周日
    const int backToMonday = (dow == 0 ? 6 : dow - 1);
    if (v >= todayZero - static_cast<uint64_t>(backToMonday) * oneDay)
    {
        return 2; // 本周
    }

    // 本月 1 号 0 点
    SYSTEMTIME monthSt = daySt;
    monthSt.wDay = 1;
    FILETIME monthFt = {};
    ::SystemTimeToFileTime(&monthSt, &monthFt);
    if (v >= FileTimeValue(monthFt))
    {
        return 3; // 本月
    }

    // 上个月 1 号：1 月要退到上一年 12 月，不能直接把 wMonth 减到 0
    SYSTEMTIME prevSt = monthSt;
    if (prevSt.wMonth == 1)
    {
        prevSt.wMonth = 12;
        prevSt.wYear -= 1;
    }
    else
    {
        prevSt.wMonth -= 1;
    }
    FILETIME prevFt = {};
    ::SystemTimeToFileTime(&prevSt, &prevFt);
    if (v >= FileTimeValue(prevFt))
    {
        return 4; // 上个月
    }

    return 5; // 更早
}

static const wchar_t* kDateBucketName[] =
    { L"今天", L"昨天", L"本周", L"本月", L"上个月", L"更早" };

// 大小区间序号：0 0 字节 1 <1MB 2 1–100MB 3 100MB–1GB 4 >1GB
static int SizeBucketOrder(uint64_t size)
{
    const uint64_t MB = 1024ull * 1024ull;
    const uint64_t GB = 1024ull * 1024ull * 1024ull;
    if (size == 0)   return 0;
    if (size < MB)  return 1;
    if (size < 100 * MB) return 2;
    if (size < GB)  return 3;
    return 4;
}

static const wchar_t* kSizeBucketName[] =
    { L"0 字节", L"小于 1 MB", L"1 – 100 MB", L"100 MB – 1 GB", L"大于 1 GB" };

// 名称首字母：ASCII 字母归 A–Z；汉字走拼音首字母（多音字取首个读音）；其余归「其它」
static std::wstring NameInitialKey(const std::wstring& name)
{
    if (name.empty())
    {
        return L"其它";
    }
    const wchar_t ch = name[0];
    if (ch >= L'A' && ch <= L'Z')
    {
        return std::wstring(1, ch);
    }
    if (ch >= L'a' && ch <= L'z')
    {
        return std::wstring(1, static_cast<wchar_t>(::towupper(ch)));
    }

    const unsigned int mask = core::PinyinInitialMask(ch);
    if (mask != 0)
    {
        for (int bit = 0; bit < 26; ++bit)
        {
            if ((mask & (1u << bit)) != 0)
            {
                return std::wstring(1, static_cast<wchar_t>(L'A' + bit));
            }
        }
    }
    return L"其它";
}

struct ResolvedGroup
{
    std::wstring name;  // 组标题显示名
    int          order; // 组间排序序号（类型分组不用，按文案自然序）
};

static ResolvedGroup ResolveGroupKey(const shell::ShellEntry& e, core::GroupBy by, bool recycleBin)
{
    switch (by)
    {
    case core::GroupBy::Type:
        return { format::TypeText(e.fullPath, e.isFolder), 0 };

    case core::GroupBy::Date:
    {
        const int o = DateBucketOrder(DateField(e, recycleBin));
        return { kDateBucketName[o], o };
    }

    case core::GroupBy::NameInitial:
    {
        const std::wstring key = NameInitialKey(e.name);
        if (key == L"其它")
        {
            return { key, 26 }; // 其它固定排最后
        }
        return { key, key[0] - L'A' };
    }

    case core::GroupBy::Size:
    {
        const int o = SizeBucketOrder(e.size);
        return { kSizeBucketName[o], o };
    }

    default:
        return { L"", -1 };
    }
}

void MainWindow::ApplyGrouping(std::vector<shell::ShellEntry>& entries, int perRow, bool blankRowAboveHeader)
{
    if (m_groupBy == core::GroupBy::None)
    {
        return;
    }

    // 幂等：剔掉上次插的标题 / 占位格，只留真条目再重新分
    std::vector<shell::ShellEntry> items;
    items.reserve(entries.size());
    for (auto& e : entries)
    {
        if (!e.isGroupHeader && !e.isSpacer)
        {
            items.push_back(std::move(e));
        }
    }

    struct Group
    {
        std::wstring name;
        int order = 0;
        std::vector<shell::ShellEntry> items;
    };
    std::vector<Group> groups;
    std::map<std::wstring, size_t> index;

    for (auto& e : items)
    {
        const ResolvedGroup key = ResolveGroupKey(e, m_groupBy, IsRecycleBinPath());
        auto it = index.find(key.name);
        if (it == index.end())
        {
            index[key.name] = groups.size();
            groups.push_back(Group{ key.name, key.order, {} });
            groups.back().items.push_back(std::move(e));
        }
        else
        {
            groups[it->second].items.push_back(std::move(e));
        }
    }

    // 组间：先按预定序号，序号相同再按名称自然序
    std::stable_sort(groups.begin(), groups.end(), [](const Group& a, const Group& b)
    {
        if (a.order != b.order)
        {
            return a.order < b.order;
        }
        return ::StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
    });

    if (perRow < 1)
    {
        perRow = 1;
    }

    std::vector<shell::ShellEntry> out;
    out.reserve(entries.size() + groups.size() * static_cast<size_t>(perRow));

    for (size_t gi = 0; gi < groups.size(); ++gi)
    {
        Group& g = groups[gi];

        // 非第一组：标题上方插一个空行（仅详细 / 列表视图，平铺已有间隔）。
        // 复用 spacer 标记：不选中、不双击、空文本，占一行高度。
        if (blankRowAboveHeader && gi > 0)
        {
            shell::ShellEntry blank;
            blank.isSpacer = true;
            out.push_back(std::move(blank));
        }

        // 组标题：组名 (数量)
        shell::ShellEntry header;
        header.name = g.name + L" (" + std::to_wstring(g.items.size()) + L")";
        header.isGroupHeader = true;
        out.push_back(std::move(header));

        // 平铺视图：标题只占一格，后面补占位格把这一行填满
        for (int i = 1; i < perRow; ++i)
        {
            shell::ShellEntry spacer;
            spacer.isSpacer = true;
            out.push_back(std::move(spacer));
        }

        for (auto& e : g.items)
        {
            out.push_back(std::move(e));
        }

        // 非最后一组：组末没填满的行补占位格，否则下一组标题会挤到半行。
        // 刚好铺满整行（余数 0）时不补，否则会多出一整行空占位。
        if (gi + 1 < groups.size())
        {
            const int remainder =
                static_cast<int>(g.items.size() % static_cast<size_t>(perRow));
            if (remainder != 0)
            {
                for (int i = remainder; i < perRow; ++i)
                {
                    shell::ShellEntry spacer;
                    spacer.isSpacer = true;
                    out.push_back(std::move(spacer));
                }
            }
        }
    }

    entries = std::move(out);
}

void MainWindow::SetGroupByMode(core::GroupBy mode)
{
    // 枚举进行中：忽略分组切换，不记分组、不落盘、不拿旧结果刷表，等新结果落地再按当前分组恢复。
    if (!ResultReadyForInteraction())
    {
        return;
    }

    if (m_groupBy == mode)
    {
        return;
    }
    m_groupBy = mode;
    // 按当前位置写回显示默认表；条目固定则只改内存不落盘
    PersistDisplayGroup(mode);

    // 不重扫磁盘：在当前结果上重排 + 重新聚合，整表刷新
    ApplySortState();
}

void MainWindow::OnColumnClick(int column)
{
    SortByColumn(column);
}

// 「此电脑」是分组视图，不允许按列排序（表头点击和右键排序菜单都走这个判断）
bool MainWindow::IsSortDisabledHere() const
{
    return _wcsicmp(m_history.Current().c_str(), shell::kThisPcPath) == 0;
}

// 槽里结果是否已就绪、且属于当前正在浏览的路径。
// 主动跳转期间旧结果仍占着槽（留给失败回填），此时 m_result->path 是上个目录、
// m_enumPath 已是新路径，二者不一致；枚举没把当前结果填进来之前，排序/重排直接忽略。
bool MainWindow::ResultReadyForInteraction()
{
    std::lock_guard<std::mutex> lock(m_resultMutex);
    if (!m_resultReady || m_result == nullptr)
    {
        return false;
    }
    return _wcsicmp(m_result->path.c_str(), m_enumPath.c_str()) == 0;
}

void MainWindow::SortByColumn(int column)
{
    // 「此电脑」是分组显示的（上面有一行「设备和驱动器」标题）。
    // 一排序，那一行标题就会被当成普通条目排到中间去，分组就散了。
    // 系统的此电脑本来也不让按列排序，所以这里直接不响应。
    if (IsSortDisabledHere())
    {
        Logger::Info(L"「此电脑」是分组视图，忽略按列排序");
        return;
    }

    // 当前目录结果还没枚举回来：槽里可能仍是上个目录的旧结果。直接忽略这次排序，
    // 不记排序列 / 方向、不重排刷表，避免旧内容被排序后刷出来。
    if (!ResultReadyForInteraction())
    {
        Logger::Info(L"枚举进行中，忽略列头排序");
        return;
    }

    // 点同一列就换个方向，点别的列从升序开始（资源管理器就是这么做的）
    if (column == m_sortColumn)
    {
        m_sortAscending = !m_sortAscending;
    }
    else
    {
        m_sortColumn    = column;
        m_sortAscending = true;
    }

    ApplySortState();
    // 按当前位置写回显示默认表；条目固定则只改内存不落盘
    PersistDisplaySort(m_sortColumn, m_sortAscending);
}

void MainWindow::SetSortAscending(bool ascending)
{
    if (IsSortDisabledHere())
    {
        return;
    }

    // 枚举进行中：同 SortByColumn，忽略方向切换，不记状态、不刷表。
    if (!ResultReadyForInteraction())
    {
        return;
    }

    // 方向没变就不重排，避免点一下同方向菜单白刷一遍
    if (m_sortAscending == ascending)
    {
        return;
    }

    m_sortAscending = ascending;
    ApplySortState();
    PersistDisplaySort(m_sortColumn, m_sortAscending);
}

// 按当前 m_sortColumn / m_sortAscending 重排数据，刷新表头箭头和整表，记日志
void MainWindow::ApplySortState()
{
    // 兜底：当前结果不属于本路径（枚举进行中，槽里还是旧结果）时，不重排、不刷表，
    // 防分组切换等入口把上个目录的旧条目刷出来。排序入口在更上层已先忽略。
    if (!ResultReadyForInteraction())
    {
        return;
    }

    // 排序前先按完整路径记下选中项和顶部行。数据紧接着就要重排，
    // 等 SetResult 内部再按旧行号保存就会错配：高亮粘在原来的行上，不跟文件走。
    const std::vector<std::wstring> selectedPaths = m_fileListView.GetSelectedPaths();
    const std::wstring              topPath       = m_fileListView.GetTopItemPath();

    SortEntries();

    std::shared_ptr<shell::EnumerateResult> result = CurrentResult();
    m_fileListView.SetSortState(m_sortColumn, m_sortAscending);

    // 排序只改了「谁排第几」，条目数量一个没变，增量更新（MergeResult）看不出任何变化，
    // 结果就是列表还显示旧顺序，非得鼠标划过才重画。这里必须整表重设一遍。
    m_fileListView.SetResult(result);

    // SetResult 内部那次恢复是按重排后的数据配的，这里再按完整路径纠正一遍：
    // 选中跟文件走到新位置，原来顶部那一行尽量还留在可视区。
    m_fileListView.SelectPaths(selectedPaths);
    if (!topPath.empty())
    {
        m_fileListView.EnsureVisiblePath(topPath);
    }

    // 记一笔，方便验证点了表头到底有没有生效
    if (result != nullptr)
    {
        const wchar_t* columnNames[] = { L"名称", L"修改日期", L"类型", L"大小" };
        std::wstring columnName = (m_sortColumn >= 0 && m_sortColumn <= 3)
                                      ? columnNames[m_sortColumn] : L"未知";

        std::wstring sample;
        for (size_t i = 0; i < result->entries.size() && i < 5; ++i)
        {
            sample += result->entries[i].name + L" | ";
        }

        Logger::Info(L"按「" + columnName + L"」排序（" +
                     std::wstring(m_sortAscending ? L"升序" : L"降序") +
                     L"），前 5 项：" + sample);
    }
}

// ============================================================================
// 视图模式
//
// 四件事：
//   1. 「此电脑」「控制面板」这两处**单独记忆**，默认都是平铺，
//      互不影响，也不跟普通文件夹的全局设置走（见下面 ViewLocationKeyForPath）
//   2. 普通磁盘目录 → 详细信息（和资源管理器打开文件夹时一样）
//   3. 其它系统文件夹（网络 / 回收站 / 主文件夹 / 顶层桌面）→ 小图标
//   4. 普通目录里用户从右键「查看」里选过的，就不再自动改，一直按他选的来
// ============================================================================

namespace
{
// 控制面板根（分类首页）。它下面的子项（含「所有控制面板项」）解析名都以它开头，
// 所以前缀匹配就能把整片控制面板当成同一处。
constexpr const wchar_t* kControlPanelRootPath = L"::{26EE0668-A00A-44D7-9371-BEB064C98683}";

// 写进配置文件的位置标识。用固定英文而不是路径：
// 以后路径写法（GUID、shell:: 前缀）改了，配置里的记录也不会失效。
constexpr const wchar_t* kViewLocThisPc       = L"thispc";
constexpr const wchar_t* kViewLocControlPanel = L"controlpanel";
}

// ----------------------------------------------------------------------------
// 当前路径属于哪个"独立记忆视图"的位置
//
// 只比字符串，不查注册表、不调 COM、不探测文件——切目录时也是零成本。
// ----------------------------------------------------------------------------
std::wstring MainWindow::ViewLocationKeyForPath(const std::wstring& path) const
{
    if (_wcsicmp(path.c_str(), shell::kThisPcPath) == 0)
    {
        return kViewLocThisPc;
    }

    const std::wstring root(kControlPanelRootPath);
    if (path.size() >= root.size() &&
        _wcsnicmp(path.c_str(), root.c_str(), root.size()) == 0)
    {
        return kViewLocControlPanel;
    }

    return std::wstring();
}

// ----------------------------------------------------------------------------
// 某个位置该用的视图
//
// 配置里记过（用户在里面换过）就用记的；没记过就用它自己的默认 —— 平铺。
// ----------------------------------------------------------------------------
FileListView::ViewMode MainWindow::DefaultViewModeForLocation(const std::wstring& key) const
{
    const int saved = core::Settings::Instance().LocationViewMode(key);
    if (saved >= 0)
    {
        return static_cast<FileListView::ViewMode>(saved);
    }

    // 第一次运行（配置里没有这条）：此电脑、控制面板都是平铺。
    // 此电脑用平铺是为了显示磁盘名、容量和占用条，和系统自带的此电脑一致。
    return FileListView::ViewMode::Tiles;
}

// 取「下载」已知文件夹的真实路径；取不到返回 false
static bool GetDownloadsFolderPath(std::wstring& outPath)
{
    LPWSTR raw = nullptr;
    if (FAILED(::SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &raw)) || raw == nullptr)
    {
        return false;
    }
    outPath.assign(raw);
    ::CoTaskMemFree(raw);
    while (outPath.size() > 3 &&
           (outPath.back() == L'\\' || outPath.back() == L'/'))
    {
        outPath.pop_back();
    }
    return !outPath.empty();
}

std::wstring MainWindow::ResolveDisplayKey(const std::wstring& path) const
{
    if (path.empty())
    {
        return core::kDisplayKeyGlobal;
    }

    if (::_wcsicmp(path.c_str(), shell::kThisPcPath) == 0)
    {
        return core::kDisplayKeyThisPc;
    }

    const std::wstring cpRoot(kControlPanelRootPath);
    if (path.size() >= cpRoot.size() &&
        ::_wcsnicmp(path.c_str(), cpRoot.c_str(), cpRoot.size()) == 0)
    {
        return core::kDisplayKeyControlPanel;
    }

    if (::_wcsicmp(path.c_str(), kRecycleBinPath) == 0)
    {
        return core::kDisplayKeyRecycleBin;
    }

    // 下载目录：精确匹配 Downloads 本身（子目录不继承）
    std::wstring downloads;
    if (GetDownloadsFolderPath(downloads) &&
        ::_wcsicmp(path.c_str(), downloads.c_str()) == 0)
    {
        return core::kDisplayKeyDownloads;
    }

    // 自定义条目：真实路径精确匹配
    const auto& table = core::Settings::Instance().DisplayDefaults();
    for (const auto& e : table)
    {
        if (!e.builtin && ::_wcsicmp(e.key.c_str(), path.c_str()) == 0)
        {
            return e.key;
        }
    }

    return core::kDisplayKeyGlobal;
}

const core::DisplayDefault* MainWindow::CurrentDisplayEntry() const
{
    const auto& settings = core::Settings::Instance();
    const std::wstring key = ResolveDisplayKey(m_history.Current());
    const core::DisplayDefault* e = settings.FindDisplayDefault(key);
    if (e == nullptr)
    {
        e = settings.FindDisplayDefault(core::kDisplayKeyGlobal);
    }
    return e;
}

core::DisplayDefault* MainWindow::CurrentDisplayMutableEntry()
{
    auto& settings = core::Settings::Instance();
    const std::wstring key = ResolveDisplayKey(m_history.Current());
    core::DisplayDefault* e = settings.FindDisplayDefault(key);
    if (e == nullptr)
    {
        e = settings.FindDisplayDefault(core::kDisplayKeyGlobal);
    }
    return e;
}

void MainWindow::PersistDisplayViewMode(int mode)
{
    core::DisplayDefault* e = CurrentDisplayMutableEntry();
    if (e == nullptr || e->fixed)
    {
        return;  // 固定条目：右键改动只临时生效，不落盘
    }
    e->viewMode = mode;
}

void MainWindow::PersistDisplaySort(int column, bool ascending)
{
    core::DisplayDefault* e = CurrentDisplayMutableEntry();
    if (e == nullptr || e->fixed)
    {
        return;
    }
    e->sortColumn    = column;
    e->sortAscending = ascending;
}

void MainWindow::PersistDisplayGroup(core::GroupBy mode)
{
    core::DisplayDefault* e = CurrentDisplayMutableEntry();
    if (e == nullptr || e->fixed)
    {
        return;
    }
    e->groupBy = static_cast<int>(mode);
}

void MainWindow::ApplyDisplayDefaultsToCurrent()
{
    const core::DisplayDefault* entry = CurrentDisplayEntry();
    if (entry == nullptr)
    {
        return;
    }

    // 先把当前目录内存态按新表就位
    m_sortColumn    = entry->sortColumn;
    m_sortAscending = entry->sortAscending;
    m_groupBy       = static_cast<core::GroupBy>(entry->groupBy);
    m_viewMode      = static_cast<FileListView::ViewMode>(entry->viewMode);

    // 内存里按新排序 / 分组重排一遍数据，再把视图套到控件，不重新扫磁盘
    SortEntries();
    m_fileListView.SetSortState(m_sortColumn, m_sortAscending);
    ApplyViewMode(m_viewMode, false);
}

FileListView::ViewMode MainWindow::DefaultViewModeForCurrentPath() const
{
    const core::DisplayDefault* entry = CurrentDisplayEntry();
    if (entry == nullptr)
    {
        return FileListView::ViewMode::Details;
    }
    return static_cast<FileListView::ViewMode>(entry->viewMode);
}

void MainWindow::ApplyViewMode(FileListView::ViewMode mode, bool modeIsUserChoice)
{
    // 枚举进行中、槽里结果还没归属当前路径时，用户主动切视图整体忽略：
    // 不改视图内存态、不落盘、不切外观/布局，避免间隙把非详细视图记住、列头消失，
    // 等新结果落地后再按显示默认表恢复。内部恢复调用（modeIsUserChoice=false）不拦。
    if (modeIsUserChoice && !ResultReadyForInteraction())
    {
        return;
    }

    m_viewMode = mode;

    // 切到最左组（详细 / 小图标 / 列表）时记下这个具体视图，供 Ctrl+滚轮从平铺/大档退回该组时恢复；
    // 切到平铺、大图标、96/128/256 时不动基准。
    if (ViewStepIndex(mode) == 0)
    {
        m_baseGroupMode = mode;
    }

    // 当前位置是不是「此电脑」「控制面板」这类独立记忆的位置。
    // 只比路径字符串，零成本。
    const std::wstring locKey = ViewLocationKeyForPath(m_history.Current());

    if (locKey.empty())
    {
        // 普通目录：这就是"全局"那份视图，记下来，
        // 从位置页回到普通目录时按它恢复。
        m_globalViewMode = static_cast<int>(mode);
    }

    if (modeIsUserChoice)
    {
        // 用户从「查看」菜单亲手选的：按当前位置写回显示默认表；
        // 条目固定则只改内存、不落盘（Persist 内部判断）。
        PersistDisplayViewMode(static_cast<int>(mode));
        m_viewModeManual = true;
    }

    m_fileListView.SetViewMode(mode);

    // 详细信息视图带列头，其它视图没有列头——状态栏和布局要跟着变
    if (m_hWnd != nullptr)
    {
        LayoutChildren();
    }

    // 切到/切出平铺视图时，一行几格变了，「此电脑」的占位格要重补
    RefreshThisPcGrouping();

    // 普通目录：按新视图重算分组。切到大/小图标等非分组视图时剔掉标题/占位，
    // 退化为纯条目；切回详细/列表/平铺时再重新聚合插标题。此电脑走上面的
    // RefreshThisPcGrouping，不在这一段重算。
    // 枚举进行中槽里还是旧结果时，跳过这段重排刷表（外观视图模式已在上面切换），
    // 避免旧目录条目被刷出来，也顺带兜住 m_result 为空时的解引用。
    if (IsGroupingApplicable() && ResultReadyForInteraction())
    {
        // 重排前记下选中项和顶部行，SetResult 按行号恢复会错配，再按路径纠正一遍
        const std::vector<std::wstring> selectedPaths = m_fileListView.GetSelectedPaths();
        const std::wstring              topPath       = m_fileListView.GetTopItemPath();

        // 平铺 / 小图标按格宽算一行几格，补占位；详细 / 列表一行一条。
        const bool grid = (mode == FileListView::ViewMode::Tiles ||
                           mode == FileListView::ViewMode::SmallIcon);
        SortAndGroupEntries(m_result->entries, grid ? m_fileListView.TilesPerRow() : 1);
        m_fileListView.SetResult(CurrentResult());

        m_fileListView.SelectPaths(selectedPaths);
        if (!topPath.empty())
        {
            m_fileListView.EnsureVisiblePath(topPath);
        }
    }

    // 视图档位变了：状态栏右端 ＋/－ 按钮的置灰状态跟着刷新
    UpdateViewStepButtonsState();
}

// ----------------------------------------------------------------------------
// 按「视图档位链条」切一档
//
// 状态栏右端的 ＋/－ 按钮和 Ctrl+鼠标滚轮共用这一份逻辑：
//   链条：16px 组(详细/小图标/列表) → 平铺 → 大图标48 → 96 → 128 → 256
//   到顶（256）再放大、到最左组再缩小都停住不循环；
//   退回最左组时恢复离开前的具体视图（m_baseGroupMode）。
// ----------------------------------------------------------------------------
void MainWindow::StepViewZoom(bool zoomIn)
{
    int step = ViewStepIndex(m_viewMode);
    step = zoomIn ? (step + 1) : (step - 1);
    if (step < 0) step = 0;
    if (step > 5) step = 5;
    const FileListView::ViewMode target =
        (step == 0) ? m_baseGroupMode : ViewModeForStep(step);
    ApplyViewMode(target, true);
}

// ----------------------------------------------------------------------------
// 一下回到最小档（状态栏左侧的列表图标按钮）
//
// 「最小档」指档位链条的第 0 档，也就是平铺/大图之前那一组（详细 / 小图标 / 列表），
// 具体回到组里哪一个，看 m_baseGroupMode（离开该组前用的是详细就回详细、用的是小图标就回小图标），
// 不是强行切到「详细信息」。
// 如果当前已经在最小档，则什么都不用做（此时左边按钮本身也是置灰的）。
// ----------------------------------------------------------------------------
void MainWindow::StepViewToMinimum()
{
    if (ViewStepIndex(m_viewMode) == 0)
    {
        return;
    }

    ApplyViewMode(m_baseGroupMode, true);
}

// ----------------------------------------------------------------------------
// 刷新状态栏两个视图按钮的可用状态
//
// 到最高档（step == 5，256）时右边缩略图按钮置灰，到最左组（step == 0）时左边列表按钮置灰。
// 按钮还没创建时（启动早期）直接跳过。
// ----------------------------------------------------------------------------
void MainWindow::UpdateViewStepButtonsState()
{
    if (m_zoomInButton.Handle() == nullptr || m_zoomOutButton.Handle() == nullptr)
    {
        return;
    }

    const int step = ViewStepIndex(m_viewMode);
    ::EnableWindow(m_zoomInButton.Handle(),  (step < 5) ? TRUE : FALSE);
    ::EnableWindow(m_zoomOutButton.Handle(), (step > 0) ? TRUE : FALSE);
}

// ============================================================================
// 阶段 10：窗口状态记住 / 恢复
// ============================================================================

// ----------------------------------------------------------------------------
// 启动时恢复
//
// 只恢复"不影响正确性"的东西：左栏宽度、三列宽度、上次的查看模式。
// 窗口位置大小在 Create() 里就用了（那时候还没有 HWND，没法在这里做）。
//
// 查看模式分两种情况：
//   用户以前从「查看」菜单亲手选过 → 一直用他选的那个；
//   没选过 → 保持"按目录类型自动定"的老逻辑（这里不插手）。
// ----------------------------------------------------------------------------
void MainWindow::RestoreSavedLayout()
{
    core::Settings& settings = core::Settings::Instance();

    // ---- 左栏宽度 ----
    const int paneWidth = settings.PaneWidth();
    if (paneWidth > 0)
    {
        m_navWidth = paneWidth;
        Logger::Info(L"恢复左栏宽度：" + std::to_wstring(paneWidth));
    }

    // ---- 三列固定列宽度 ----
    const core::ColumnWidths& columns = settings.Columns();
    if (columns.valid)
    {
        m_fileListView.SetFixedColumnWidths(columns.time, columns.type, columns.size);
        Logger::Info(L"恢复列宽：修改日期=" + std::to_wstring(columns.time) +
                     L"，类型=" + std::to_wstring(columns.type) +
                     L"，大小=" + std::to_wstring(columns.size));
    }

    // ---- 查看模式 / 排序 / 分组：先取全局条目作初始内存态 ----
    // 进第一次目录时，进目录段会按当前位置的显示默认表再精确恢复一遍。
    const core::DisplayDefault* globalEntry =
        settings.FindDisplayDefault(core::kDisplayKeyGlobal);
    if (globalEntry != nullptr)
    {
        m_viewMode      = static_cast<FileListView::ViewMode>(globalEntry->viewMode);
        m_sortColumn    = globalEntry->sortColumn;
        m_sortAscending = globalEntry->sortAscending;
        m_groupBy       = static_cast<core::GroupBy>(globalEntry->groupBy);
    }
}

// ----------------------------------------------------------------------------
// 写进配置
//
// 什么时候调：
//   · 关窗口时（最后一次，记窗口位置）
//   · 拖完左栏分隔线松手时（记左栏宽度）
//   · 拖完表头列宽松手时（记三列宽度）
// ----------------------------------------------------------------------------
void MainWindow::SaveWindowState()
{
    if (m_hWnd == nullptr)
    {
        return;
    }

    core::Settings& settings = core::Settings::Instance();
    SaveTabSession();

    // ---- 窗口位置与大小 ----
    // 用 GetWindowPlacement 而不是 GetWindowRect：
    // 最大化时 GetWindowRect 拿到的是"铺满屏幕"的矩形，直接存下来的话
    // 下次先还原会变成一个占满屏幕的怪尺寸。GetWindowPlacement 的
    // rcNormalPosition 是"还原之后"的那个矩形，正是我们要记的。
    WINDOWPLACEMENT placement = {};
    placement.length = sizeof(placement);

    core::WindowState window;

    if (::GetWindowPlacement(m_hWnd, &placement))
    {
        window.x         = placement.rcNormalPosition.left;
        window.y         = placement.rcNormalPosition.top;
        window.width     = placement.rcNormalPosition.right - placement.rcNormalPosition.left;
        window.height    = placement.rcNormalPosition.bottom - placement.rcNormalPosition.top;
        window.maximized = (placement.showCmd == SW_SHOWMAXIMIZED);
    }
    else
    {
        RECT windowRect = {};
        ::GetWindowRect(m_hWnd, &windowRect);
        window.x      = windowRect.left;
        window.y      = windowRect.top;
        window.width  = windowRect.right - windowRect.left;
        window.height = windowRect.bottom - windowRect.top;
    }

    // 太小或者明显的异常值不存（免得配置文件写坏之后开出一个看不见的窗口）
    window.valid = (window.width >= 320 && window.height >= 240);

    if (window.valid)
    {
        settings.SetWindow(window);
    }

    // ---- 左栏宽度 ----
    if (m_navWidth > 0)
    {
        settings.SetPaneWidth(m_navWidth);
    }

    // ---- 三列固定列宽度 ----
    core::ColumnWidths columns;
    m_fileListView.GetFixedColumnWidths(columns.time, columns.type, columns.size);
    columns.valid = true;
    settings.SetColumns(columns);

    // ---- 查看 / 排序 / 分组：把当前位置的内存态同步进显示默认表 ----
    // 固定条目不会被覆盖（Persist 内部判断）；表随 settings.Save() 一起落盘。
    const std::wstring current = m_history.Current();
    PersistDisplayViewMode(static_cast<int>(m_fileListView.CurrentViewMode()));
    PersistDisplaySort(m_sortColumn, m_sortAscending);
    PersistDisplayGroup(m_groupBy);

    // ---- 上次停留的目录 ----
    if (!current.empty())
    {
        settings.SetLastFolder(current);
    }

    // ---- 需求八：记住当前回收站撤销分支（0 自动还原 / 1 跳转回收站） ----
    settings.SetRecycleBranch(m_recycleBranch);

    if (!settings.Save())
    {
        Logger::Warn(L"窗口状态保存失败（下次打开会是默认的样子）");
        return;
    }

    Logger::Info(L"窗口状态已保存：位置=" + std::to_wstring(window.x) + L"," +
                 std::to_wstring(window.y) + L"，大小=" + std::to_wstring(window.width) + L"x" +
                 std::to_wstring(window.height) +
                 (window.maximized ? L"（最大化）" : L"") +
                 L"，左栏=" + std::to_wstring(m_navWidth) +
                 L"，目录=" + current);
}

// ============================================================================
// 重命名
// ============================================================================

void MainWindow::DoRename(size_t index, const std::wstring& newName)
{
    // 防御：回收站条目不支持重命名，绕过入口直接改名也在此挡掉。
    if (IsRecycleBinPath())
    {
        return;
    }

    std::wstring oldPath = m_fileListView.ItemPath(index);
    std::wstring oldName = m_fileListView.ItemName(index);

    if (oldPath.empty() || newName.empty())
    {
        return;
    }

    // 名字压根没变，什么都不用做
    if (_wcsicmp(oldName.c_str(), newName.c_str()) == 0)
    {
        return;
    }

    HRESULT hr = shellops::RenameItem(oldPath, newName, m_hWnd);

    if (FAILED(hr))
    {
        Logger::Error(L"重命名失败：" + oldName + L" → " + newName +
                      L"，" + Logger::FormatHresult(hr));
        // 失败了列表里还显示着编辑器里的新名字，重扫一遍回到真实状态
        RefreshCurrentFolder();
        return;
    }

    // 返回成功码也可能是被「跳过」：这一项没改成，文件仍旧名。重名时新路径本就
    // 存在（那个同名文件），不能查新路径；改查旧路径是否已消失——旧路径还在就
    // 说明没改成，按失败重扫回旧名，也不记撤销栈。
    const DWORD oldAttr = ::GetFileAttributesW(oldPath.c_str());
    if (oldAttr != INVALID_FILE_ATTRIBUTES)
    {
        Logger::Error(L"重命名未生效（被跳过）：" + oldName + L" → " + newName);
        RefreshCurrentFolder();
        return;
    }

    Logger::Info(L"重命名成功：" + oldName + L" → " + newName);

    // 记进撤销栈：撤销「重命名」就是把这个新名字改回 oldName
    {
        UndoRecord record;
        record.kind        = UndoKind::Rename;
        record.beforePaths.assign(1, oldPath);
        record.afterPaths.assign(1, NavigationHistory::ParentPath(oldPath) + L"\\" + newName);
        PushUndoRecord(record);
    }

    // 局部更新：只改这一行的名字和路径，再按新的名字重新排一下，不重扫目录
    std::shared_ptr<shell::EnumerateResult> result = CurrentResult();

    if (result != nullptr)
    {
        size_t slash = oldPath.find_last_of(L"\\/");
        std::wstring parent = (slash == std::wstring::npos)
                              ? std::wstring()
                              : oldPath.substr(0, slash + 1);

        std::wstring newPath;
        for (auto& entry : result->entries)
        {
            if (_wcsicmp(entry.fullPath.c_str(), oldPath.c_str()) == 0)
            {
                entry.name     = newName;
                entry.fullPath = parent + newName;
                newPath        = entry.fullPath;
                break;
            }
        }

        SortEntries();
        m_fileListView.SetSortState(m_sortColumn, m_sortAscending);
        m_fileListView.SetResult(result);

        // 改名后条目按新名字参与排序、可能挪到新行；按新路径把它重新选中并保持可见
        if (!newPath.empty())
        {
            m_fileListView.SelectPaths({ newPath });
            m_fileListView.EnsureVisiblePath(newPath);
        }

        UpdateTitle();
        UpdateStatusBar();
    }
}

// ============================================================================
// 拖放：注册 / 注销接收目标
//
// 注册位置：
//   · 文件列表 —— 拖进来的东西落在「当前目录」
//   · 左栏树   —— 拖到哪个硬盘/文件夹节点上，就落在那个目录
//   · 地址栏   —— 压在某段面包屑上，落在那一段对应的目录
//   · 标签栏   —— 主窗口本身；压在某个标签上悬停 300ms 先切过去，松手落该标签目录
// ============================================================================

// 标签栏拖放：更新悬停标签并管理延时切换定时器。
//
// DragOver 是高频回调，这里只在「命中标签编号变化」时才重置定时器；
// 命中同一个标签期间定时器一直跑，到点切过去，避免滑过误触。
void MainWindow::UpdateTabDropHover(POINT ptClient, bool acceptable)
{
    int hit = -1;

    if (acceptable && ptClient.y >= 0 && ptClient.y < TabBarHeight())
    {
        bool closeButton = false;
        hit = HitTestTab(ptClient, closeButton);

        // 压在关闭按钮上不算拖放落点；编号越界也不算
        if (closeButton || hit < 0 || hit >= static_cast<int>(m_tabs.size()))
        {
            hit = -1;
        }
        else if (!shell::IsFileSystemPath(m_tabs[hit].path))
        {
            // 虚拟标签（此电脑、控制面板这类）不可放置，不参与悬停切换
            hit = -1;
        }
    }

    if (hit == m_dropHoverTab)
    {
        return;   // 悬停标签没变：不动定时器，也不重绘
    }

    const int oldHover = m_dropHoverTab;
    m_dropHoverTab     = hit;

    ::KillTimer(m_hWnd, kDropSwitchTimerId);

    if (hit >= 0)
    {
        // 起延时定时器：到点才 ActivateTab；等待期间只点亮标签
        ::SetTimer(m_hWnd, kDropSwitchTimerId, kDropSwitchDelayMs, nullptr);
    }

    if (oldHover != m_dropHoverTab)
    {
        ::InvalidateRect(m_hWnd, nullptr, FALSE);
    }
}

// 清掉标签栏拖放悬停状态：停定时器、清高亮、重绘。拖离、松手、放完都走这里。
void MainWindow::ClearTabDropHover()
{
    if (m_dropHoverTab < 0)
    {
        return;
    }

    ::KillTimer(m_hWnd, kDropSwitchTimerId);
    m_dropHoverTab = -1;
    ::InvalidateRect(m_hWnd, nullptr, FALSE);
}

void MainWindow::RegisterDropTargets()
{
    // ---- 文件列表 ----
    shell::DropTargetCallbacks listCallbacks;

    listCallbacks.ResolveTargetDirectory = [this](POINT ptClient) -> std::wstring
    {
        // ------------------------------------------------------------------
        // 压缩包内部（zip / rar / 7z / tar，不分格式）：整个列表都不接受放置
        //
        // 返回空串就是对拖拽那边说"这里不能放"：系统给禁止光标、提示条也显示
        // 「⊘ 不能放到 此处」，松手不落地（和资源管理器表现一致）。
        //
        // 以前 zip 被单独当成"内部可写"放行了，结果拖到 zip 内部空白区或文件夹上，
        // 光标显示能复制、松手才弹错 —— 压缩包其实是只读的，不分格式一律不接受。
        // ------------------------------------------------------------------
        if (m_currentIsContainer)
        {
            return std::wstring();
        }

        RECT clientRect = {};
        if (!::GetClientRect(m_fileListView.Handle(), &clientRect))
        {
            return std::wstring();
        }

        // 落在列表客户区外就不接受
        if (ptClient.x < clientRect.left || ptClient.x >= clientRect.right ||
            ptClient.y < clientRect.top || ptClient.y >= clientRect.bottom)
        {
            return std::wstring();
        }

        // 先看是不是压在某一行文件夹上：是就把那个文件夹当落点，
        // 这样"拖到列表里的某个文件夹图标上"就会放进那个文件夹（和资源管理器一致）
        std::wstring folderPath = m_fileListView.HitTestFolderPath(ptClient);
        if (!folderPath.empty())
        {
            return folderPath;
        }

        // 压在文件行上或者压空白处：放进当前目录
        //
        // 但当前目录本身不是真目录时（「此电脑」「控制面板」「网络」「库」「回收站」
        // 这些虚拟文件夹，以及「主文件夹」这种容器视图）往空白处放什么都不合适：
        // 返回空串，拖拽那边给禁止光标、提示条显示「⊘ 不能放到 此处」。
        // 压在里面的文件夹图标上照旧可以放（那才是真目录）。
        const std::wstring currentPath = m_history.Current();
        if (!shell::IsFileSystemPath(currentPath))
        {
            return std::wstring();
        }

        return currentPath;
    };

    // 拖动过程中把"鼠标正压着的那个文件夹"高亮出来（系统自带的拖放高亮效果）
    listCallbacks.DragOverFeedback = [this](POINT ptClient, bool acceptable)
    {
        std::wstring folderPath;
        if (acceptable)
        {
            folderPath = m_fileListView.HitTestFolderPath(ptClient);
        }
        m_fileListView.SetDropHighlight(folderPath);
    };

    listCallbacks.PerformDrop = [this](const std::vector<std::wstring>& sources,
                                       const std::wstring& targetDirectory,
                                       DWORD effect, bool createShortcut)
    {
        PerformDropFromOutside(sources, targetDirectory, effect, createShortcut);
    };

    shell::RegisterWindowDropTarget(m_fileListView.Handle(), listCallbacks);

    // ---- 左栏 ----
    shell::DropTargetCallbacks treeCallbacks;

    // 拖到左栏固定区时的"落点标记"：用一个不会和真实路径撞车的假名称，
    // 放到 PerformDrop 里就能分清"这是要固定"还是"这是要放进某个文件夹"
    static const std::wstring kPinnedMarker = L"::PINNED";

    treeCallbacks.ResolveTargetDirectory = [this](POINT ptClient) -> std::wstring
    {
        // 先看是否压在具体节点上（固定区里的每一项也是一个节点）
        //
        // 这里的顺序很关键：固定区不是"整块都算添加到常用"。
        // 压在固定区里的文件夹上，应该跟普通文件夹一样把东西放进去；
        // 只有压在固定区的空白处，才是"添加一个常用项"。
        std::wstring path = m_navigationPane.HitTestPath(ptClient);

        if (!path.empty())
        {
            DWORD attributes = ::GetFileAttributesW(path.c_str());

            if (attributes != INVALID_FILE_ATTRIBUTES &&
                (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            {
                return path;   // 目录：落点就是这个目录
            }

            // 压在了一个「文件」节点上（比如固定进来的程序、文档）：往里放没有意义
            return std::wstring();
        }

        // 没压在任何节点上：落在固定区空白处 → 添加一个常用项
        if (m_navigationPane.IsInPinnedArea(ptClient))
        {
            return kPinnedMarker;
        }

        return std::wstring();
    };

    // 固定区空白处的提示语不是"复制到 xxx"，而是"添加到常用"
    treeCallbacks.ResolveDropHint = [this](POINT ptScreen, std::wstring& actionText,
                                           std::wstring& targetName) -> bool
    {
        POINT clientPoint = ptScreen;
        ::ScreenToClient(m_navigationPane.Handle(), &clientPoint);

        // 压在某个节点上：交给默认的「复制到/移动到 目录名」
        if (!m_navigationPane.HitTestPath(clientPoint).empty())
        {
            return false;
        }

        if (!m_navigationPane.IsInPinnedArea(clientPoint))
        {
            return false;
        }

        actionText = L"添加到";
        targetName = L"常用";
        return true;
    };

    treeCallbacks.PerformDrop = [this](const std::vector<std::wstring>& sources,
                                       const std::wstring& targetDirectory,
                                       DWORD effect, bool createShortcut)
    {
        if (targetDirectory == kPinnedMarker)
        {
            // 拖进固定区：只记一个快捷入口，文件本身原地不动
            AddPinnedItems(sources);
            return;
        }

        PerformDropFromOutside(sources, targetDirectory, effect, createShortcut);
    };

    // 拖动过程中的反馈
    treeCallbacks.DragOverFeedback = [this](POINT ptClient, bool acceptable)
    {
        // 固定区没有"放进哪个目录"的概念，这里不点亮任何行
        if (acceptable && m_navigationPane.IsInPinnedArea(ptClient))
        {
            m_navigationPane.SetDropHighlight(nullptr);
            return;
        }

        HTREEITEM item = acceptable ? m_navigationPane.HitTestDroppableItem(ptClient) : nullptr;
        m_navigationPane.SetDropHighlight(item);
    };

    shell::RegisterWindowDropTarget(m_navigationPane.Handle(), treeCallbacks);

    // ---- 地址栏（面包屑）----
    //
    // 地址栏的每一段都是一个真目录（C: > Users > xxx），所以拖文件压在某一段上，
    // 语义就是"放进那一段对应的目录"，跟资源管理器把文件拖到面包屑上一样。
    // 段与段之间的箭头、末尾空白不接受。
    shell::DropTargetCallbacks addressCallbacks;

    addressCallbacks.ResolveTargetDirectory = [this](POINT ptClient) -> std::wstring
    {
        const std::wstring path = m_addressBar.HitTestPath(ptClient);

        // 面包屑的段必须是真目录：在「此电脑」这类虚拟视图里整条只有一个虚拟段，
        // 拖上去没有落脚点，一律不接受
        if (!shell::IsFileSystemPath(path))
        {
            return std::wstring();
        }

        return path;
    };

    addressCallbacks.PerformDrop = [this](const std::vector<std::wstring>& sources,
                                          const std::wstring& targetDirectory,
                                          DWORD effect, bool createShortcut)
    {
        PerformDropFromOutside(sources, targetDirectory, effect, createShortcut);
    };

    addressCallbacks.DragOverFeedback = [this](POINT ptClient, bool acceptable)
    {
        // 拖动时把落点那一段用浅蓝点亮，松手前就能看清会落到哪
        m_addressBar.UpdateDropHighlight(ptClient, acceptable);
    };

    shell::RegisterWindowDropTarget(m_addressBar.Handle(), addressCallbacks);

    // ---- 标签栏（主窗口客户区顶部）----
    //
    // 标签栏不是独立子窗口，画在主窗口上；拖到这里子窗口没盖住，命中主窗口这套。
    // 压在某个标签上悬停约 300ms 先切过去，松手再落到该标签对应的目录。
    shell::DropTargetCallbacks tabBarCallbacks;

    tabBarCallbacks.ResolveTargetDirectory = [this](POINT ptClient) -> std::wstring
    {
        if (!core::Settings::Instance().TabsEnabled() || m_tabs.empty())
        {
            return std::wstring();
        }

        // 只认标签栏这一条带；下面的列表/左栏区域由各自注册的目标处理
        if (ptClient.y < 0 || ptClient.y >= TabBarHeight())
        {
            return std::wstring();
        }

        bool closeButton = false;
        const int index = HitTestTab(ptClient, closeButton);
        if (index < 0 || closeButton || index >= static_cast<int>(m_tabs.size()))
        {
            return std::wstring();
        }

        const std::wstring& path = m_tabs[index].path;
        if (!shell::IsFileSystemPath(path))
        {
            return std::wstring();
        }

        return path;
    };

    tabBarCallbacks.DragOverFeedback = [this](POINT ptClient, bool acceptable)
    {
        UpdateTabDropHover(ptClient, acceptable);
    };

    tabBarCallbacks.PerformDrop = [this](const std::vector<std::wstring>& sources,
                                          const std::wstring& targetDirectory,
                                          DWORD effect, bool createShortcut)
    {
        ClearTabDropHover();
        PerformDropFromOutside(sources, targetDirectory, effect, createShortcut);
    };

    shell::RegisterWindowDropTarget(m_hWnd, tabBarCallbacks);
}

// ============================================================================
// 左栏固定区
// ============================================================================

// 左栏点了一项：是目录就进去，是程序 / 快捷方式就启动它
void MainWindow::OpenPinnedOrFolder(const std::wstring& path, bool isFolderLike)
{
    if (path.empty())
    {
        return;
    }

    // 目录类节点（常用位置 / 盘根 / 配置标记为文件夹的固定项）：直接进后台枚举，
    // 点击时不再回磁盘查属性，避免首次进入掉线网络盘主线程被 SMB 超时卡住。
    if (isFolderLike)
    {
        // 左栏最上面那几个「常用位置」（桌面/下载/文档/图片/音乐）：
        // 点它们进去以后，地址栏显示名字（「文档」）、向上回「主文件夹」，
        // 和从主文件夹里双击进去的表现一致。
        // 其它目录（硬盘、固定区里的文件夹）不受影响，向上还是走真实父目录。
        std::wstring displayName;

        if (shell::KnownFolderDisplayName(path, displayName))
        {
            RecordNavigationOrigin(path, displayName, shell::kTopDesktopPath);
        }

        NavigateToPath(path);
        return;
    }

    // 程序 / 文档类固定项：交给系统按关联启动（.exe / .lnk 效果和双击一样）
    HINSTANCE result = ::ShellExecuteW(m_hWnd, L"open", path.c_str(),
                                      nullptr, nullptr, SW_SHOWNORMAL);

    if (reinterpret_cast<INT_PTR>(result) <= 32)
    {
        Logger::Warn(L"左栏启动失败：" + path);
    }
    else
    {
        Logger::Info(L"左栏启动：" + path);
    }
}

void MainWindow::AddPinnedItems(const std::vector<std::wstring>& sources)
{
    bool changed = false;
    int  ignored = 0;

    for (const std::wstring& path : sources)
    {
        DWORD attributes = ::GetFileAttributesW(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES)
        {
            ++ignored;
            continue;
        }

        core::PinnedItem item;
        item.path     = path;
        item.isFolder = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;

        // 不再限制类型：文件夹、程序、普通文档都能固定到常用（用户要求放开）

        // 显示名取路径末段；"C:\" 这种把尾部反斜杠去掉
        size_t lastSlash = path.find_last_of(L'\\');
        item.name = (lastSlash == std::wstring::npos) ? path : path.substr(lastSlash + 1);

        while (!item.name.empty() && item.name.back() == L'\\')
        {
            item.name.pop_back();
        }

        if (item.name.empty())
        {
            ++ignored;
            continue;
        }

        if (core::Settings::Instance().AddPinned(item))
        {
            changed = true;
            Logger::Info(L"固定：" + item.name + L"（" + item.path + L"）");
        }
    }

    if (!changed)
    {
        Logger::Info(L"拖进固定区的内容里没有可固定的项（忽略 " +
                     std::to_wstring(ignored) + L" 项）");
        return;
    }

    core::Settings::Instance().Save();

    // 整栏重建后把选中状态补回来（重建会把选中清掉）
    m_navigationPane.SetPinnedItems(core::Settings::Instance().PinnedItems());
    m_navigationPane.SelectFolderPath(m_history.Current());
}

void MainWindow::UnregisterDropTargets()
{
    shell::UnregisterWindowDropTarget(m_fileListView.Handle());
    shell::UnregisterWindowDropTarget(m_navigationPane.Handle());
    shell::UnregisterWindowDropTarget(m_addressBar.Handle());
    shell::UnregisterWindowDropTarget(m_hWnd);

    // 注销时一并停掉标签栏悬停切换定时器，避免拖放会话残留
    ::KillTimer(m_hWnd, kDropSwitchTimerId);
    m_dropHoverTab = -1;
}

// ============================================================================
// 拖放：真正把东西放进去
//
// 三种情况：
//   · 按住 Alt 拖     → 在目标目录里建快捷方式（.lnk）
//   · 同盘拖 / 按 Shift → 移动
//   · 跨盘拖 / 按 Ctrl  → 复制
// 具体用哪个效果，放置目标那边已经算好了，这里照着执行。
// ============================================================================

void MainWindow::PerformDropFromOutside(const std::vector<std::wstring>& sources,
                                        const std::wstring&              targetDirectory,
                                        DWORD                            effect,
                                        bool                             createShortcut)
{
    if (sources.empty() || targetDirectory.empty())
    {
        return;
    }

    // 把「源就在目标目录里」的项剔掉：自己往自己里放没有意义，还会弹一堆错。
    //
    // 但要注意「复制」这种效果是有意义的：资源管理器在同目录里 Ctrl 拖，
    // 会当场生成一份「xxx - 副本」，我们也要一样，所以只有「移动」才剔。
    const bool copying = (effect & DROPEFFECT_COPY) != 0;

    std::vector<std::wstring> usableSources;
    usableSources.reserve(sources.size());

    for (const auto& source : sources)
    {
        const bool sameDirectory =
            (::_wcsicmp(NavigationHistory::ParentPath(source).c_str(),
                        targetDirectory.c_str()) == 0);

        if (sameDirectory && !copying)
        {
            continue;
        }

        // 目标就是源自己、或者目标在源的里面（拖文件夹到自己身上 / 自己肚子里）：
        // 复制和移动在系统层面都做不了（IFileOperation 会报"不能把文件夹移到自身或子文件夹"
        // 并弹它自己的错误框），所以这里再剔一遍。
        // 建快捷方式（Alt）例外——在文件夹自己里面建一个指向自己的 .lnk 是合法的。
        if (!createShortcut && shell::IsSelfOrDescendantPath(targetDirectory, source))
        {
            continue;
        }

        usableSources.push_back(source);
    }

    if (usableSources.empty())
    {
        Logger::Warn(L"拖放的源和目标是同一个目录（移动对自己没意义），忽略");
        return;
    }

    // 只读压缩包内部不接受放置。
    // 界面上（列表的落点判定）已经给了禁止光标，这里是第二道保险：
    // 万一从别的入口（左栏树、以后的新入口）进来，也不要真去白跑一次文件操作。
    if (!shell::IsWritableTargetDirectory(targetDirectory))
    {
        Logger::Warn(L"拖放目标是只读压缩包内部，忽略：" + targetDirectory);
        return;
    }

    // 落点必须是真目录（zip 内部的 C:\a.zip\sub 也算 —— 那是可写容器路径）。
    // 虚拟文件夹（此电脑、控制面板、网络、库、回收站、主文件夹视图）放不进东西，
    // 上面三个入口都判过一遍了，这里再兜一道，防止以后新增入口绕过拖动阶段。
    if (!shell::IsFileSystemPath(targetDirectory))
    {
        Logger::Warn(L"拖放目标不是真实目录，忽略：" + targetDirectory);
        return;
    }

    HWND owner = m_hWnd;

    Logger::Info(L"接收拖放：" + std::to_wstring(usableSources.size()) + L" 项 → " +
                 targetDirectory + (createShortcut ? L"（建快捷方式）" : L"") +
                 L"，效果=" + std::to_wstring(effect));

    // ------------------------------------------------------------
    // 建快捷方式（Alt 拖动）
    // ------------------------------------------------------------
    if (createShortcut)
    {
        // 完成后按"复制"的路径刷新；这类操作不记源路径（和原行为一致）
        auto job = std::make_shared<FileOperationJob>();
        job->kind            = FileOperationKind::Copy;
        job->targetDirectory = targetDirectory;

        StartFileOperation(job, [usableSources, targetDirectory]() -> HRESULT
        {
            HRESULT lastResult = S_OK;

            for (const auto& source : usableSources)
            {
                // 取文件名（去掉目录部分）
                size_t slashPos = source.find_last_of(L"\\/");
                std::wstring fileName =
                    (slashPos == std::wstring::npos) ? source : source.substr(slashPos + 1);

                // 盘符根（C:\、D:\）没有"最后一段"，按上面的算法会得到空名字，
                // 最后生成一个叫 ".lnk" 的怪文件。这里单独起名：卷标 + 盘符，
                // 没卷标就叫「本地磁盘 (C)」，和资源管理器里给盘符起的名字一致。
                // （GetVolumeInformation 在后台线程里跑，网络盘慢也不卡界面）
                if (fileName.empty() && shell::IsDriveRootPath(source))
                {
                    wchar_t volumeName[MAX_PATH] = {};

                    if (::GetVolumeInformationW(source.c_str(), volumeName, MAX_PATH,
                                                nullptr, nullptr, nullptr, nullptr, 0) &&
                        volumeName[0] != L'\0')
                    {
                        fileName = std::wstring(volumeName) + L" (" + source[0] + L")";
                    }
                    else
                    {
                        fileName = std::wstring(L"本地磁盘 (") + source[0] + L")";
                    }
                }

                std::wstring linkPath = targetDirectory + L"\\" + fileName + L".lnk";

                // 重名就往后加 (2)(3)…，不覆盖已有的快捷方式
                int suffix = 2;
                while (::GetFileAttributesW(linkPath.c_str()) != INVALID_FILE_ATTRIBUTES)
                {
                    linkPath = targetDirectory + L"\\" + fileName +
                               L" (" + std::to_wstring(suffix) + L").lnk";
                    ++suffix;
                }

                HRESULT hr = shellops::CreateShortcut(source, linkPath);
                if (FAILED(hr))
                {
                    lastResult = hr;
                    Logger::Warn(L"建快捷方式失败：" + linkPath +
                                 L"，" + Logger::FormatHresult(static_cast<long>(hr)));
                }
            }

            return lastResult;
        });

        m_selectNewAfterEnum = true;
        return;
    }

    // ------------------------------------------------------------
    // 移动 / 复制
    // ------------------------------------------------------------
    bool isMove = (effect == DROPEFFECT_MOVE);

    auto job = std::make_shared<FileOperationJob>();
    job->kind            = isMove ? FileOperationKind::Move : FileOperationKind::Copy;
    job->sourcePaths     = usableSources;
    job->targetDirectory = targetDirectory;   // 撤销时要按这个目录算"放到了哪"

    // 复制时由后台线程回传真实副本路径（同目录复制带「 - 副本」后缀）；移动置空。
    auto copyResults = std::make_shared<std::vector<std::wstring>>();
    job->copyResults = isMove ? nullptr : copyResults;

    StartFileOperation(job, [usableSources, targetDirectory, owner, isMove, copyResults, job]() -> HRESULT
    {
        return isMove
               ? shellops::MoveItems(usableSources, targetDirectory, owner, &job->opResult)
               : shellops::CopyItems(usableSources, targetDirectory, owner, copyResults.get(), &job->opResult);
    });

    // 目标目录正好是当前显示的目录，完成刷新后要选中新出现的项
    if (::_wcsicmp(targetDirectory.c_str(), m_history.Current().c_str()) == 0)
    {
        m_selectNewAfterEnum = true;
    }
}

void MainWindow::DoNewFolder()
{
    std::wstring current = m_history.Current();
    if (current.empty())
    {
        return;
    }

    std::wstring created;
    HRESULT hr = shellops::CreateNewFolder(current, created);

    if (SUCCEEDED(hr))
    {
        Logger::Info(L"新建文件夹成功：" + created);

        // 记进撤销栈：撤销「新建」= 把这个刚建的文件夹删掉
        {
            UndoRecord record;
            record.kind = UndoKind::Create;
            record.afterPaths.assign(1, created);
            PushUndoRecord(record);
        }

        // 不做局部插入：局部往快照里插一条而不整表对齐，会让控件命中行号和快照
        // 下标错位一位（双击新项打开下一项，排在末尾则双击无反应）。改为和粘贴完成
        // 一样全量重扫一次，控件与快照重新对齐；重扫完成后按路径选中新项并进改名。
        m_pendingSelection    = { created };
        m_renameNewAfterEnum  = true;
        RefreshCurrentFolder();

        Logger::Info(L"新建文件夹后触发重扫对齐：" + created);
    }
    else
    {
        Logger::Error(L"新建文件夹失败：" + Logger::FormatHresult(hr));
    }
}

// ============================================================================
// 「此电脑」分组
//
// entries：排序之后的原始条目（进来时不含标题行/占位格）
// perRow ：平铺视图一行能并排几格；其它视图传 1（不需要占位格）
//
// 四组（从上到下）：
//   1. 文件夹      —— 无盘符、有真实磁盘路径的目录；组内先排六个优先项
//                      （桌面/文档/下载/图片/音乐/视频），其余按名字排后面；
//   2. 设备和驱动器 —— 有盘符的固定盘 / U 盘 / 光驱，按盘符字母排；
//   3. 网络位置     —— 有盘符的网络盘（DRIVE_REMOTE），按盘符字母排；
//   4. 其他         —— 上面都归不进去的兜底（无盘符纯虚拟项等），按名字排。
// 某组为空就不插那行标题，免得出现空组。
//
// 归类只看形态（有没有盘符、是不是真实路径、是不是目录），不按文件夹
// 功能 / 产品名识别；映射成盘符的网络网盘和普通网络盘一样归「网络位置」。
//
// 占位格是给平铺视图用的：标题只占一格，后面补 perRow-1 个空格把它顶成
// 独占一行；每组末尾如果没把行填满，也要补齐，否则下一组标题会挤在半行上。
// ============================================================================
static void BuildThisPcGrouped(std::vector<shell::ShellEntry>& entries, int perRow)
{
    if (perRow < 1)
    {
        perRow = 1;
    }

    // 文件夹组条目：连同六个优先项的顺序号一起存；非优先项 order 记 -1，
    // 排序时落到六个后面，再按名字排。
    struct FolderItem
    {
        shell::ShellEntry entry;
        int               order;
    };

    std::vector<FolderItem>        folders;        // 文件夹（最上一组）
    std::vector<shell::ShellEntry> localDrives;   // 设备和驱动器
    std::vector<shell::ShellEntry> networkDrives; // 网络位置
    std::vector<shell::ShellEntry> others;         // 其他（兜底）

    for (auto& entry : entries)
    {
        // 幂等：传进来的可能是"上次已经分好组"的列表（含标题行和占位格）。
        // 这里先剔掉它们再重新分，否则标题会被当成真实条目再插一遍——
        // 列表视图下就会看到两行同名标题。
        if (entry.isGroupHeader || entry.isSpacer)
        {
            continue;
        }

        if (entry.driveLetter != 0)
        {
            // 有盘符：网络盘归网络位置，其余（固定盘 / U 盘 / 光驱）归设备和驱动器
            if (entry.driveType == DRIVE_REMOTE)
            {
                networkDrives.push_back(std::move(entry));
            }
            else
            {
                localDrives.push_back(std::move(entry));
            }
            continue;
        }

        // 无盘符：真实磁盘路径上的目录 → 文件夹组；其余纯虚拟项 → 其他
        if (entry.isFolder && shell::IsFileSystemPath(entry.fullPath))
        {
            const int order = shell::KnownFolderOrder(entry.fullPath);
            folders.push_back(FolderItem{ std::move(entry), order });
        }
        else
        {
            others.push_back(std::move(entry));
        }
    }

    // 文件夹组排序：优先项按固定序号 0..5 在前；非优先项（order=-1）落到
    // 同一档（记 6），档内按名字自然排序；同档保持原相对顺序。
    std::stable_sort(folders.begin(), folders.end(),
                     [](const FolderItem& left, const FolderItem& right)
                     {
                         const int leftOrder  = left.order  < 0 ? 6 : left.order;
                         const int rightOrder = right.order < 0 ? 6 : right.order;
                         if (leftOrder != rightOrder)
                         {
                             return leftOrder < rightOrder;
                         }
                         return ::StrCmpLogicalW(left.entry.name.c_str(),
                                                 right.entry.name.c_str()) < 0;
                     });

    // 驱动器两组按盘符字母升序（C、D、E…），不按卷标名字排；
    // 同盘符不会重复，名字仅作兜底保证稳定。
    auto byDriveLetter = [](const shell::ShellEntry& a, const shell::ShellEntry& b)
    {
        if (a.driveLetter != b.driveLetter)
        {
            return a.driveLetter < b.driveLetter;
        }
        return ::StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
    };
    std::stable_sort(localDrives.begin(), localDrives.end(), byDriveLetter);
    std::stable_sort(networkDrives.begin(), networkDrives.end(), byDriveLetter);

    // 其他组按名字自然排序
    std::stable_sort(others.begin(), others.end(),
                     [](const shell::ShellEntry& a, const shell::ShellEntry& b)
                     {
                         return ::StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
                     });

    std::vector<shell::ShellEntry> grouped;
    grouped.reserve(entries.size() + 8);

    // 插一个组标题；平铺视图下再补上占位格，把这一行剩下的位置填掉
    auto pushHeader = [&grouped, perRow](const wchar_t* text)
    {
        shell::ShellEntry header;
        header.name          = text;
        header.isGroupHeader = true;
        grouped.push_back(std::move(header));

        for (int i = 1; i < perRow; ++i)
        {
            shell::ShellEntry spacer;
            spacer.isSpacer = true;
            grouped.push_back(std::move(spacer));
        }
    };

    // 这一组的最后一行如果没填满，补几个占位格；
    // 否则下一组的标题会挤到这一行的空位上
    auto padLastRow = [&grouped, perRow](size_t itemCount)
    {
        const int remainder = static_cast<int>(itemCount % static_cast<size_t>(perRow));

        if (remainder != 0)
        {
            for (int i = remainder; i < perRow; ++i)
            {
                shell::ShellEntry spacer;
                spacer.isSpacer = true;
                grouped.push_back(std::move(spacer));
            }
        }
    };

    // 1) 文件夹组（最上面）
    if (!folders.empty())
    {
        pushHeader(L"文件夹");

        for (auto& item : folders)
        {
            grouped.push_back(std::move(item.entry));
        }

        padLastRow(folders.size());
    }

    // 2) 设备和驱动器
    if (!localDrives.empty())
    {
        pushHeader(L"设备和驱动器");

        for (auto& entry : localDrives)
        {
            grouped.push_back(std::move(entry));
        }

        padLastRow(localDrives.size());
    }

    // 3) 网络位置
    if (!networkDrives.empty())
    {
        pushHeader(L"网络位置");

        for (auto& entry : networkDrives)
        {
            grouped.push_back(std::move(entry));
        }

        padLastRow(networkDrives.size());
    }

    // 4) 其他（最后一组，末尾不用再补占位格）
    if (!others.empty())
    {
        pushHeader(L"其他");

        for (auto& entry : others)
        {
            grouped.push_back(std::move(entry));
        }
    }

    // 顺手记一笔，方便核对"到底枚举出几项、分了几组"
    Logger::Info(L"此电脑分组完成：文件夹 " + std::to_wstring(folders.size()) +
                 L" 个、设备 " + std::to_wstring(localDrives.size()) +
                 L" 个、网络 " + std::to_wstring(networkDrives.size()) +
                 L" 个、其他 " + std::to_wstring(others.size()) +
                 L" 个、一行 " + std::to_wstring(perRow) + L" 格、总行数 " +
                 std::to_wstring(grouped.size()));

    entries = std::move(grouped);
}

// ---------------------------------------------------------------------------
// 窗口尺寸 / 视图变化之后，按控件真实列数重排「此电脑」的分组标题行
//
// 只在"列数变了"的时候才重排（拖窗口跨过一格宽度边界时才触发），
// 平时什么都不做。
// ---------------------------------------------------------------------------
void MainWindow::RefreshThisPcGrouping()
{
    if (m_hWnd == nullptr)
    {
        return;
    }

    if (_wcsicmp(m_history.Current().c_str(), shell::kThisPcPath) != 0)
    {
        return;
    }

    std::shared_ptr<shell::EnumerateResult> result = CurrentResult();
    if (result == nullptr || result->entries.empty())
    {
        return;
    }

    const bool tilesView = (m_fileListView.CurrentViewMode() == FileListView::ViewMode::Tiles);
    const int  perRow    = tilesView ? m_fileListView.TilesPerRow() : 1;

    if (perRow == m_thisPcPerRow)
    {
        return;     // 列数没变，不用动
    }

    // 把上次插的标题/占位格剔掉，只留真实条目，再按新列数重建
    std::vector<shell::ShellEntry> raw;
    raw.reserve(result->entries.size());

    for (const auto& entry : result->entries)
    {
        if (!entry.isGroupHeader && !entry.isSpacer)
        {
            raw.push_back(entry);
        }
    }

    if (raw.empty())
    {
        return;
    }

    BuildThisPcGrouped(raw, perRow);

    result->entries = std::move(raw);
    m_thisPcPerRow  = perRow;

    // SetResult 内部会自己记住选中项和滚动位置，再按路径恢复
    m_fileListView.SetResult(result);

    Logger::Info(L"此电脑分组按新列数重排：一行 " + std::to_wstring(perRow) + L" 格");
}

// ----------------------------------------------------------------------------
// 枚举失败：路径在 %TEMP%\Yexp\ 下 = 临时解压缓存被清理了
//
// 场景：双击压缩包里的文件，程序把它解到 %TEMP%\Yexp\...\ 再打开；
// 之后磁盘清理/本程序的缓存清理把目录删了，窗口却还停在那条已经不存在的路径上。
// 不处理的话，每次刷新/目录监视都会再枚举一次、再失败一次，日志里刷一串
// 0x80070002（用户看到的就是日志暴涨、窗口卡在一个空目录）。
//
// 处理：退回最近一个还存在的上级目录；提示只弹一次（同一个窗口里）。
// ----------------------------------------------------------------------------
void MainWindow::HandleTempRootEnumerationFailure(const std::wstring& missingPath)
{
    std::wstring fallback = NavigationHistory::ParentPath(missingPath);

    // 清理是整棵删的，上级目录也可能已经没了，继续往上找
    while (!fallback.empty())
    {
        const DWORD attributes = ::GetFileAttributesW(fallback.c_str());

        if (attributes != INVALID_FILE_ATTRIBUTES &&
            (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            break;
        }

        fallback = NavigationHistory::ParentPath(fallback);
    }

    if (fallback.empty())
    {
        fallback = L"C:\\";
    }

    Logger::Warn(L"临时解压目录已经不存在，返回上级目录：" + fallback +
                 L"（原路径：" + missingPath + L"）");

    if (!m_tempRootGoneNotified)
    {
        m_tempRootGoneNotified = true;

        ::MessageBoxW(m_hWnd,
                      L"这个临时解压目录已经被清理了，窗口已经返回上级目录。\r\n\r\n"
                      L"压缩包里的文件会先解到临时目录再打开；系统磁盘清理可能会把"
                      L"临时目录删掉，重新打开那个文件就会再解一次。",
                      L"临时目录已清理", MB_OK | MB_ICONINFORMATION);
    }

    NavigateToPath(fallback);
}

// ============================================================================
// 后台角标判定完成：列表已经在屏幕上，这里只补角标
// ============================================================================

void MainWindow::OnOverlayDone()
{
    std::shared_ptr<std::vector<std::pair<std::wstring, int>>> updates;
    std::wstring                                               path;

    {
        std::lock_guard<std::mutex> lock(m_resultMutex);
        updates = std::move(m_overlayUpdates);
        path    = m_overlayPath;
        m_overlayUpdates.reset();
        m_overlayPath.clear();
    }

    if (updates == nullptr)
    {
        return;
    }

    // 传给列表控件时它自己会核对「当前显示目录是不是这批结果对应的目录」，
    // 用户已切走就整批丢掉（角标晚到没关系，不能贴错）。
    m_fileListView.ApplyOverlayIndices(path, *updates);
}

// ----------------------------------------------------------------------------
// 后台网络盘容量池
//
// 掉线网络盘首次查容量会阻塞 11~21 秒且中途掐不断，不能放进枚举首屏同步段。
// 这里把网络盘项投递到两条复用工作线程：在线盘几毫秒补上容量，掉线盘在后台
// 超时留空；切目录只递增 m_driveBatch 作废旧任务，不等后台线程收尾。
// ----------------------------------------------------------------------------
void MainWindow::EnqueueDriveCapacity(const std::shared_ptr<shell::EnumerateResult>& result)
{
    if (result == nullptr)
    {
        return;
    }

    const unsigned long long batch = m_driveBatch.load();
    {
        std::lock_guard<std::mutex> lock(m_driveMutex);
        for (const auto& e : result->entries)
        {
            if (e.driveType == DRIVE_REMOTE)
            {
                DriveCapacityTask task;
                task.fullPath    = e.fullPath;
                task.entryPath    = result->path;
                task.driveLetter = e.driveLetter;
                task.driveType   = e.driveType;
                task.uncPath     = e.uncPath;
                task.batchId     = batch;
                m_driveQueue.push_back(std::move(task));
            }
        }

        if (!m_driveQueue.empty())
        {
            StartDriveCapacityWorkers();
            m_driveCv.notify_all();
        }
    }
}

void MainWindow::StartDriveCapacityWorkers()
{
    // 调用方已持 m_driveMutex。首次有网络盘任务时起两条复用工作线程，之后一直复用。
    if (!m_driveWorkers.empty())
    {
        return;
    }
    for (int i = 0; i < 2; ++i)
    {
        m_driveWorkers.emplace_back([this]() { DriveCapacityWorkerLoop(); });
    }
}

void MainWindow::DriveCapacityWorkerLoop()
{
    while (true)
    {
        DriveCapacityTask task;
        {
            std::unique_lock<std::mutex> lock(m_driveMutex);
            m_driveCv.wait(lock, [this]() { return m_driveStop.load() || !m_driveQueue.empty(); });
            if (m_driveStop.load())
            {
                return;
            }
            task = std::move(m_driveQueue.front());
            m_driveQueue.pop_front();
        }

        // 本批次已被新枚举作废：不再查询，结果也不回填。
        if (task.batchId != m_driveBatch.load())
        {
            continue;
        }

        uint64_t freeBytes  = 0;
        uint64_t totalBytes = 0;
        const bool ok = shell::QueryDriveCapacity(task.driveLetter, task.driveType,
                                                  task.uncPath, freeBytes, totalBytes);

        // 查询期间用户已切走目录：丢弃，不能贴到新目录上。
        if (!ok || task.batchId != m_driveBatch.load())
        {
            continue;
        }

        {
            // 回填槽和角标结果槽一样由 m_resultMutex 保护。
            std::lock_guard<std::mutex> lock(m_resultMutex);
            if (m_driveUpdates == nullptr)
            {
                m_driveUpdates = std::make_shared<std::vector<std::pair<std::wstring, std::pair<uint64_t, uint64_t>>>>();
            }
            m_driveUpdates->emplace_back(task.fullPath, std::make_pair(freeBytes, totalBytes));
            m_drivePath = task.entryPath;
        }

        if (m_hWnd != nullptr)
        {
            ::PostMessageW(m_hWnd, WM_APP_DRIVE_DONE, 0, 0);
        }
    }
}

void MainWindow::OnDriveDone()
{
    std::shared_ptr<std::vector<std::pair<std::wstring, std::pair<uint64_t, uint64_t>>>> updates;
    std::wstring path;

    {
        std::lock_guard<std::mutex> lock(m_resultMutex);
        updates = std::move(m_driveUpdates);
        path    = m_drivePath;
        m_driveUpdates.reset();
        m_drivePath.clear();
    }

    if (updates == nullptr || updates->empty())
    {
        return;
    }

    // 列表控件自己再核对一次「当前目录是不是这批结果对应的目录」，已切走就整批丢掉。
    m_fileListView.ApplyDriveInfo(path, *updates);
}

void MainWindow::ShutdownDriveCapacityPool()
{
    {
        std::lock_guard<std::mutex> lock(m_driveMutex);
        m_driveStop.store(true);
        m_driveCv.notify_all();
    }
    for (auto& t : m_driveWorkers)
    {
        if (t.joinable())
        {
            t.join();
        }
    }
    m_driveWorkers.clear();
}

// 把枚举失败的 HRESULT 翻成一句给用户看的人话；认不出的码带上原始 HRESULT 兜底。
// Win32 错误经 HRESULT_FROM_WIN32 封装，低位就是原来的系统错误码。
static std::wstring EnumerationFailureReason(HRESULT hr)
{
    const DWORD code = HRESULT_CODE(hr);
    switch (code)
    {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
        return L"文件夹不存在，或已被移动、删除。";
    case ERROR_ACCESS_DENIED:
        return L"没有访问该位置的权限。";
    case ERROR_BAD_NETPATH:
    case ERROR_NETNAME_DELETED:
        return L"网络路径找不到，共享可能已断开或脱机。";
    case ERROR_INVALID_NAME:
        return L"路径名不合法。";
    default:
        return L"无法打开该位置（" + Logger::FormatHresult(static_cast<long>(hr)) + L"）。";
    }
}

void MainWindow::OnEnumerationDone(unsigned long long batch)
{
    // 世代号对不上：这是上一批导航遗留的迟到结果，新目录已经切走，直接丢弃，
    // 不刷列表 / 标题 / 左栏，防止旧目录结果覆盖新视图。
    if (batch != m_enumBatch.load())
    {
        Logger::Info(L"枚举结果过期丢弃：批次=" + std::to_wstring(batch) +
                     L"，当前批次=" + std::to_wstring(m_enumBatch.load()));
        return;
    }

    std::shared_ptr<shell::EnumerateResult> result;
    double elapsedMs = 0.0;

    // 到了这一批的结果：结束「回收站读取中」状态。批次号上面已经校验过，
    // 迟到的旧批次不会走到这里，所以不会把新一次的读取标志误清掉。
    m_enumInFlight = false;

    {
        std::lock_guard<std::mutex> lock(m_resultMutex);
        if (m_resultReady && m_result != nullptr)
        {
            result    = m_result;
            elapsedMs = m_elapsedMs;
        }
    }

    // 结果槽没东西可贴（罕见）：先把「正在读取」退掉再走，别把提示卡在那儿。
    if (result == nullptr)
    {
        m_binHintShowing    = false;
        m_loadingHintShowing = false;
        ::KillTimer(m_hWnd, kLoadingHintTimerId);
        UpdateStatusBar();
        RefreshStatusStrip();
        return;
    }

    // ------------------------------------------------------------
    // 枚举失败（路径不存在 / 不是合法位置 / 无权限…）：
    // 先认账，不拿空结果去排序、刷列表、刷标题、刷左栏选中或起目录监视。
    // 主动跳转在枚举前就没动过旧窗口，这里原样保留：旧列表 / 地址栏 / 标题 /
    // 左栏 / 监视器都保持上一次成功的样子。来自地址栏回车的，保留编辑框并把
    // 字染红；状态栏给一句提示。坏路径不进历史栈。
    // ------------------------------------------------------------
    if (FAILED(static_cast<HRESULT>(result->hr)))
    {
        Logger::Error(L"枚举失败，路径=" + result->path);

        // 临时解压目录被清理：沿用原有口径，退回还在的上级目录并弹窗提示
        if (shell::IsUnderTempRoot(result->path))
        {
            HandleTempRootEnumerationFailure(result->path);
            m_pendingOldResult.reset();
            m_pendingPushHistory = false;
            m_navFromEdit         = false;
            return;
        }

        // 回填枚举前备份的旧结果：先切壳已经把列表 / 地址栏 / 标题换成了新目录的占位，
        // 失败时要把旧结果连同旧壳一起刷回去，不能停在空列表或「正在读取…」上。
        {
            std::lock_guard<std::mutex> lock(m_resultMutex);
            m_result      = m_pendingOldResult;
            m_resultReady = m_pendingOldReady;
            // 归属判定拿 m_result->path 和 m_enumPath 比对：回填旧结果时枚举路径也要
            // 一起退回旧目录，否则旧目录上的排序会被守卫误判成"结果不归属"而忽略。
            if (m_pendingOldResult != nullptr)
            {
                m_enumPath = m_pendingOldResult->path;
            }
        }

        if (m_pendingOldResult != nullptr)
        {
            // 列表套回旧结果；地址栏 / 标题 / 状态栏退回旧目录（历史栈失败未入新路径，
            // UpdateTitle 取到的就是旧目录）
            m_fileListView.SetResult(m_pendingOldResult);
            ApplyAddressBar(m_pendingOldResult->path);
            UpdateTitle();
            UpdateStatusBar();
            m_navigationPane.SelectFolderPath(m_pendingOldResult->path);
        }
        m_pendingOldResult.reset();

        // 来自地址栏回车：编辑框还开着，把文字染红；用户一改字就恢复黑色。
        // 点分段 / 按钮 / 向上等非编辑来源，本来就没开编辑框，只给状态栏提示。
        if (m_navFromEdit)
        {
            m_addressBar.SetEditError(true);
        }

        // 分级提示：主动进入（地址栏回车 / 双击目录 / 点分段 / 向上 / 消息跳转）失败，
        // 弹一次模态框说清打不开的路径和原因；后台刷新 / 切标签 / 后退前进等非主动来源
        // 只在状态栏留一句，不打断。旧壳已经刷回，弹窗浮在旧目录上。
        if (m_pendingPushHistory)
        {
            const std::wstring reason = EnumerationFailureReason(static_cast<HRESULT>(result->hr));
            const std::wstring body = L"无法打开该位置：\r\n" + result->path +
                                      L"\r\n\r\n" + reason;
            ::MessageBoxW(m_hWnd, body.c_str(), L"无法打开", MB_OK | MB_ICONWARNING);
        }
        else
        {
            ShowStatusHint(L"路径异常请检查！");
        }
        UpdateNavigationState();
        m_snapshotAligning = false;
        m_binHintShowing    = false;
        m_loadingHintShowing = false;
        ::KillTimer(m_hWnd, kLoadingHintTimerId);
        RefreshStatusStrip();

        m_pendingPushHistory = false;
        m_navFromEdit         = false;
        return;
    }

    // 主动跳转（地址栏回车 / 双击目录 / 点分段 / 向上 / 消息跳转）：
    // 枚举已经成功，这时才把路径压进历史栈；失败的路径不进栈，不污染后退 / 向上。
    if (m_pendingPushHistory)
    {
        m_history.NavigateTo(result->path);
    }
    m_pendingPushHistory = false;
    m_navFromEdit        = false;
    m_pendingOldResult.reset();

    // 记下"当前显示的是不是压缩包内部"：右键菜单、剪切、删除都按它决定能力
    // （zip 内部能剪能删，rar/7z 这类只读，菜单只给「打开 / 复制」）
    m_currentIsContainer    = result->isContainer;

    // 先按目标位置的显示默认表就位 排序 / 分组 / 视图（这里只改内存，控件在后面套）。
    // 必须排在 SortAndGroupEntries 之前：否则会先用旧目录的排序/分组把数据排完、分完组，
    // 之后才换内存变量却不重排，表现为切目录要按 F5 刷新才显示新位置的显示方式。
    const core::DisplayDefault* displayEntry = CurrentDisplayEntry();
    if (displayEntry != nullptr)
    {
        m_sortColumn    = displayEntry->sortColumn;
        m_sortAscending = displayEntry->sortAscending;
        m_groupBy       = static_cast<core::GroupBy>(displayEntry->groupBy);
        m_viewMode      = static_cast<FileListView::ViewMode>(displayEntry->viewMode);
    }
    else
    {
        m_viewMode = DefaultViewModeForCurrentPath();
    }

    // 按当前排序状态排一遍（默认名称升序）；分组生效时顺带聚合插标题
    // 2.4 卡顿排查：主线程各段计时，定位"窗口出来但内容卡住"堵在哪一段
    const auto tEnter = std::chrono::steady_clock::now();

    {
        // 平铺 / 小图标按格宽算一行几格，补占位；详细 / 列表一行一条。
        const bool grid = (m_viewMode == FileListView::ViewMode::Tiles ||
                           m_viewMode == FileListView::ViewMode::SmallIcon);
        SortAndGroupEntries(result->entries, grid ? m_fileListView.TilesPerRow() : 1);
    }
    const auto tSort = std::chrono::steady_clock::now();
    m_fileListView.SetSortState(m_sortColumn, m_sortAscending);

    // ------------------------------------------------------------
    // 「此电脑」加分组标题（设备和驱动器 / 网络位置）
    //
    // 列表控件在虚拟模式（LVS_OWNERDATA）下不支持原生分组，所以改成在数据里
    // 插「假标题行」，由列表控件把这种行画成标题（见 FileListView 的
    // CDDS_ITEMPREPAINT 分支）。
    //
    // 平铺视图下标题只占一格，必须在后面补「占位格」把这一行剩下的格子填掉，
    // 标题才能像系统那样独占一行、后面的卡片才不会跑到标题右边去。
    // 补几个格 = 控件这一行能并排几个（TilesPerRow，按真实间距算，不写死 300）。
    //
    // 顺便记下这次用的列数：窗口一改宽度列数就变，RefreshThisPcGrouping
    // 会拿这个值比较，变了就重排一次。
    // ------------------------------------------------------------
    int thisPcPerRow = 1;

    // 每次都重建（BuildThisPcGrouped 自己会先剔掉上次插的标题和占位格，幂等）。
    // 不再靠"第一项是不是标题"来判断：排序会把标题排到中间，判断会失效，
    // 于是标题被当真实项再分一次，列表视图下就出现两行同名标题。
    if (_wcsicmp(result->path.c_str(), shell::kThisPcPath) == 0)
    {
        // m_viewMode 上面已按本表恢复；双保险：默认视图也是平铺时按平铺算占位格。
        bool tilesView = (m_viewMode == FileListView::ViewMode::Tiles);
        if (DefaultViewModeForCurrentPath() == FileListView::ViewMode::Tiles)
        {
            tilesView = true;
        }

        thisPcPerRow = tilesView ? m_fileListView.TilesPerRow() : 1;

        BuildThisPcGrouped(result->entries, thisPcPerRow);
    }

    m_thisPcPerRow = thisPcPerRow;

    // 排序 / 分组 / 视图的内存值上面已按本表就位，这里把视图套到列表控件上。
    ApplyViewMode(m_viewMode, false);
    const auto tView = std::chrono::steady_clock::now();

    // ------------------------------------------------------------
    // 如果是"粘贴完成后的那次刷新"，把新出现的项选中（和资源管理器一致）
    // 必须在 MergeResult 之前抓旧路径表，之后就没得比了
    // ------------------------------------------------------------
    std::vector<std::wstring>        pathsBefore;
    std::unordered_set<std::wstring> pathSetBefore;
    bool                             selectNew = m_selectNewAfterEnum;
    m_selectNewAfterEnum = false;
    // 新建场景：重扫对齐、选中新项后，接着自动进入改名
    bool                             renameNew = m_renameNewAfterEnum;
    m_renameNewAfterEnum = false;

    if (selectNew)
    {
        pathsBefore = m_fileListView.AllPaths();
        pathSetBefore.reserve(pathsBefore.size());

        for (const auto& oldPath : pathsBefore)
        {
            std::wstring lowered = oldPath;
            ::_wcslwr_s(lowered.data(), lowered.size() + 1);
            pathSetBefore.insert(std::move(lowered));
        }
    }

    m_fileListView.MergeResult(result);   // 最小范围更新，只重绘变化的部分
    const auto tFill = std::chrono::steady_clock::now();

    // 列表已经在屏幕上：把网络盘项交给后台容量池补容量。在线盘几毫秒补上，
    // 掉线盘在后台超时留空，不在首屏同步等待。
    EnqueueDriveCapacity(result);

    // 切标签带过来的选中/滚动位置：等结果到了再恢复
    if (!m_pendingSelection.empty())
    {
        m_fileListView.SelectPaths(m_pendingSelection);
        m_pendingSelection.clear();
    }
    if (!m_pendingTopItem.empty())
    {
        m_fileListView.EnsureVisiblePath(m_pendingTopItem);
        m_pendingTopItem.clear();
    }

    if (selectNew && !pathsBefore.empty())
    {
        std::vector<std::wstring> addedPaths;

        for (const auto& entry : result->entries)
        {
            std::wstring lowered = entry.fullPath;
            ::_wcslwr_s(lowered.data(), lowered.size() + 1);

            if (pathSetBefore.find(lowered) == pathSetBefore.end())
            {
                addedPaths.push_back(entry.fullPath);
            }
        }

        if (!addedPaths.empty())
        {
            m_fileListView.SelectPaths(addedPaths);
        }
    }

    // 新建场景：重扫对齐、新项已按路径选中后，自动进入改名（建完就起名）。
    // 选中走的是 m_pendingSelection，不依赖上面的新旧路径差集，空目录也能选中新项。
    if (renameNew)
    {
        m_fileListView.BeginRenameSelected();
    }

    // ------------------------------------------------------------
    // 启动时命令行传进来的是「文件」：
    // 目录已经打开了，现在把这个文件选中并滚到可见。
    // 只做一次 —— 选完立刻清空，之后 F5 刷新、文件变化都不会再抢用户的选中。
    // ------------------------------------------------------------
    if (!m_startupSelectFile.empty())
    {
        const std::wstring selectPath = m_startupSelectFile;
        m_startupSelectFile.clear();

        m_fileListView.SelectPaths({ selectPath });
        m_fileListView.EnsureVisiblePath(selectPath);

        Logger::Info(L"启动时选中传入的文件：" + selectPath);
    }

    // 当前标签的路径/标题/历史/视图/选中同步回快照
    UpdateActiveTabFromCurrent();

    // 当前目录内容已刷新：清掉其他同目录标签的旧条目缓存（方案一）。
    // 覆盖 F5、复制/移动完成重扫、监视器发现外部程序改动这几条路径。
    InvalidateOtherTabCaches(result->path);

    // Shell 窗口集成：把当前目录报给 IShellWindows（Listary 等工具读这个）
    if (m_shellWindowHost)
    {
        m_shellWindowHost->UpdateFolder(result->path);
    }

    // 地址栏落地：主动跳转在枚举前没切地址栏，成功后按新路径切回分段显示；
    // 同时收起提交时还开着的编辑框（失败分支才保留编辑框染红）。
    ApplyAddressBar(result->path);
    m_addressBar.EndEditing();

    // 标题也只在内容真的变了才重设（道理同 UpdateTitle：避免任务栏闪）
    {
        // 项目数一律走 RealItemCount：分组标题行和占位格都不算（口径只有一处，免得对不上）
        std::wstring title = std::wstring(kWindowTitleBase) + L" - " + DisplayNameFor(result->path) +
                             L"（" + std::to_wstring(RealItemCount()) + L" 项）";

        if (title != m_lastTitle)
        {
            m_lastTitle = title;
            ::SetWindowTextW(m_hWnd, title.c_str());
        }
    }

    // 左栏选中状态跟着当前目录走：
    // 当前目录在左栏里就选中它；不在（进了硬盘里的子文件夹）就清空选中。
    // 清空是为了让"再点桌面"能生效——见 NavigationPane::SelectFolderPath 的说明
    m_navigationPane.SelectFolderPath(result->path);

    UpdateNavigationState();
    m_snapshotAligning = false;   // 兜底快照已被最新结果替换，状态栏恢复显示项数
    m_binHintShowing    = false;  // 读取结束：清掉拦截提示横条
    m_loadingHintShowing = false;
    ::KillTimer(m_hWnd, kLoadingHintTimerId);
    UpdateStatusBar();
    // 读取结束：刷掉回收站读取中提示横条（UpdateStatusBar 不重绘横条区域）。
    RefreshStatusStrip();

    Logger::Info(L"枚举完成：路径=" + result->path +
                 L"，HRESULT=" + Logger::FormatHresult(result->hr) +
                 L"，条目数=" + std::to_wstring(result->entries.size()) +
                 L"（文件夹 " + std::to_wstring(result->folderCount) +
                 L"，文件 " + std::to_wstring(result->fileCount) +
                 L"），耗时 " + std::to_wstring(static_cast<int>(elapsedMs)) + L" ms");

    // 2.4 卡顿排查：主线程各段耗时（排序 / 视图切换 / 列表填充 / 收尾）
    {
        const auto tNow = std::chrono::steady_clock::now();
        auto ms = [](const std::chrono::steady_clock::time_point& a,
                     const std::chrono::steady_clock::time_point& b)
        {
            return std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count());
        };
        Logger::Info(L"[主线程分段] 排序=" + ms(tEnter, tSort) + L"ms，视图=" + ms(tSort, tView) +
                     L"ms，填充=" + ms(tView, tFill) + L"ms，收尾=" + ms(tFill, tNow) +
                     L"ms，合计=" + ms(tEnter, tNow) + L"ms");
    }

    // 枚举成功：开始盯着这个目录，别的程序改动它时自动刷新
    // （已经在盯同一个目录的话内部会直接返回，不会反复拆建线程）
    // 第 4 个参数是日志路径：日志就写在本程序旁边，用户停在 exe 目录时
    // 每写一行日志都会让监视器以为"目录变了"，必须跳过，否则会自我刷新死循环。
    //
    // 压缩包内部（C:\a.zip\inner）是虚拟路径，ReadDirectoryChangesW 打不开，
    // 每进一次只会刷一条 warning；那里也不会被别的程序原地改，所以直接跳过。
    if (shell::IsFileSystemPath(result->path) && !shell::IsPathInsideContainer(result->path))
    {
        m_watcher.Start(result->path, m_hWnd, WM_APP_FOLDER_CHANGED, Logger::FilePath());
    }
    else
    {
        m_watcher.Stop();
    }

    size_t logCount = (result->entries.size() < kMaxLogItems) ? result->entries.size() : kMaxLogItems;
    for (size_t i = 0; i < logCount; ++i)
    {
        const auto& entry = result->entries[i];
        Logger::Info(std::wstring(entry.isFolder ? L"[目录] " : L"[文件] ") +
                     entry.name +
                     L"  大小=" + format::SizeText(entry.size, entry.isFolder) +
                     L"  修改=" + format::FileTimeText(entry.modified));
    }
    if (result->entries.size() > logCount)
    {
        Logger::Info(L"... 其余 " + std::to_wstring(result->entries.size() - logCount) + L" 条未记录");
    }
}

// ============================================================================
// 交互
// ============================================================================

void MainWindow::OnItemActivated(size_t index)
{
    std::shared_ptr<shell::EnumerateResult> result;
    {
        std::lock_guard<std::mutex> lock(m_resultMutex);
        result = m_result;
    }

    if (result == nullptr || index >= result->entries.size())
    {
        return;
    }

    const shell::ShellEntry& entry = result->entries[index];

    // 分组标题行（如「此电脑」的「设备和驱动器」）不是真文件，双击它什么都不做
    if (entry.isGroupHeader)
    {
        return;
    }

    // 平铺视图里的占位格同理，双击没有任何反应
    if (entry.isSpacer)
    {
        return;
    }

    // 回收站里的项：双击不打开文件、也不进入文件夹，而是弹系统原生属性窗
    // （和资源管理器回收站双击行为一致）。多选双击不响应——系统回收站也没有
    // 「多项目属性」这个入口。
    if (IsRecycleBinPath())
    {
        if (m_fileListView.GetSelectedPaths().size() <= 1)
        {
            ShowPropertiesByPidl(entry.pidl);
        }
        return;
    }

    // 判断要不要"进去"，看 canEnter 而不是 isFolder：
    // zip / rar / 7z / cab 这类压缩包显示上算文件（isFolder=false），
    // 但 Shell 能当容器打开，双击应该进去浏览，和资源管理器一致。
    if (entry.canEnter && !entry.fullPath.empty())
    {
        // 记一条"双击的是哪一项"：以后排查"双击没反应"时，日志里这条后面
        // 紧跟的「导航到 / 按 PIDL 打开成功 / 打开失败」就是它的结果，
        // 一眼能对上是哪个项出的问题。
        Logger::Info(L"双击：[" + entry.name + L"] " + entry.fullPath);

        // ------------------------------------------------------------
        // 压缩包（zip / rar / 7z…）：双击走「打开方式」账本
        //
        // 和普通文件一样：
        //   · 设过默认程序 → 按设的那个打开（本程序 = 进去浏览，别的程序 = 启动它）；
        //   · 没设过       → 弹打开方式窗口，默认选中「本程序」这一项，
        //                    用户直接点「打开」就进去浏览。
        // ------------------------------------------------------------
        if (entry.isContainerFile)
        {
            OpenContainerEntry(entry);
            return;
        }

        // Shell 命名空间里的虚拟项（「::{GUID}…」「shell:…」）不一定真能"进去"：
        // 控制面板里「恢复」「凭据管理器」「Windows Defender 防火墙」这些，
        // 属性上是文件夹，其实是 applet（双击应该弹设置界面），往里进只会得到一个空列表，
        // 用户看到的就是"双击打不开、只有个空文件夹"。
        // 所以先探一下它是"容器"还是"applet"：容器就导航进去（空的也进去，显示空列表），
        // applet 就交给系统按"打开"处理——和资源管理器双击的行为一致。
        const bool isShellNamespace = (entry.fullPath.compare(0, 2, L"::") == 0) ||
                                      (entry.fullPath.compare(0, 6, L"shell:") == 0);

        if (isShellNamespace && !shell::ShellItemIsContainer(entry.fullPath))
        {
            // 交给系统按"默认动词"打开：和资源管理器双击走同一套路径，
            // 控制面板 applet、设备和打印机里的打印机都能正确打开。
            //
            // 顺序很重要：
            //   1) 先按 PIDL 打开 —— 控制面板里「字体」「恢复」「设备管理器」这些项
            //      的解析名是 "::{26EE0668-…}\0\字体"（末尾是显示名，不是 GUID），
            //      Shell 拿这个字符串根本解析不回来（实测 NameSpace 返回 null），
            //      所以字符串那条路对它们必然失败，只有 PIDL 管用。
            //   2) 再按路径字符串打开 —— 兼容"路径本身可解析"的项。
            //   3) 最后退 ShellExecuteW。
            bool opened = shell::OpenShellItemByPidl(m_hWnd, entry.pidl);

            if (!opened)
            {
                opened = shell::OpenShellItem(m_hWnd, entry.fullPath);
            }

            if (!opened)
            {
                HINSTANCE openResult = ::ShellExecuteW(m_hWnd, L"open", entry.fullPath.c_str(),
                                                       nullptr, nullptr, SW_SHOWNORMAL);
                if (reinterpret_cast<INT_PTR>(openResult) <= 32)
                {
                    Logger::Error(L"打开虚拟项失败，路径=" + entry.fullPath);
                }
            }
            return;
        }

        // 记下"这个目录是从哪儿点进来的、叫什么名字"：
        // 地址栏会写这一项的名字（「文档」），向上按钮回我们进来之前的那个目录
        // （「主文件夹」），跟系统资源管理器一致。
        RecordNavigationOrigin(entry.fullPath, entry.name);

        NavigateToPath(entry.fullPath);
        return;
    }

    if (!entry.isFolder && !entry.fullPath.empty())
    {
        // 同上：日志里留下"双击了哪一项"，后面跟的就是它的打开结果
        Logger::Info(L"双击：[" + entry.name + L"] " + entry.fullPath);

        // ----------------------------------------------------------
        // 压缩包容器内部的文件：先解成只读临时文件，再打开那个文件
        //
        // 为什么不能直接打开：容器里的路径（C:\a.rar\inner.txt）磁盘上并不存在，
        // 交给 Shell 会失败（rar/7z/tar 实测打不开，zip 也不稳）。
        // 资源管理器也是这么干的——先解到 %TEMP%\ 下的临时目录，再打开解出来的那个文件。
        //
        // 判定不用 m_currentIsContainer：那个标记只覆盖"当前目录本身在容器里"的情况，
        // 这里按路径自己往上找容器根（包内任意层级都认）。
        // ----------------------------------------------------------
        if (shell::IsPathInsideContainer(entry.fullPath))
        {
            // 和拖拽共用同一套解压：状态栏显示"正在解压… 45%"，按 ESC 可取消。
            // 这里不显示鼠标右下角提示条（showMouseTip = false）。
            std::vector<std::wstring> realPaths;
            std::wstring              lastError;

            if (!ExtractContainerPaths({ entry.fullPath }, false, realPaths, lastError))
            {
                // 按 ESC 取消：不打开文件（已解完的项留在临时目录当缓存）
                Logger::Info(L"打开：解压途中按 ESC，取消打开：" + entry.fullPath);
                return;
            }

            if (realPaths.empty())
            {
                Logger::Error(L"提取容器内部文件失败：" + entry.fullPath +
                              L"，原因：" + (lastError.empty() ? L"未知" : lastError));

                const std::wstring reason = lastError.empty() ? L"解压没有成功" : lastError;

                // 多选打开时先攒着，由 ShowBatchOpenFailures 统一提示
                if (m_collectBatchOpenFailures)
                {
                    m_batchOpenFailures.push_back(OpenFailure{ entry.name, reason });
                    return;
                }

                std::wstring message = L"打开失败：\r\n" + entry.name + L" —— " + reason;
                ::MessageBoxW(m_hWnd, message.c_str(), L"打开文件", MB_OK | MB_ICONWARNING);
                return;
            }

            const std::wstring extractedPath = realPaths.front();

            Logger::Info(L"已提取到临时文件：" + extractedPath);

            // 解出来就是普通文件了，之后和普通文件走同一套：
            // 先查「打开方式」账本（比如 .pptx 会按账本用 WPS 打开），没有就交给系统。
            const std::wstring extractedExtension = shell::ExtensionKeyForPath(extractedPath);

            if (shell::IsExtensionHandled(extractedExtension))
            {
                if (TryOpenFileWithOurChoice(extractedPath, extractedExtension))
                {
                    return;
                }
            }

            HINSTANCE extractedOpenResult = ::ShellExecuteW(m_hWnd, L"open", extractedPath.c_str(),
                                                            nullptr, nullptr, SW_SHOWNORMAL);

            if (reinterpret_cast<INT_PTR>(extractedOpenResult) <= 32)
            {
                Logger::Error(L"打开提取出来的临时文件失败：" + extractedPath);
                ::MessageBoxW(m_hWnd,
                              L"打开失败：系统里没有能打开这个文件的程序。",
                              L"打开文件", MB_OK | MB_ICONWARNING);
            }
            return;
        }

        // ----------------------------------------------------------
        // 先走我们自己记的「打开方式」账本
        //
        // 这一步是"不被系统劫持"的核心：只要这个扩展名在我们账户本里设过默认程序，
        // 双击就永远用账本里那个——系统关联怎么改都影响不到。
        // 第一次用这个扩展名时会弹一次设置窗口，设好就固定。
        // ----------------------------------------------------------
        const bool isShellFileNamespace = (entry.fullPath.compare(0, 2, L"::") == 0) ||
                                          (entry.fullPath.compare(0, 6, L"shell:") == 0);

        if (!isShellFileNamespace)
        {
            const std::wstring extension = shell::ExtensionKeyForPath(entry.fullPath);

            // 特殊类型（exe/lnk/bat…）不接管，照旧直接执行
            if (shell::IsExtensionHandled(extension))
            {
                if (TryOpenFileWithOurChoice(entry.fullPath, extension))
                {
                    return;
                }
            }
        }

        // 普通文件也走系统默认动词：这样"设备和打印机"里的打印机、
        // 带特殊外壳扩展的文档等非常规项也能打开（ShellExecute 对它们会失败）。
        // 同样先试 PIDL（命名空间目录里的项才带 PIDL），再退路径字符串。
        bool opened = shell::OpenShellItemByPidl(m_hWnd, entry.pidl);

        if (!opened)
        {
            opened = shell::OpenShellItem(m_hWnd, entry.fullPath);
        }

        if (!opened)
        {
            HINSTANCE openResult = ::ShellExecuteW(m_hWnd, L"open", entry.fullPath.c_str(),
                                                   nullptr, nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<INT_PTR>(openResult) <= 32)
            {
                Logger::Error(L"打开文件失败，路径=" + entry.fullPath);
            }
        }
        return;
    }

    Logger::Warn(L"双击的项暂不支持打开：" + entry.name);
}

// ============================================================================
// 布局与状态刷新
// ============================================================================

void MainWindow::LayoutChildren()
{
    if (m_hWnd == nullptr || m_hStatusBar == nullptr)
    {
        return;
    }

    RECT clientRect = {};
    ::GetClientRect(m_hWnd, &clientRect);
    int clientWidth  = clientRect.right  - clientRect.left;
    int clientHeight = clientRect.bottom - clientRect.top;

    LayoutWindowButtons(clientRect);

     int margin     = Scale(8);
    int buttonWidth  = Scale(34);
    int buttonHeight = Scale(32);
    int gap        = Scale(4);
    int navHeight  = Scale(40);
    int addressHeight = Scale(30);
    const int tabBarHeight = TabBarHeight();

    // 状态栏自己会贴到底部，先让它调整，再取高度
    ::SendMessageW(m_hStatusBar, WM_SIZE, 0, 0);
    RECT statusRect = {};
    ::GetWindowRect(m_hStatusBar, &statusRect);
    int statusHeight = statusRect.bottom - statusRect.top;

    // ---- 作业状态横条（状态栏正上方，纵向堆叠）----
    // 条目由派生方法汇总；每条固定高度，总高从内容区让出。
    const auto stripItems = CollectStatusStripItems();
    const int stripHeight = Scale(22);
    const int stripTotalHeight = static_cast<int>(stripItems.size()) * stripHeight;

    // 状态栏顶边换算成客户区坐标，横条就贴在它上边
    POINT statusTop = { statusRect.left, statusRect.top };
    ::ScreenToClient(m_hWnd, &statusTop);

    m_statusStripRect.left   = 0;
    m_statusStripRect.right  = clientWidth;
    m_statusStripRect.bottom = statusTop.y;
    m_statusStripRect.top   = statusTop.y - stripTotalHeight;
    if (m_statusStripRect.top < 0)
    {
        m_statusStripRect.top = 0;
    }

    // ------------------------------------------------------------------
    // 子窗口批量布局
    //
    // 以前是一个控件一次 SetWindowPos：拖动窗口时每动一个控件都各自重绘一轮，
    // 父窗口再刷一次背景，一帧要刷十来遍，手感就很"重"。
    // 改成 Begin/Defer/End 一次性提交：中间不重绘，最后统一刷。
    // ------------------------------------------------------------------
    HDWP deferredLayout = ::BeginDeferWindowPos(12);

    // 把控件塞进批量布局；万一中途失败，就先把已排队的提交、再单独摆这一个，
    // 保证不会漏掉任何控件（宁慢勿错）。
    auto placeWindow = [&deferredLayout](HWND hwnd, int x, int y, int w, int h)
    {
        if (hwnd == nullptr)
        {
            return;
        }

        if (deferredLayout == nullptr)
        {
            ::SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
            return;
        }

        HDWP next = ::DeferWindowPos(deferredLayout, hwnd, nullptr,
                                     x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);

        if (next == nullptr)
        {
            ::EndDeferWindowPos(deferredLayout);
            deferredLayout = nullptr;
            ::SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
            return;
        }

        deferredLayout = next;
    };

    // ---- 状态栏右端的「列表 / 缩略图」两个按钮 ----
    // 叠在状态栏最右边，给右下角的缩放抓手（SBARS_SIZEGRIP，约 16px 见方）留出位置；
    // 顺序从左到右：列表图标（回到最小档）在左、缩略图图标（逐步放大）在右。
    // 两个按钮之间留 2px 缝，悬停时各自是独立的圆角浅灰块，看着像一对软按钮而不是一整块。
    const int zoomGripMargin = Scale(18);                       // 缩放手柄占的宽度 + 一点空隙
    const int zoomButtonHeight = statusHeight - Scale(2);       // 按钮高
    const int zoomButtonWidth  = Scale(26);                     // 按钮宽
    const int zoomButtonGap    = Scale(2);                      // 两按钮之间的缝
    int zoomButtonY = statusTop.y + (statusHeight - zoomButtonHeight) / 2;
    if (zoomButtonY < statusTop.y)
    {
        zoomButtonY = statusTop.y;
    }
    const int zoomOutX = clientWidth - zoomGripMargin - zoomButtonWidth * 2 - zoomButtonGap;
    const int zoomInX  = zoomOutX + zoomButtonWidth + zoomButtonGap;
    placeWindow(m_zoomOutButton.Handle(), zoomOutX, zoomButtonY, zoomButtonWidth, zoomButtonHeight);
    placeWindow(m_zoomInButton.Handle(),  zoomInX,  zoomButtonY, zoomButtonWidth, zoomButtonHeight);

    // ---- 导航按钮 ----
    int buttonY = tabBarHeight + (navHeight - buttonHeight) / 2;
    int cursorX = margin;

    placeWindow(m_homeButton.Handle(), cursorX, buttonY, buttonWidth, buttonHeight);
    cursorX += buttonWidth + gap;

    placeWindow(m_backButton.Handle(), cursorX, buttonY, buttonWidth, buttonHeight);
    cursorX += buttonWidth + gap;

    placeWindow(m_forwardButton.Handle(), cursorX, buttonY, buttonWidth, buttonHeight);
    cursorX += buttonWidth + gap;

    placeWindow(m_upButton.Handle(), cursorX, buttonY, buttonWidth, buttonHeight);
    cursorX += buttonWidth + gap;

    placeWindow(m_refreshButton.Handle(), cursorX, buttonY, buttonWidth, buttonHeight);
    cursorX += buttonWidth + Scale(8);   // 按钮组和地址栏之间留宽一点

    // ---- 计算机图标（地址栏左端，和路径共用白色底）----
    int addressY = tabBarHeight + (navHeight - addressHeight) / 2;
    int computerWidth = Scale(28);
    placeWindow(m_thisPcButton.Handle(), cursorX, addressY, computerWidth, addressHeight);
    cursorX += computerWidth;

    // ---- 地址栏 ----
    // 地址栏右端依次留出：新建文件夹、新建文件、齿轮三个按钮的位置，
    // 三个按钮底色是工具条的 248 灰；
    // 地址栏和「新建文件夹」之间再留 8px 空白（露出工具条底色 248 灰）
    int settingsWidth  = Scale(28);
    int newFolderWidth = Scale(28);
    int newFileWidth   = Scale(28);
    int rightButtonGap = Scale(8);
    int rightButtonsWidth = newFolderWidth + newFileWidth + settingsWidth;
    int addressWidth = clientWidth - cursorX - margin - rightButtonsWidth - rightButtonGap;
    if (addressWidth < Scale(150))
    {
        addressWidth = Scale(150);
    }
    placeWindow(m_addressBar.Handle(), cursorX, addressY, addressWidth, addressHeight);

    // 齿轮左边从左到右：8px 空白 → 新建文件夹 → 新建文件 → 齿轮
    int rightX = cursorX + addressWidth + rightButtonGap;
    placeWindow(m_newFolderButton.Handle(), rightX, addressY, newFolderWidth, addressHeight);
    rightX += newFolderWidth;
    placeWindow(m_newFileButton.Handle(), rightX, addressY, newFileWidth, addressHeight);
    rightX += newFileWidth;
    placeWindow(m_settingsButton.Handle(), rightX, addressY, settingsWidth, addressHeight);

    // ---- 地址栏下面那条横线 ----
    // 整条窗口宽，把上方"路径 + 按钮"的工具条和下面的内容区隔开
    int bodyHeight = clientHeight - tabBarHeight - navHeight - statusHeight;
    if (bodyHeight < 0)
    {
        bodyHeight = 0;
    }

    m_addressDividerRect.left   = 0;
    m_addressDividerRect.top    = tabBarHeight + navHeight;
    m_addressDividerRect.right  = clientWidth;
    m_addressDividerRect.bottom = tabBarHeight + navHeight + 1;

    // ---- 左侧导航栏 + 文件列表 ----
    // 内容区从横线下面 1 像素开始；底部横条占掉的高度要让出来
    int contentY      = tabBarHeight + navHeight + 1;
    int contentHeight = bodyHeight - 1 - stripTotalHeight;
    if (contentHeight < 0)
    {
        contentHeight = 0;
    }

    int paneWidth = CurrentPaneWidth();

    // 分隔线两侧各让出这么多像素，交给主窗口当"抓取热区"。
    //
    // 为什么必须让出来：左栏和文件列表是两个独立子窗口，鼠标落在它们身上时
    // WM_LBUTTONDOWN / WM_SETCURSOR 只会发给子窗口，主窗口收不到。
    // 以前竖线只有 1 像素归主窗口，实际上要精确点到那 1 个像素才能拖，
    // 表现就是"有时候能拖、有时候拖不动"。现在两个子窗口各后退 2 像素，
    // 中间 5 像素都归主窗口；因为左栏、列表、父窗口背景都是白底，
    // 视觉上完全看不出差别，只是竖线两侧多了一点空白。
    // 注意：这个数值必须和 IsOnPaneDivider() 里的容差一致，否则会出现
    // "光标变成左右箭头了但按下去拖不动"。
    const int splitterHit = Scale(2);

    // 窗口太窄时收起左栏，保证列表还有足够宽度可看
    bool showPane = (m_navigationPane.Handle() != nullptr)
                    && (clientWidth - paneWidth) >= Scale(360);

    m_paneVisible = showPane;

    if (showPane)
    {
        ::ShowWindow(m_navigationPane.Handle(), SW_SHOW);

        // 左栏铺满整条（0 ~ 竖线）：选中那一行的高亮要占满整条，
        // 图标和文字的 10 像素留白在 NavigationPane 内部处理。
        //
        // 左边留 2px 空白（和右侧观感对称），右边只让出分隔线热区 2px。
        // 只动这两个布局数字，没有额外计算和绘制，不影响性能。
        const int navLeftGap = Scale(2);
        placeWindow(m_navigationPane.Handle(), navLeftGap, contentY,
                    paneWidth - navLeftGap - splitterHit, contentHeight);

        // 左栏右边那条竖线，宽 1 像素（线仍画在原来的位置，不跟着让）
        m_paneDividerRect.left   = paneWidth;
        m_paneDividerRect.top    = contentY;
        m_paneDividerRect.right  = paneWidth + 1;
        m_paneDividerRect.bottom = contentY + contentHeight;
    }
    else
    {
        if (m_navigationPane.Handle() != nullptr)
        {
            ::ShowWindow(m_navigationPane.Handle(), SW_HIDE);
        }

        ::SetRectEmpty(&m_paneDividerRect);
    }

    // 上面所有子窗口的位置一次性提交（中间过程不重绘，只统一刷一次）
    if (deferredLayout != nullptr)
    {
        ::EndDeferWindowPos(deferredLayout);
        deferredLayout = nullptr;
    }

    // 状态栏控件在 WM_SIZE 时会把自己提到兄弟窗口最上层（comctl32 内部行为），
    // 会把叠在它右端的 ＋/－ 按钮压到下面、肉眼完全看不到。
    // 所以每次布局提交完，再把这两个按钮显式提到最上层（只改 z 序，不移动不改大小）。
    if (m_zoomInButton.Handle() != nullptr)
    {
        ::SetWindowPos(m_zoomInButton.Handle(), HWND_TOP, 0, 0, 0, 0,
                        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (m_zoomOutButton.Handle() != nullptr)
    {
        ::SetWindowPos(m_zoomOutButton.Handle(), HWND_TOP, 0, 0, 0, 0,
                        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

    // 文件列表放在批量提交之后单独摆：
    // 它内部要按"自己的最终宽度"重排列宽（LayoutColumns），
    // 所以必须等它的尺寸真正生效之后再算，否则算出来的是旧宽度。
    // 左边同样让出 splitterHit 像素给分隔线热区。
    if (showPane)
    {
        m_fileListView.Resize(paneWidth + splitterHit + 1, contentY,
                              clientWidth - paneWidth - splitterHit - 1, contentHeight);
    }
    else
    {
        m_fileListView.Resize(0, contentY, clientWidth, contentHeight);
    }

    // ------------------------------------------------------------------
    // 只作废两条分隔线（新旧位置取并集），不再整块客户区作废。
    //
    // 为什么要并集：窗口变窄/变矮以后线会跟着变短，旧线多出来的那一段
    // 也在客户区里，光作废新矩形会擦不掉它，所以把上一次画的矩形也算进来。
    // 背景不用整块重刷：子控件区域被 WS_CLIPCHILDREN 挡住了，
    // 真正需要重画的只有这两条 1 像素的线所在的细长区域。
    // ------------------------------------------------------------------
    RECT dirtyAddress = {};
    if (::UnionRect(&dirtyAddress, &m_addressDividerRect, &m_prevAddressDividerRect))
    {
        ::InvalidateRect(m_hWnd, &dirtyAddress, FALSE);
    }

    RECT dirtyPane = {};
    if (::UnionRect(&dirtyPane, &m_paneDividerRect, &m_prevPaneDividerRect))
    {
        ::InvalidateRect(m_hWnd, &dirtyPane, FALSE);
    }

    m_prevAddressDividerRect = m_addressDividerRect;
    m_prevPaneDividerRect    = m_paneDividerRect;
}

// 鼠标是不是压在那条竖线上
// 线本身只有 1 像素宽，太细不好抓，所以左右各放宽 3 像素当热区
bool MainWindow::IsOnPaneDivider(int clientX) const
{
    if (!m_paneVisible)
    {
        return false;
    }

    int splitX = CurrentPaneWidth();

    // 热区范围必须和 LayoutChildren() 里的实际让位一致，
    // 否则会出现"光标变成左右箭头了但按下去拖不动"：
    //   左侧：导航栏在 splitX - 2 处收边；
    //   右侧：列表在 splitX + 3 处开始。
    int toleranceLeft  = Scale(2);
    int toleranceRight = Scale(2);

    return clientX >= splitX - toleranceLeft && clientX <= splitX + toleranceRight;
}

// 拖动分隔线：把左栏宽度改成鼠标所在的位置
//
// 宽度限制的考虑：
//   最窄 150 —— 再窄的话「本地磁盘 (C:)」这种长名字会被截得只剩「本地…」
//   最宽 400 —— 再宽就没必要了，列表那边该留的地方得留
//   右边至少留 360 给列表，窗口本身很小的时候上限自动往下收
void MainWindow::UpdatePaneWidth(int clientX)
{
    int minWidth = Scale(150);
    int maxWidth = Scale(400);

    RECT clientRect = {};
    ::GetClientRect(m_hWnd, &clientRect);
    int clientWidth = clientRect.right - clientRect.left;

    int roomForList = clientWidth - Scale(360);
    if (maxWidth > roomForList)
    {
        maxWidth = roomForList;
    }

    if (maxWidth < minWidth)
    {
        maxWidth = minWidth;
    }

    int width = clientX;

    if (width < minWidth)
    {
        width = minWidth;
    }
    if (width > maxWidth)
    {
        width = maxWidth;
    }

    if (width != CurrentPaneWidth())
    {
        m_navWidth = width;
        LayoutChildren();
    }
}

void MainWindow::UpdateNavigationState()
{
    if (m_backButton.Handle() == nullptr)
    {
        return;
    }

    ::EnableWindow(m_backButton.Handle(),    m_history.CanGoBack()    ? TRUE : FALSE);
    ::EnableWindow(m_forwardButton.Handle(), m_history.CanGoForward() ? TRUE : FALSE);

    std::wstring current = m_history.Current();

    // 「向上」能不能点也用同一套 Shell 逻辑判断：
    // 这样到了顶层「桌面」时按钮会变灰（和资源管理器一致），
    // 而不是像以前那样在 "C:\" 上永远亮着却点不动
    std::wstring parent = current.empty() ? std::wstring() : shell::GetParentPath(current);
    ::EnableWindow(m_upButton.Handle(), parent.empty() ? FALSE : TRUE);

    // 工具栏「新建文件夹 / 新建文件」：只有当前目录真的能写才亮。
    // 虚拟目录（此电脑 ::、控制面板、主文件夹容器）、回收站、压缩包内部都不给新建，
    // 和右键菜单里「新建文件夹 / 新建」置灰、隐藏的口径保持一致。
    const bool canCreateHere = !current.empty() &&
                               current.compare(0, 2, L"::") != 0 &&
                               current.compare(0, 6, L"shell:") != 0 &&
                               !IsRecycleBinPath() && !m_currentIsContainer;
    ::EnableWindow(m_newFolderButton.Handle(), canCreateHere ? TRUE : FALSE);
    ::EnableWindow(m_newFileButton.Handle(), canCreateHere ? TRUE : FALSE);

    // 状态栏右端 ＋/－ 档位按钮：跟着当前视图档位刷新置灰状态
    // （切目录/切标签后视图档位可能已变，这里兜底同步一次）
    UpdateViewStepButtonsState();
}

// ----------------------------------------------------------------------------
// 字节数 → 人能看的大小文字（状态栏选中总大小）
//
// 用 core::format::CapacityText：和「此电脑」容量卡、列表大小列同一套口径
// （1024 进位 + 3 位有效数字）。以前这里另写了一份 "%.1f" 的实现，
// 于是同一次选中的大小在状态栏和列表里可能显示成 "1.2 GB" / "1.23 GB"。
// ----------------------------------------------------------------------------
static std::wstring SelectedSizeText(unsigned long long bytes)
{
    return format::CapacityText(static_cast<uint64_t>(bytes));
}

// 横条条目数变化后：先记旧区域，重排内容区与横条区域，再把新旧区域并集作废重绘，
// 避免旧横条残留、新横条不出现。
void MainWindow::RefreshStatusStrip()
{
    if (m_hWnd == nullptr)
    {
        return;
    }

    RECT oldStrip = m_statusStripRect;
    LayoutChildren();

    RECT dirty = oldStrip;
    ::UnionRect(&dirty, &dirty, &m_statusStripRect);
    ::InvalidateRect(m_hWnd, &dirty, FALSE);
}

void MainWindow::UpdateStatusBar()
{
    if (m_hStatusBar == nullptr)
    {
        return;
    }

    // 正在解压压缩包内部的项（双击 / 拖拽）：状态栏让位给"正在解压…"，
    // 文字由 shell::RunExtraction 经回调直接写，这里只负责别把它覆盖掉。
    if (m_extractInProgress.load())
    {
        // 解压结束后要能立刻把"N 个项目"写回去，所以这里把缓存清掉
        m_lastStatusText.clear();
        return;
    }

    // 正在粘贴虚拟文件（远程桌面那类）：状态栏让位给进度（第 i/N 项 + 百分比）。
    // 文案和绘制由 PasteProgressBar 负责，这里只负责别把它覆盖掉。
    if (m_pasteInProgress.load())
    {
        // 进度结束后要能立刻把"N 个项目"写回去，所以这里把缓存清掉
        m_lastStatusText.clear();

        m_pasteBar.RefreshText();
        return;
    }

    // 作业反馈走状态栏上方的横条（CollectStatusStripItems 派生），不再占用状态栏文案；
    // 这里照常走“正在读取 / N 个项目”的常规显示流程。

    std::wstring text;

    {
        std::lock_guard<std::mutex> lock(m_resultMutex);

        // 回收站正在重新读取：打开回收站、按 F5、外部改动触发的自动重扫、
        // 切回标签时的兜底对齐，这几种情况下状态栏一律显示「正在读取…」，
        // 让用户看得出数据在更新。普通路径不受影响，同目录刷新仍显示项数。
        const bool binReading =
            m_enumPathIsRecycleBin && (m_enumInFlight || m_snapshotAligning);

        if (!binReading && m_resultReady && m_result != nullptr)
        {
            // 分组标题行、占位格都不是真项目，计数时要去掉
            // （否则「此电脑」会显示成 11 项）
            size_t realCount = 0;
            for (const auto& entry : m_result->entries)
            {
                if (!entry.isGroupHeader && !entry.isSpacer)
                {
                    ++realCount;
                }
            }

            text = std::to_wstring(realCount) + L" 个项目";

            // 选中信息：列表数据已就绪，直接从控件里汇总（只遍历内存里的条目，
            // 不查磁盘）。规则：
            //   选中 1 项   → "选中1个项目"（是文件还要带大小，文件夹没有大小）
            //   选中多项    → "已选择N个项目"；全是文件才带总大小，混了文件夹就不带
            size_t             selectedCount = 0;
            bool               hasFolder     = false;
            unsigned long long selectedSize  = 0;

            m_fileListView.SelectedSummary(selectedCount, hasFolder, selectedSize);

            if (selectedCount == 1)
            {
                text += L"　选中1个项目";

                if (!hasFolder)
                {
                    text += L"　" + SelectedSizeText(selectedSize);
                }
            }
            else if (selectedCount > 1)
            {
                text += L"　已选择" + std::to_wstring(selectedCount) + L"个项目";

                if (!hasFolder)
                {
                    text += L"　" + SelectedSizeText(selectedSize);
                }
            }
        }
        else
        {
            text = L"正在读取…";
        }
    }

    // 文字没变就不重设：反复写同一句话也会让状态栏重绘一次，看着像闪
    if (text == m_lastStatusText)
    {
        return;
    }

    m_lastStatusText = text;
    ::SendMessageW(m_hStatusBar, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(text.c_str()));
}
