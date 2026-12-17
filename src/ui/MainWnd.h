// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/ui/MainWnd.h
//
// 主窗口（阶段 3 版本）。
//
// 界面结构（对齐资源管理器）：
//
//   ┌────────────────────────────────────────────────────┐
//   │ [←] [→] [↑]  [ 地址栏：当前路径              ]      │  导航栏
//   ├────────────────────────────────────────────────────┤
//   │                                                    │
//   │  文件列表（图标 + 名称 / 修改日期 / 类型 / 大小）    │
//   │                                                    │
//   ├────────────────────────────────────────────────────┤
//   │ 14 个项目                                          │  状态栏
//   └────────────────────────────────────────────────────┘
//
 // ============================================================================

#pragma once

#include <windows.h>
#include <commctrl.h>

#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <atomic>
#include <functional>
#include <map>
#include <condition_variable>
#include <deque>
#include <chrono>

#include "core/AsyncTask.h"
#include "core/FolderWatcher.h"
#include "core/NavigationHistory.h"
#include "core/UndoStack.h"
#include "shell/ShellFolder.h"

namespace ui { class ShellWindowHost; }
#include "shell/ShellIcon.h"
#include "shell/ShellOpenWith.h"
#include "shell/MenuApps.h"
#include "ui/AddressBar.h"
#include "ui/FileListView.h"
#include "ui/MenuLayout.h"
#include "ui/MenuSpec.h"
#include "ui/FlatButton.h"
#include "ui/NavigationPane.h"
#include "ui/OpenWithDialog.h"
#include "ui/SettingsDialog.h"
#include "ui/MenuIcons.h"
#include "ui/PasteProgressBar.h"
#include "shell/ShellNew.h"
#include "shell/ShellOperations.h"   // shellops::OpResult：作业带回的整批中止状态与逐项结果

// 子控件 ID
static const int kControlIdBack    = 1001;
static const int kControlIdForward = 1002;
static const int kControlIdUp      = 1003;
static const int kControlIdAddress = 1004;
static const int kControlIdHome    = 1010;   // 主页（去「主文件夹」）
static const int kControlIdRefresh = 1011;   // 刷新
static const int kControlIdThisPc  = 1012;   // 计算机图标（去「此电脑」）
static const int kControlIdSettings = 1013;  // 设置（地址栏右端的齿轮）
static const int kControlIdNewFolder = 1014; // 新建文件夹（齿轮左边）
static const int kControlIdNewFile   = 1015; // 新建文件（齿轮左边，点了弹新建菜单）
    static const int kControlIdZoomIn    = 1016; // 状态栏右端右侧：缩略图图标，逐步放大一档
    static const int kControlIdZoomOut   = 1017; // 状态栏右端左侧：列表图标，一下回到最小档

// 快捷键命令 ID（和控件 ID 分开编号，避免撞号）
static const int kCommandCopy      = 3101;   // Ctrl+C
static const int kCommandCut       = 3102;   // Ctrl+X
static const int kCommandPaste     = 3103;   // Ctrl+V
static const int kCommandDelete    = 3104;   // Delete
static const int kCommandRefresh   = 3105;   // F5
static const int kCommandNewFolder = 3106;   // Ctrl+Shift+N
static const int kCommandSelectAll = 3107;   // Ctrl+A
static const int kCommandGoUp      = 3108;   // Backspace

// 右键菜单里的命令
static const int kCommandOpen       = 3201;  // 打开
static const int kCommandProperties = 3202;  // 属性
static const int kCommandOpenInNewWindow = 3203;  // 在新窗口中打开
static const int kCommandUndo       = 3204;  // 撤销（Ctrl+Z）
static const int kCommandRedo       = 3205;  // 恢复/重做（Ctrl+Y）
static const int kCommandCopyPath   = 3206;  // 复制文件路径（Ctrl+Shift+C）
// 下面这两个只给快捷键用：Ctrl+Z / Ctrl+Y 发的是它们，不等于右键菜单里的
// 「撤销」「恢复」。拆开的原因是批量重命名只能从菜单撤销，不能走键盘（用户拍板）。
static const int kCommandUndoKeyboard = 3207;  // Ctrl+Z 专用（批量重命名不响应）
static const int kCommandRedoKeyboard = 3208;  // Ctrl+Y 专用（批量重命名不响应）

// 「打开方式」子菜单里的命令
//   3400 ~ 3499 分给"账本里第 N 个程序"（3400 + 下标），所以下标最多到 99
static const int kCommandOpenWithManage = 3210;   // 添加或管理程序…
static const int kCommandOpenWithBase   = 3400;   // 用列表里第 N 个程序打开
static const int kCommandOpenWithSelf   = 3212;   // 用本程序打开（压缩包专用入口）

// 右键菜单「新建」子菜单里的命令
//   3500 ~ 3599 分给"新建项快照里第 N 项"
static const int kCommandNewBase        = 3500;

// 右键菜单「查看」子菜单（和资源管理器一样，几种视图里挑一个）
static const int kCommandViewLarge   = 3301;  // 大图标
static const int kCommandViewSmall   = 3302;  // 小图标
static const int kCommandViewList    = 3303;  // 列表
static const int kCommandViewDetails = 3304;  // 详细信息
static const int kCommandViewTiles   = 3305;  // 平铺（此电脑那种带容量进度条的）

// 右键「排序 >」子菜单：四个依据列 + 升/降序
static const int kCommandSortName    = 3311;  // 按名称
static const int kCommandSortDate    = 3312;  // 按修改日期
static const int kCommandSortType    = 3313;  // 按类型
static const int kCommandSortSize    = 3314;  // 按大小
static const int kCommandSortAsc     = 3315;  // 升序
static const int kCommandSortDesc    = 3316;  // 降序

// 右键「分组依据 >」子菜单：无 / 类型 / 修改日期 / 名称首字母 / 大小
static const int kCommandGroupNone       = 3321;  // 不分组
static const int kCommandGroupType       = 3322;  // 按类型
static const int kCommandGroupDate       = 3323;  // 按修改日期
static const int kCommandGroupNameInitial= 3324;  // 按名称首字母
static const int kCommandGroupSize       = 3325;  // 按大小

// 回收站专用：还原选中项 / 清空回收站 / 还原所有项目
static const int kCommandRestore   = 3326;  // 还原（搬回原位置，不进撤销栈）
static const int kCommandEmptyBin  = 3327;  // 清空回收站
static const int kCommandRestoreAll = 3328; // 还原所有项目（把回收站全部条目搬回原位置）

// 重命名快捷键
static const int kCommandRename     = 3109;  // F2

// 批量重命名（选中多个时右键里那一条）
static const int kCommandBatchRename = 3211;

// ---- 2026-11-18 新增：对齐 Windows 11 资源管理器的快捷键 ----
//
// 这些都是"键盘专用"命令：菜单里没有对应项，或者菜单项另有一个 id
// （比如菜单里的「删除」走 kCommandDelete，键盘 Shift+Delete 走永久删除）。
static const int kCommandNewWindow       = 3213;  // Ctrl+N：新窗口（选中文件夹开它，否则当前目录）
static const int kCommandHomeWindow      = 3214;  // Ctrl+T：开一个「主文件夹」窗口
static const int kCommandCloseWindow     = 3215;  // Ctrl+W：关闭当前窗口
static const int kCommandGoBackKey       = 3216;  // Alt+←：后退（工具栏后退按钮是控件 ID，不同）
static const int kCommandGoForwardKey    = 3217;  // Alt+→：前进
static const int kCommandFocusAddressBar = 3218;  // Alt+D / Ctrl+L：焦点跳到地址栏
static const int kCommandDeletePermanent = 3219;  // Shift+Delete / Shift+右键删除：永久删除（带确认）
static const int kCommandAutoFitColumns  = 3220;  // Ctrl+加号：列宽自适应内容

// 右键「在终端中打开」（文件夹、文件夹空白处、盘符根都给）
static const int kCommandOpenTerminal   = 3221;
static const int kCommandNewTab         = 3222;  // Ctrl+T：新标签（桌面 / Home）
static const int kCommandNextTab        = 3223;  // Ctrl+Tab
static const int kCommandPrevTab        = 3224;  // Ctrl+Shift+Tab

// 自定义快捷动作：命令号段（3700~3799，最多 100 个）
static const int kCommandCustomActionBase = 3700;
static const int kCommandCustomActionMax  = 100;

// 第三方动态组采集出来的项：命令号段（3800~3999，最多 200 个）
static const int kRuntimeMenuBase = 3800;
static const int kRuntimeMenuMax  = 200;

class MainWindow
{
public:
    MainWindow();
    ~MainWindow();

    MainWindow(const MainWindow&) = delete;
    MainWindow& operator=(const MainWindow&) = delete;

    // initialPath      —— 启动时直接打开的目录（空 = 按上次停的目录启动）
    // initialSelectFile —— 当命令行传进来的是"文件"时，这里是那个文件本身：
    //                      目录会打开它所在的文件夹，首次枚举完成后把这一项选中
    bool Create(HINSTANCE hInstance,
                const std::wstring& initialPath = std::wstring(),
                const std::wstring& initialSelectFile = std::wstring(),
                bool restoreTabs = false);
    void Show(int nCmdShow);

    // 后台宿主用：关窗口时隐藏而不是销毁（进程继续跑，托盘还在）。
    void SetHideOnClose(bool hide) { m_hideOnClose = hide; }

    // 后台宿主用：把窗口导航到指定路径（虚拟路径/文件系统路径都行）。
    void OpenPath(const std::wstring& path) { NavigateToPath(path); }

    // 后台宿主用：窗口当前所在路径（判断"已经是这个目录"就不用再导航）
    const std::wstring& CurrentPath() const { return m_history.Current(); }
    int  RunMessageLoop();

    HWND Handle() const { return m_hWnd; }

private:
    static LRESULT CALLBACK WindowProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    // 菜单 / 快捷键命令分发（WM_COMMAND 的处理体）。true = 已处理
    bool HandleCommandMessage(WPARAM wParam);

    // 窗口创建（WM_CREATE 的处理体）
    void OnCreate();

    // 启动空闲预热：把常用扩展名的图标先问一遍（只跑一次，见实现里的说明）
    void WarmUpExtensionIcons();

    // 创建工具栏按钮、地址栏、状态栏、字体
    void CreateChildControls();

    // 用户主动导航（会记入历史）
    void NavigateToPath(const std::wstring& path);

    // ----------------------------------------------------------------
    // 导航来源（决定"地址栏上写什么名字"和"向上按钮去哪儿"）
    //
    // 从「主文件夹」双击「文档」进去以后：
    //   地址栏显示「文档」，而不是 C:\Users\user\Documents；
    //   向上按钮回「主文件夹」，而不是它的真实父目录 C:\Users\user。
    // 这就是系统资源管理器的表现——它记住的是"从哪儿点进来的"。
    // 所以我们给每个"从列表里双击进去的目录"记一条来源。
    // ----------------------------------------------------------------
    struct NavigationOrigin
    {
        std::wstring displayName;   // 地址栏/标题上显示的名字（如「文档」）
        std::wstring parentPath;    // 向上按钮要去的地方（如「主文件夹」）
    };

    // 一个标签的完整状态。窗口只有一个 FileListView，切标签时把这份状态
    // 套回去（路径/历史/视图/排序/选中/滚动/来源名各自独立）。
    struct TabState
    {
        std::wstring path;
        std::wstring title;
        NavigationHistory history;
        FileListView::ViewMode viewMode = FileListView::ViewMode::Details;
        bool viewModeManual = false;
        std::vector<std::wstring> selectedPaths;
        std::wstring topItemPath;
        int sortColumn = 0;
        bool sortAscending = true;
        std::map<std::wstring, NavigationOrigin> origins;

        // 目录结果缓存：只保留当前 + 最近 2 个标签，切回来不用重新枚举
        std::shared_ptr<shell::EnumerateResult> cachedResult;

        // 缓存生成时该目录的最后写入时间（UTC）；全 0 表示没记录（虚拟目录/取不到），
        // 切标签做新鲜度校验时遇到全 0 就跳过比对，保守保留旧缓存
        FILETIME dirLastWrite = {};
        unsigned long long lastUsed = 0;
    };

    // parentPath 留空表示"上一级就是进来之前待着的那个目录"（列表双击走这条）；
    // 传了具体路径就用它（左栏"常用位置"那几项固定回「主文件夹」）。
    void RecordNavigationOrigin(const std::wstring& path,
                                const std::wstring& displayName,
                                const std::wstring& parentPath = L"");

    // 当前目录给人看的名字：有来源记录就用记录的名字，否则按路径推导
    std::wstring DisplayNameFor(const std::wstring& path);

    // 后退 / 前进 / 向上
    void GoBack();
    void GoForward();
    void GoUp();

    // ---- 标签 ----
    void ApplyWindowModeFromSettings();
    void NewTab(const std::wstring& path);
    void SaveTabSession();
    bool RestoreTabSession();
    void CloseTab(size_t index);
    void CloseOtherTabs(size_t keepIndex);
    void CloseAllTabsToHome(size_t targetIndex);
    void ShowTabContextMenu(POINT clientPoint, size_t tabIndex);
    void ActivateTab(size_t index);

    // 启动后台枚举。
    // pushHistory=true 表示这是用户主动跳转：枚举成功后才把路径记入历史栈，
    // 失败则不入栈、保留旧窗口；false 用于刷新 / 切标签 / 后退前进，不动历史。
    void StartEnumeration(const std::wstring& path, bool pushHistory = false);

    // 按路径类型把地址栏切成对应写法（命名空间整条名字 / 系统文件夹折叠前缀 / 普通目录分段）
    void ApplyAddressBar(const std::wstring& path);

    // 窗口尺寸 / 视图变化后，按控件真实列数重排「此电脑」的分组标题行
    // （只在列数变化时才重排，平时什么都不做）
    void RefreshThisPcGrouping();

    // 重新枚举当前目录（复制/删除/新建之后调用）
    void RefreshCurrentFolder();

    // ---- 文件操作（阶段 4）----
    void DoCopy();          // Ctrl+C：记住选中的路径
    void DoCopyPath();      // Ctrl+Shift+C / 右键「复制文件路径」：把路径文字放进剪贴板
    void DoCut();           // Ctrl+X：记住选中的路径，粘贴时移动
    void DoPaste();         // Ctrl+V：复制/移动到家目录（含远程桌面那类虚拟文件）
    // Delete：删到回收站；permanent = true 时永久删除（Shell 会弹"确实要永久删除"确认框）
    void DoDelete(bool permanent = false);

    // 回收站专用：把选中项还原回原位置（走 Shell restore 动词，不进撤销栈）；清空整个回收站
    void RestoreSelection();
    // 回收站专用：把回收站全部条目（不依赖选中项）还原回原位置；走同一后台还原通道
    void RestoreAll();

    // 还原结果反馈：全成功且没重建目录就安静；重建过目录走状态栏说一句；
    // 有跳过项则弹窗逐个原因列清楚（否则用户看到"点了没反应"）。
    void ReportRestoreOutcome(const shellops::RestoreOutcome& outcome);
    void EmptyRecycleBin();

    // 按路径从当前枚举结果里取绝对 PIDL（压缩包内部删除等操作用）
    bool SelectedEntryPidls(const std::vector<std::wstring>& paths,
                            std::vector<std::vector<unsigned char>>& pidls);
    void DoNewFolder();     // Ctrl+Shift+N：新建文件夹

    // 批量重命名（选中多个时右键「批量重命名」）
    void DoBatchRename();

    // 在指定文件夹里开一个终端窗口（右键「在终端中打开」）
    // 优先 Windows Terminal，没有就退回 cmd.exe
    void DoOpenTerminalIn(const std::wstring& folderPath);

    // ---- 后台文件作业（复制 / 移动 / 删除可并发，避免大文件卡住界面）----
    struct FileOperationJob;   // 完整定义见下方「后台文件作业状态」区

    // 发起一个后台作业。上下文由 job 自带，不再共用全局成员。
    // 返回 false = 已达并发上限，本次被拒绝（内部已弹提示框）。
    bool StartFileOperation(std::shared_ptr<FileOperationJob> job,
                            std::function<HRESULT()> operation);

    // 是否还有作业在跑（撤销 / 刷新防抖等判断用）
    bool AnyOperationRunning();

    // 作业横条出现的项数阈值：达到才出条，不足完全不反馈；清空回收站不受此限。
    static constexpr size_t kStatusStripThreshold = 200;

    // 横条作业类别：决定横条底色 / 文字色（文案本身不随类别变）。
    enum class StatusStripKind {
        Copy,            // 复制 —— 绿
        Move,            // 剪切 / 移动 —— 蓝
        DeleteTrash,     // 删除到回收站 —— 橙
        DeletePermanent, // 永久删除 —— 红
        Restore,         // 回收站还原 —— 青
        EmptyBin,        // 清空回收站 —— 红
        ReadingBin,      // 回收站读取中 —— 浅红（被拦操作后的提醒横条）
        Loading          // 目录加载中 —— 蓝灰（超 1 秒未出结果的等待提示横条）
    };

    // 一条作业横条：类别（定颜色）+ 居中文案。
    struct StatusStripItem {
        StatusStripKind kind;
        std::wstring    text;
    };

    // 按作业类型拼状态栏“正在处理”文案：删除 / 移动 / 复制分别给一句话，带上总项数
    std::wstring BuildOperationStatusText(const FileOperationJob& job) const;
    // 汇总当前需要显示的作业横条条目（正向作业来自 m_jobs；还原 / 清空各一条在跑标志）
    std::vector<StatusStripItem> CollectStatusStripItems();
    // 是否已有一个「虚拟文件粘贴」在跑（这类进度条是单例，不能并发）
    bool VirtualPasteRunning();

    // ---- 拖放：接收别的程序拖进来的文件 ----
    void RegisterDropTargets();      // 列表 + 左栏 + 地址栏 + 标签栏都注册
    void UnregisterDropTargets();

    // 标签栏拖放：按鼠标客户区坐标更新悬停标签并起/重置延时切换定时器；
    // 未命中标签（或不可放置）时清理悬停状态。acceptable=false 表示已离开放置区。
    void UpdateTabDropHover(POINT ptClient, bool acceptable);
    // 清除标签栏拖放悬停状态：停定时器、清高亮、重绘标签栏
    void ClearTabDropHover();

    void PerformDropFromOutside(const std::vector<std::wstring>& sources,
                                const std::wstring&              targetDirectory,
                                DWORD                            effect,
                                bool                             createShortcut);

    // ---- 右键菜单 ----
    //
    // 资源管理器的右键菜单不是一套，而是按"点到什么"重新组合的。
    // 这里同样分场景构建，不同场景只出现该有的项：
    //
    //   Background     文件夹空白处：查看 / 粘贴 / 新建文件夹 / 新建 / 刷新 / 属性
    //   SingleFile     单选一个文件：打开 / 打开方式 / 剪切 / 复制 / 删除 / 重命名 / 属性
    //   SingleFolder   单选一个文件夹：打开 / 在新窗口中打开 / 剪切 / 复制 / 删除 / 重命名 / 属性
    //   Multiple       选中多个：打开 / 剪切 / 复制 / 删除 / 属性
    //   ShellItem      盘符、此电脑、控制面板这类：打开 / 在新窗口中打开 / 属性
    //   None           组标题、分隔行：不弹菜单
    enum class ContextScene
    {
        None,
        Background,
        SingleFile,
        SingleFolder,
        Multiple,
        ShellItem,
    };

    void ShowContextMenu(POINT screenPoint);

    // 按场景构建「这次有哪些菜单项可用」的描述（零成本：只用内存数据）。
    // 真正的顺序/显隐由 MenuLayout 决定，见 RenderMenu。
    std::vector<ui::MenuSpec> BuildBackgroundMenuSpecs();
    std::vector<ui::MenuSpec> BuildSingleFileMenuSpecs(const std::wstring& filePath);
    std::vector<ui::MenuSpec> BuildSingleFolderMenuSpecs(const std::wstring& folderPath);
    std::vector<ui::MenuSpec> BuildMultipleMenuSpecs();

    // 按用户配置的顺序/显隐渲染菜单（会跳过不可用项、折叠多余分隔线）
    void RenderMenu(HMENU menu, ContextScene scene, const std::vector<ui::MenuSpec>& specs);

    void BuildShellItemMenu(HMENU menu, const std::wstring& itemPath);

    // 压缩包内部的右键菜单（zip 给 打开/剪切/复制/删除/属性；其它给 打开/复制）
    void BuildContainerItemMenu(HMENU menu);

    // 当前右键选中的那一项是不是"压缩包文件"（zip/rar/7z 这类容器）
    // 由 ShowContextMenu 在拼菜单前填好；BuildSingleFileMenu 靠它决定
    // 要不要多给一条「在新窗口中打开」。
    bool m_menuPrimaryIsContainerFile = false;

    // 这次右键是"按住 Shift 点的"吗？
    // 是的话，「删除」执行永久删除（不进回收站），菜单文字保持和系统一样不变。
    // 由 ShowContextMenu 在拼菜单前填好。
    bool m_menuPermanentDelete = false;

    // 这次右键的对象要不要屏蔽「剪切」和「删除」？
    // 只有「主文件夹」里的桌面 / 文档 / 下载 / 图片 / 音乐这些系统入口才会打开
    // （它们是 Shell 重定向的已知文件夹，位置固定，搬不走也删不得）。
    // 同样由 ShowContextMenu 在拼菜单前填好。
    bool m_menuSuppressDeleteCut = false;

    // 查看 / 排序 / 新建文件夹 + 新建 这几块公共片段
    // 只负责把内容填进一个已经创建好的子菜单，不再自己往父菜单上挂
    void FillViewMenuContents(HMENU subMenu);
    void FillSortMenuContents(HMENU subMenu);
    void FillGroupMenuContents(HMENU subMenu);  // 「分组依据」子菜单：当前分组键打勾

    // ---- 撤销 / 恢复（多级，和资源管理器一样 Ctrl+Z / Ctrl+Y）----
    //
    // 每一步记成一条 UndoRecord：操作前在哪（beforePaths）、操作后在哪（afterPaths）。
    // 撤销 = 按相反方向做一遍，做完把这条压进重做栈；重做 = 再按原方向做一遍。
    //
    // 菜单文案跟系统一样，显示「撤销 删除」「撤销 重命名」「撤销 移动」
    // 「撤销 复制」「撤销 新建」；栈空时这一项整条不出现。
    //
    // 栈本身（50 级上限、新操作清空重做栈）在 core::UndoStack，这里只负责执行。
    using UndoKind   = core::UndoKind;
    using UndoRecord = core::UndoRecord;

    core::UndoStack m_undo;

    // ----------------------------------------------------------------
    // 需求八：回收站条目超阈值时，「撤销 删除」改为跳转系统回收站手动还原。
    //
    // m_recycleBranch：0 = 撤销删除（程序自动还原）；1 = 去回收站撤销（跳转系统回收站）。
    //   初始 1：数量未知时保守先走跳转——跳转只打开系统回收站窗口，不删不改、代价低。
    //   这个分支会落盘到 settings.json，重开沿用上次关掉时的值；没记过默认 1。
    // 阈值：≥2000 走跳转分支，<2000 走自动还原；正好 2000 算超阈值。
    // 条目数只在后台作业里临时计数、带回主线程翻分支，不长期保存、不落盘。
    // 存储层级跟 m_undo 一致：同一窗口的多个标签共享一份，独立窗口各自一份。
    // ----------------------------------------------------------------
    int       m_recycleBranch = 1;
    static constexpr long long kRecycleItemThreshold = 2000;

    void PushUndoRecord(const UndoRecord& record);   // 操作成功后压栈（同时清空重做栈）

    // 后台作业撤销占位：发起时先占一条"进行中"记录；成功回填路径并解除 pending；失败 / 取消摘掉。
    // 不进撤销栈的作业（永久删除、拖放建快捷方式）在 PushPendingUndo 里直接跳过。
    void PushPendingUndo(const FileOperationJob& job);
    void CompletePendingUndo(int jobId, const std::vector<std::wstring>& afterPaths);
    void DropPendingUndo(int jobId);

    // 状态栏临时提示（几秒后由定时器自动恢复成"N 个项目"计数）
    void ShowStatusHint(const std::wstring& text);

    void PerformUndo(bool fromKeyboard);             // fromKeyboard=true 是 Ctrl+Z，false 是右键「撤销」
    void PerformRedo(bool fromKeyboard);             // fromKeyboard=true 是 Ctrl+Y，false 是右键「恢复」
    void ClearUndoHistory();                         // 清空两栈

    // 后台线程里执行一条撤销 / 重做记录（不碰界面控件，只调 Shell / 文件 API）。
    // 返回 S_OK 表示整批成功；失败码表示整批失败 / 取消，调用方据此决定压不压回栈。
    // outRecycleCount：仅删除撤销回填本次遍历数到的回收站条目数，其余类型置 -1。
    // outAllMissing：撤销时记录里要动的源路径已全部不存在 → true，视为撤销目的已达到，
    //                收尾直接摘记录、不压重做栈；部分不存在则跳过缺失项、照常执行存在项。
    HRESULT ExecuteUndoRecord(const UndoRecord& record, HWND owner,
                              long long* outRecycleCount, bool* outAllMissing);
    // outAllMissing：重做时记录里要动的源路径已全部不存在 → true，收尾直接摘记录、不压回撤销栈。
    HRESULT ExecuteRedoRecord(const UndoRecord& record, HWND owner, bool* outAllMissing);

    // 批量改名记录的撤销/恢复：两段式把一批文件改成另一批名字，返回失败项数
    int RenameManyTwoStage(const std::vector<std::wstring>& fromPaths,
                           const std::vector<std::wstring>& toNames);

    // 在另一个窗口里打开这个目录（「在新窗口中打开」/ 按住 Ctrl 双击）。
    // 已经有窗口停在这个目录时会把它拉到前台，不再开新窗口。
    //
    // forceNewWindow = true：跳过上面那条"已有窗口就拉前台"的去重，一定开新窗口。
    // Ctrl+N / Ctrl+T 用这个（用户要求：当前目录也照开一份新的）。
    void OpenFolderInNewWindow(const std::wstring& folderPath, bool forceNewWindow = false);

    // Ctrl+双击：文件夹 → 在新窗口打开（返回 true 表示已处理）；
    // 文件/标题行等返回 false，交给默认的导航/打开逻辑
    bool ActivateItemInNewWindow(size_t index);

    // 别的窗口转来"打开这个目录"的请求、且当前目录正是它：拉到前台（可选选中某个文件）
    void ActivateFromRelay(const std::wstring& selectFile);

    void ShowPropertiesForSelection();

    // 按指定路径弹系统的「属性」窗口（左栏右键、列表里选中一项时都用它）
    void ShowPropertiesForPath(const std::wstring& path);

    // 按绝对 PIDL 弹系统的「属性」窗口（回收站等虚拟项没有磁盘路径，只能走 PIDL）
    void ShowPropertiesByPidl(const std::vector<unsigned char>& pidlBytes);

    // ---- 左栏（导航栏）右键菜单 ----
    //
    // 导航栏只上报"右键了哪个节点"，菜单构建和命令执行都在这里做，
    // 保证和文件列表里"文件夹右键"是同一套动作。
    void ShowNavigationContextMenu(const std::wstring& path, bool isPinned,
                                   bool isFolder, POINT screenPoint);

    // 把某个路径从常用区（固定区）里去掉：删配置 → 存盘 → 重建左栏
    void UnpinPinnedPath(const std::wstring& path);

    // 「新建」菜单内容（二级菜单：文件夹 + 系统 ShellNew 里登记的各类新文件模板）
    void FillNewMenuContents(HMENU subMenu);

    // 工具栏「新建文件」按钮：在按钮正下方弹出和右键一样的「新建」菜单，
    // 项和右键子菜单同一份快照、同一套命令号，点完照常走 WM_COMMAND
    void ShowToolbarNewFileMenu();

    // 按「新建」快照里第 index 项建一个东西出来（文件夹 / 文本文档 / 快捷方式…）
    void DoNewItem(size_t index);

    // 启动后把「新建」项枚举出来、把菜菜单图标取好（都在后台线程做）
    void StartBackgroundMenuData();

    // ---- 打开选中项 ----
    void OpenSelection();

    // 多选打开时，把失败的项先攒着，最后合并成一条提示。
    // 以前每项失败弹一个框：一次选 8 项就是 8 个框，几秒钟才点完。
    void ShowBatchOpenFailures();

    // ----------------------------------------------------------------
    // 「打开方式」（自研账本，不受系统关联影响）
    //
    // 规则（和用户对齐过的）：
    //   · 双击 / 右键「打开」永远用账本里记的默认程序；
    //   · 某个扩展名第一次用时弹一次设置窗口，设好就固定；
    //   · 设置窗口里点「跳过」= 这次按系统默认打开、不记录、下次还会问；
    //   · 默认程序被卸载 → 提示并让用户重选；
    //   · 右键「打开方式」子菜单只读内存里的账本，绝不读注册表
    //     （用户要求：影响右键菜单速度的事情非必要不做）。
    // -------------------------------------------------------------

    // 右键菜单里的「打开方式」子菜单内容（零成本：只读已经加载的配置）
    void FillOpenWithMenuContents(HMENU subMenu, const std::wstring& extension);

    // 用账本里第 programIndex 个程序打开所有选中文件
    void OpenSelectionWithProgram(size_t programIndex);

    // 打开某扩展名的设置窗口（manageOnly=false 时是"第一次询问"）
    // 打开「打开方式」设置窗口。
    //   filePath 非空 = 从"打开某个文件"触发（窗口里有「打开」按钮）；
    //   为空 = 从右键「添加或管理程序」触发。
    // 用户在窗口里点了「打开」就顺手用默认程序把这个文件打开。
    void ShowOpenWithSettings(const std::wstring& extension, bool firstTime,
                              const std::wstring& filePath = L"");

    // 按账本打开一个文件。返回 true 表示"这件事我们管了"（成功或已给用户提示），
    // 返回 false 表示"不归我们管"（特殊类型、或者没配置又跳过了），调用方走原来的逻辑。
    bool TryOpenFileWithOurChoice(const std::wstring& filePath, const std::wstring& extension);

    // 地址栏回车分流：网址 → 默认浏览器；命令 / 程序 → 运行；已存在的文档 → 按关联打开。
    // 返回 true 表示已按网址 / 命令 / 文档处理（不再当目录枚举）；
    // 返回 false 表示认不出，调用方维持原来的目录枚举流程。
    bool LaunchFromAddressBar(const std::wstring& text);

    // 双击压缩包（zip / rar / 7z…）的打开判定：走「打开方式」账本，
    // 没设过就弹设置窗口并默认用本程序，设过就按设过的打开。
    void OpenContainerEntry(const shell::ShellEntry& entry);

    // 进压缩包容器里浏览（OpenContainerEntry 里「用本程序打开」那条路）
    void NavigateContainerEntry(const shell::ShellEntry& entry);

    // ----------------------------------------------------------------
    // 解压"压缩包内部的项"：只有一套流程，双击和拖拽都走这里
    //
    // 执行侧全部在 shell::ContainerExtract（解压、缓存、临时目录、进度轮询），
    // 这里只做两件事：
    //   1) 从当前列表快照给解压模块提供 大小 / 修改时间 / 是不是文件夹；
    //   2) 把它的进度回调接到状态栏，并在解压期间立起 m_extractInProgress。
    //
    // 返回 false = 用户中途取消（ESC / 松开鼠标）；
    // 返回 true 但 realPaths 为空 = 一项都没解出来，原因在 lastError。
    // showMouseTip：拖拽时为 true（鼠标右下角提示条 + 松开左键取消）。
    // ----------------------------------------------------------------
    bool ExtractContainerPaths(const std::vector<std::wstring>& paths,
                               bool showMouseTip,
                               std::vector<std::wstring>& realPaths,
                               std::wstring& lastError);

    // 状态栏显示解压进度（文字由解压模块拼好传进来）
    void ShowExtractStatus(const std::wstring& text);

    // 解压结束：状态栏恢复成一整格，并把"N 个项目…"写回去
    void HideExtractStatus();

    // ----------------------------------------------------------------
    // 拖出前的路径准备（文件列表的 LVN_BEGINDRAG 会调它）
    //
    // 普通磁盘文件 → 原样返回，零成本（不查磁盘、不碰 COM）。
    // 压缩包内部的项 → 先解到临时目录，返回真实路径；解不出来的项跳过。
    // 一项都没解出来时返回空，调用方据此放弃这次拖动。
    //
    // 解压放在后台线程做，这里每 100 毫秒看一眼"落点文件长到多大了"，
    // 光标右下角的提示条显示的是真实解压进度（不是按项数估的），
    // 并且在这期间松开鼠标就等于取消这次拖动（返回空路径）。
    // ----------------------------------------------------------------
    std::vector<std::wstring> PrepareDragPaths(const std::vector<std::wstring>& paths);

    // 把某条程序的存在状态记进配置（只在值真的变了才写盘，避免频繁落盘）
    void SetOpenWithProgramAlive(const std::wstring& extension,
                                 const std::wstring& programKey,
                                 int alive);

// 左栏里点了一项：是目录就进去，是程序/快捷方式就启动它
void OpenPinnedOrFolder(const std::wstring& path, bool isFolderLike);

// 把拖进左栏固定区的东西记进配置文件（只记路径，不动文件本身）
void AddPinnedItems(const std::vector<std::wstring>& sources);

    // ---- 排序（点表头 / 右键排序菜单）----
    void OnColumnClick(int column);
    bool IsSortDisabledHere() const;      // 此电脑分组视图：排序整体禁用
    bool IsRecycleBinPath() const;        // 当前路径是不是回收站（删除时间/删除日期文案专用判定）
    // 回收站是否处于读取中：在回收站标签且（枚举读取中 或 旧快照兜底对齐中）。
    // 加载中内部操作（右键/删除/还原/清空）据此拦截；口径与状态栏「正在读取」一致。
    bool BinBusy() const;
    // 槽里结果是否已就绪且属于当前正在浏览的路径：枚举进行中（旧结果还占着槽）返回 false，
    // 排序 / 重排等交互据此直接忽略，避免拿上个目录的旧条目刷表。
    bool ResultReadyForInteraction();
    void SortByColumn(int column);        // 按指定列排序：同列切方向，异列从升序开始
    void SetSortAscending(bool ascending); // 在当前列上设定升/降序
    void ApplySortState();       // 按当前列/方向重排并刷新表头箭头、整表
    void SortEntries();          // 按当前排序状态排一遍数据（含分组聚合）
    void SortAndGroupEntries(std::vector<shell::ShellEntry>& entries, int perRow);  // 剔标题/占位→排序→分组聚合（两处复用）

    // ---- 分组依据（普通目录按类型/日期/首字母/大小分组）----
    bool IsGroupingPath() const;                          // 目录是否适合分组（普通磁盘目录，排除此电脑/包内/虚拟项；不看当前选没选分组）
    bool IsGroupingApplicable() const;                    // 当前分组是否真正生效：已选分组键 且 目录适合
    static bool IsGroupingView(FileListView::ViewMode mode);  // 分组只在详细/列表/小图标/平铺四个视图生效
    FileListView::ViewMode CurrentGroupingViewMode() const;  // 分组应采用的视图（旧视图值用默认视图兜底）
    void ApplyGrouping(std::vector<shell::ShellEntry>& entries, int perRow, bool blankRowAboveHeader);  // 聚合：按组键插标题行（平铺补占位格；详细/列表在标题上方插空行）
    void RelayoutGroupingAfterResize();  // 窗口宽度变化：普通目录分组按新列数重排占位格
    void SetGroupByMode(core::GroupBy mode);              // 切换分组依据：持久化 + 重建分组并刷新

    // ---- 重命名 ----
    void DoRename(size_t index, const std::wstring& newName);

    // 取当前结果（加锁拿一份引用，避免和枚举线程抢）
    std::shared_ptr<shell::EnumerateResult> CurrentResult();

    // 更新状态栏和标题里的项目数（局部增删后要刷新这两个地方）
    void UpdateTitle();

    // 后台枚举完成：batch 为这次枚举的世代号，落地前和当前世代号比对，过期结果直接丢弃
    void OnEnumerationDone(unsigned long long batch);

    // 撤销跳转分支：打开（或复用已有的）回收站标签，先切壳、后台枚举条目
    void OpenRecycleBinTab();

    // 后台角标判定完成：按路径把 overlayIndex 补到当前列表项上（列表可能已换目录，需核对）
    void OnOverlayDone();

    // 把本次枚举里的网络盘项投递到后台容量池（在线盘快补，掉线盘后台超时留空）
    void EnqueueDriveCapacity(const std::shared_ptr<shell::EnumerateResult>& result);

    // 懒启动两条复用工作线程；工作线程循环；后台容量回填消息处理；析构收尾
    void StartDriveCapacityWorkers();
    void DriveCapacityWorkerLoop();
    void OnDriveDone();
    void ShutdownDriveCapacityPool();

    // Shell 窗口集成（实验性，默认关）：按设置注册/注销
    void SyncShellWindowRegistration();

    // 处理其它程序发来的"打开文件夹并选中"（WM_COPYDATA 0xE32EE32E）
    void HandleShellSelectRequest(const void* data, DWORD size);

    // 枚举失败且路径在 %TEMP%\Yexp\ 下：临时解压缓存被清理了，
    // 退回最近一个还存在的上级目录，并且只提示一次。
    void HandleTempRootEnumerationFailure(const std::wstring& missingPath);

    // 后台文件操作完成（复制 / 移动 / 删除）：收进度、记撤销、局部更新列表
    void OnOperationDone(HRESULT hr, int jobId);

    // 双击条目
    void OnItemActivated(size_t index);

    // 重新布局所有子控件
    void LayoutChildren();

    // 当前左栏宽度（还没拖过时用默认值 240）
    int CurrentPaneWidth() const { return m_navWidth > 0 ? m_navWidth : Scale(240); }

    // 鼠标是不是压在「左栏和列表中间那条竖线」上（热区比线本身宽几像素，方便抓住）
    bool IsOnPaneDivider(int clientX) const;

    // 拖动分隔线：把左栏宽度改成鼠标所在的位置
    void UpdatePaneWidth(int clientX);

    // 按 DPI 缩放
    int Scale(int value) const;

    // 刷新导航按钮可用状态、状态栏文本
    void UpdateNavigationState();
    void UpdateStatusBar();
    // 横条条目数变化后重排内容区，并作废新旧横条区域重绘
    void RefreshStatusStrip();

    // 当前目录里「真正有多少项」——分组标题行不算（标题、状态栏都按它显示）
    size_t RealItemCount();

    // 切换视图模式（modeIsUserChoice 为真表示是用户从菜单选的，之后不再自动改）
    void ApplyViewMode(FileListView::ViewMode mode, bool modeIsUserChoice);

    // 按「视图档位链条」放大一档：状态栏右边的缩略图按钮和 Ctrl+滚轮共用这一份逻辑。
    void StepViewZoom(bool zoomIn);

    // 一下回到最小档（档位链条的第 0 档，也就是离开前那个组：详细/小图标/列表），
    // 注意不是强制切到「详细列表」——状态栏左边的列表图标按钮调用它。
    void StepViewToMinimum();

    // 刷新状态栏 ＋/－ 按钮的可用状态：到最大档（256）时 ＋ 置灰，到最左组时 － 置灰。
    void UpdateViewStepButtonsState();

    // ---- 阶段 10：把窗口状态记住 / 恢复回来 ----
    // 恢复（启动时调一次）：左栏宽度、三列宽度、上次的查看模式
    void RestoreSavedLayout();

    // 记住（关窗口时、拖完分隔线时、拖完表头列宽时调）：
    // 窗口位置大小与最大化、左栏宽度、三列宽度、当前查看模式、当前目录
    void SaveWindowState();

    // 按"当前目录是什么类型"给出该用的默认视图
    FileListView::ViewMode DefaultViewModeForCurrentPath() const;

    // ---- 位置显示默认表：视图 / 排序 / 分组按位置记忆 ----
    // 路径 → 表 key（内置 key；普通目录未自定义时回 global）
    std::wstring ResolveDisplayKey(const std::wstring& path) const;
    // 当前目录对应的条目；找不到兜底全局
    const core::DisplayDefault* CurrentDisplayEntry() const;
    core::DisplayDefault* CurrentDisplayMutableEntry();
    // 右键改动回写：条目固定则只改内存不落盘，否则写回对应条目
    void PersistDisplayViewMode(int mode);
    void PersistDisplaySort(int column, bool ascending);
    void PersistDisplayGroup(core::GroupBy mode);
    // 设置窗改完显示方式后，对当前目录内存态重套表 + 内存重排（不重扫盘）
    void ApplyDisplayDefaultsToCurrent();

    // 独立记忆视图的位置（此电脑 / 控制面板）：
    // 是这类位置就返回它的内部标识，普通目录返回空串。
    // 判定只看路径字符串，不查注册表、不调 COM、不探测文件。
    std::wstring ViewLocationKeyForPath(const std::wstring& path) const;

    // 某个位置该用的视图：配置里记过就用记的，没记过用它自己的默认（现在都是平铺）
    FileListView::ViewMode DefaultViewModeForLocation(const std::wstring& key) const;

private:
    HWND      m_hWnd      = nullptr;
    bool      m_hideOnClose = false;   // 后台宿主窗口：关闭 = 隐藏到托盘
    HINSTANCE m_hInstance = nullptr;

    // 普通目录那套视图（"全局"）。进「此电脑」「控制面板」时会临时切到它们自己的模式，
    // 出来后要按这个值恢复，否则会被那两处的记忆带跑。-1 表示还没定过。
    int m_globalViewMode = -1;

    // 启动时命令行指定的目录（「在新窗口中打开」用它开新窗口）。
    // 空表示没指定，按上次停的目录启动。
    std::wstring m_startupPath;

    // 启动时命令行传进来的是文件 → 这里是那个文件的完整路径。
    // 首次枚举完成后选中它并滚到可见，选完立刻清空（以后刷新不再抢选中）。
    std::wstring m_startupSelectFile;

    // Shell 窗口集成（实验性）：注册进 IShellWindows，让其它程序能定位到当前目录/文件
    std::unique_ptr<ui::ShellWindowHost> m_shellWindowHost;

    // ---- 多选打开 / 临时目录失败 ----
    // 多选打开时先收集失败的项，最后合并成一条提示（不再逐项弹框）
    struct OpenFailure
    {
        std::wstring name;      // 显示名
        std::wstring reason;    // 失败原因（解压模块给的原文）
    };

    std::vector<OpenFailure> m_batchOpenFailures;
    bool                     m_collectBatchOpenFailures = false;

    // 临时解压目录被清理的提示，每个窗口只弹一次
    bool                     m_tempRootGoneNotified = false;

    // ---- 视图模式 ----
    // 当前列表视图（大图标/小图标/列表/详细信息）。
    // 进入新目录时按"这个目录该用哪种视图"重新定一次（系统文件夹默认小图标，
    // 普通磁盘目录默认详细信息），用户从「查看」菜单手动选过之后就一直用他选的。
    FileListView::ViewMode m_viewMode        = FileListView::ViewMode::Details;
    bool                   m_viewModeManual  = false;   // 用户是否手动指定过视图
    FileListView::ViewMode m_baseGroupMode   = FileListView::ViewMode::Details;  // 最左组（详细/小图标/列表）离开前的具体视图：滚轮退回该组时恢复它，而不是统一落详细

    // ---- 子控件 ----
    FileListView m_fileListView;
    NavigationPane m_navigationPane;   // 左侧导航栏（快速访问 / 各硬盘）
    FlatButton   m_backButton;         // 后退（自绘扁平按钮）
    FlatButton   m_forwardButton;      // 前进
    FlatButton   m_upButton;           // 向上
    FlatButton   m_homeButton;         // 主页（点一下去「主文件夹」）
    FlatButton   m_refreshButton;      // 刷新
    FlatButton   m_thisPcButton;       // 计算机图标（地址栏左端，点了去「此电脑」）
    FlatButton   m_settingsButton;     // 设置（齿轮，地址栏右端）
    FlatButton   m_newFolderButton;    // 新建文件夹（齿轮左边，直接建文件夹）
    FlatButton   m_newFileButton;      // 新建文件（齿轮左边，弹出「新建」菜单）
    FlatButton   m_zoomInButton;       // 缩略图图标（状态栏右端右侧，逐步放大一档；等同 Ctrl+滚轮向上）
    FlatButton   m_zoomOutButton;      // 列表图标（状态栏右端左侧，一下回到最小档，不一定是详细列表）
    AddressBar   m_addressBar;         // 地址栏（分段可点击，比如 C: > Windows）

    HWND         m_hStatusBar     = nullptr;
    HFONT        m_hUiFont        = nullptr;   // 普通控件字体
    HFONT        m_tabCloseFont   = nullptr;   // 标签关闭按钮的 ×（比正文大一点）
    HACCEL       m_hAccelerator   = nullptr;   // 键盘快捷键表

    // ---- 内部剪贴板（复制/剪切用）----
    // 说明：这里不写系统剪贴板，只在程序内部记住路径。
    // 好处是实现简单可靠；代价是不能和资源管理器互相复制粘贴（二期可扩展）
    std::vector<std::wstring> m_clipboardPaths;
    bool                      m_clipboardIsCut = false;

    // ---- 数据 ----
    shell::IconCache   m_iconCache;
    NavigationHistory  m_history;

    // ---- 标签 ----
    std::vector<TabState> m_tabs;
    size_t                m_activeTab = 0;
    bool                  m_restoreTabsOnStartup = false;
    bool                  m_cacheHiddenOnly = false;   // 窗口隐藏时只保留当前标签缓存
    int                   m_middleTabCandidate = -1;
    std::vector<RECT>     m_tabRects;
    std::vector<RECT>     m_tabCloseRects;
    RECT                  m_tabPlusRect = {};
    RECT                  m_tabLeftRect = {};
    RECT                  m_tabRightRect = {};
    RECT                  m_minButtonRect = {};
    RECT                  m_maxButtonRect = {};
    RECT                  m_closeButtonRect = {};
    int                   m_windowButtonHover = -1;
    bool                  m_windowButtonTracking = false;
    int                   m_windowButtonPressed = -1;  // 标题栏三按钮按下候选（0 最小 / 1 最大 / 2 关闭），-1 无；松开仍在按钮内才触发
    bool                  m_resizingWindow = false;
    int                   m_resizeHit = 0;
    RECT                  m_resizeStartRect = {};
    POINT                 m_resizeStartCursor = {};
    int                   m_tabScrollOffset = 0;
    int                   m_tabHover = -1;
    bool                  m_tabHoverClose = false;
    bool                  m_tabTracking = false;
    int                   m_tabDragIndex = -1;
    int                   m_tabDragStartX = 0;
    bool                  m_tabDragging = false;
    int                   m_closeTabPressed = -1;  // 标签关闭 × 按下候选序号，-1 无；松开仍在该 × 上才关标签

    // 拖文件到标签栏：当前悬停的标签编号（-1 = 没有）。它同时作为标签栏拖放高亮依据；
    // 命中标签后起 300ms 定时器，到点才 ActivateTab，避免滑过误触。
    int                   m_dropHoverTab = -1;
    std::vector<std::wstring> m_pendingSelection;
    std::wstring              m_pendingTopItem;
    std::shared_ptr<shell::EnumerateResult> m_pendingCachedResult;
    unsigned long long        m_tabUseCounter = 0;

    void SaveActiveTab();
    void RestoreTab(size_t index);
    void UpdateActiveTabFromCurrent();
    void TrimTabCache();

    // 方案一：当前目录内容发生变化后，把其他标签里同一目录的旧条目缓存清掉。
    // 只清条目缓存，选中/滚动位置/视图/排序等状态字段原样保留。
    void InvalidateOtherTabCaches(const std::wstring& dirPath);

    // 清掉回收站标签的旧条目缓存：回收站是虚拟目录，读不到目录时间戳，新鲜度
    // 校验失效，离开时的旧快照不能留；别处删文件进回收站后，切回标签要重新枚举。
    void InvalidateRecycleBinTabCache();

    // 方案二：读取目录的最后写入时间（UTC）；路径无效或取不到时返回全 0。
    static FILETIME ReadDirLastWriteTime(const std::wstring& path);

    // 方案二：这份标签缓存对当前磁盘内容是否还有效。
    // 时间戳缺失或磁盘信息取不到时保守返回 true（保留缓存），避免误清。
    bool TabCacheStillFresh(const TabState& tab) const;
    void DrawTabBar(HDC dc, const RECT& clientRect);
    int  HitTestTab(POINT pt, bool& closeButton) const;
    void UpdateTabHover(POINT pt);
    void UpdateTabDrag(POINT pt);
    void ScrollTabs(int delta);
    void LayoutWindowButtons(const RECT& clientRect);
    void UpdateWindowResize();
    void DrawWindowButtons(HDC dc);
    int  HitTestWindowButton(POINT pt) const;
    void ActivateWindowButton(int button);  // 0 最小化 / 1 最大化还原 / 2 关闭
    int  TabBarHeight() const
    {
        // 最大化时保持原来的 40px；普通窗口上移 7px
        if (m_hWnd != nullptr && ::IsZoomed(m_hWnd))
        {
            return Scale(40);
        }
        return Scale(33);
    }

    // ---- 右键菜单用的小图标（后台预取，菜单只查内存）----
    MenuIconCache      m_menuIcons;

    // ---- 「新建」项快照（后台枚举一次，菜单只读这份）----
    std::vector<shell::ShellNewItem> m_shellNewItems;
    std::mutex                       m_shellNewMutex;
    std::thread                      m_shellNewThread;

    // 自绘菜单项的数据。
    // 菜单还开着的时候必须一直活着（WM_MEASUREITEM / WM_DRAWITEM 会取它），
    // 所以每次弹菜单前清空、弹完再清空，期间由这个 vector 兜住。
    // 用 unique_ptr 是为了地址稳定：vector 扩容搬家时数据对象本身不会动。
    struct MenuDrawItem
    {
        std::wstring text;              // 菜单项文字
        HICON        icon = nullptr;    // 16px 图标（可为空：画空位，不探测）
        bool         modern = false;    // 标签右键菜单的简约样式
    };

    std::vector<std::unique_ptr<MenuDrawItem>> m_menuDrawItems;

    // AttachMenuIcon 创建的菜单位图，菜单关闭后统一释放
    std::vector<HBITMAP> m_menuBitmaps;

    // 自定义快捷动作的运行时条目：命令号 → 动作 + 这一次的目标路径。
    // 菜单关掉后 WM_COMMAND 才到，所以这个 vector 要留到下一次弹菜单前再清。
    struct CustomActionRuntime
    {
        int                      commandId = 0;
        ui::CustomAction         action;
        std::vector<std::wstring> paths;
        std::wstring             currentDir;
    };

    std::vector<CustomActionRuntime> m_customActionEntries;

    // ---- 第三方动态组：一级空壳 + WM_INITMENUPOPUP 现场采集 ----
    struct LiveSubMenu
    {
        HMENU                    menu = nullptr;
        HMENU                    parentMenu = nullptr;
        UINT                     parentPosition = 0;
        shell::AppSourceRow      row;
        std::wstring             displayTitle;
        unsigned int             scene = 0;      // 老 MenuScene 位
        std::wstring             parentFolder;
        std::vector<std::wstring> targetPaths;
        bool                     filled = false;
    };

    std::vector<LiveSubMenu> m_liveSubMenus;

    struct RuntimeMenuEntry
    {
        int                       commandId = 0;
        shell::MenuInventoryItem  item;
        std::vector<std::wstring> targetPaths;
        std::wstring              parentFolder;
    };

    std::vector<RuntimeMenuEntry> m_runtimeMenuEntries;

    void AppendThirdPartyGroup(HMENU parent, const shell::AppSourceRow& row,
                               const std::wstring& displayName,
                               unsigned int oldScene,
                               const std::vector<std::wstring>& targetPaths,
                               const std::wstring& parentFolder);
    bool HandleInitMenuPopup(HMENU menu);
    bool InvokeRuntimeMenuCommand(int commandId);
    void AttachMenuIcon(HMENU menu, UINT position, HICON icon);

    // 画一个自绘菜单项（WM_DRAWITEM 里调）
    void DrawMenuItem(const DRAWITEMSTRUCT* drawItem);

    // 导航来源表：key 是小写路径，value 是"从哪儿进来的、叫什么名字"。
    // 见上面 NavigationOrigin 的说明。只在列表里双击进入时写入，
    // 后退/前进/地址栏跳转都沿用它，所以来回切也还是显示「文档」。
    std::map<std::wstring, NavigationOrigin> m_navOrigins;

    // ---- 后台枚举状态 ----
    std::thread                                  m_enumThread;
    // 上一轮没跑完、转入后台收尾的枚举线程（掉线盘会卡十几秒，切目录不再死等）。
    // 新线程起之前先把旧线程移到这里；析构 / 关窗时统一 join 兜底。
    std::vector<std::thread>                     m_bgEnumThreads;
    core::CancellationToken                      m_enumToken;
    std::mutex                                   m_resultMutex;
    std::shared_ptr<shell::EnumerateResult>      m_result;

    // 主枚举世代号：每次 StartEnumeration 递增；后台枚举结果回传时带上当时的号，
    // 落地时对不上当前号就丢弃，防止旧目录迟到的结果覆盖已经切换后的新目录。
    std::atomic<unsigned long long>              m_enumBatch{ 0 };

    // 主动跳转枚举前备份的上一次成功结果：枚举失败时回填，状态栏 / 导航状态
    // 跟着保留的旧窗口一起退回旧目录，不出现"正在读取…"空挂。
    std::shared_ptr<shell::EnumerateResult>      m_pendingOldResult;
    bool                                         m_pendingOldReady = false;

    // 本程序自己动作（删除 / 还原 / 清空回收站）完成时刻：紧随其后到达的系统
    // Shell 通知在抑制窗内不再触发全量重扫，避免摘行 / 主动刷新后又重复扫一遍。
    std::chrono::steady_clock::time_point       m_lastSelfActionDone{};
    bool                                         m_hasSelfActionStamp = false;

    // 切回回收站标签时，先把离开时的旧快照贴上兜底（不白屏），后台仍拉最新对齐：
    // 这段时间列表是旧快照，但状态栏要显示「正在读取…」，对齐结果落地后清零。
    bool                                         m_snapshotAligning = false;

    // 回收站这次正在重新枚举（打开 / F5 / 外部改动触发的重扫）。
    // 配合 m_enumPathIsRecycleBin 让状态栏在这些场景显示「正在读取…」，
    // 而不是只在换目录时显示。普通路径不看这两个标志。
    bool                                         m_enumInFlight          = false;
    bool                                         m_enumPathIsRecycleBin  = false;

    // ---- 当前目录的变化监视（别的程序改了文件时自动刷新，不用按 F5）----
    core::FolderWatcher                          m_watcher;

    // Shell 命名空间（回收站）变动通知注册句柄：SHChangeNotifyRegister 返回，
    // 退出时 SHChangeNotifyDeregister 反注册；0 表示未注册。
    ULONG_PTR                                     m_shellNotifyId = 0;

    // 注册 / 反注册回收站 Shell 变动通知（见 MainWnd.cpp 实现）
    void RegisterShellNotify();
    void UnregisterShellNotify();

    // ---- 后台文件作业状态（复制 / 移动 / 删除可并发）----
    //
    // 每个作业一个独立上下文（FileOperationJob），不再共用全局成员，
    // 这样多个作业并发回传时记账 / 摘行不会互相串账。并发数量不设我方上限，
    // 由系统自行调度（实测超量后系统会自动排队处理）。
    std::mutex                                   m_jobsMutex;
    std::vector<std::shared_ptr<FileOperationJob>> m_jobs;
    int                                          m_nextJobId = 0;

    // ---- 粘贴「虚拟文件」（远程桌面 / 邮件附件那类只能现场取内容的剪贴板）----
    //
    // 这种文件没有真实路径，内容是边从剪贴板取边写盘的，交给 IFileOperation 做不了，
    // 只能自己跑后台线程 + 自己显示进度。
    //
    //   m_pasteInProgress        —— 正在粘这类文件（状态栏改显示进度，ESC 可取消）
    //   m_pasteCancelRequested   —— 用户按了 ESC，后台线程看到就删掉写了一半的文件
    //   m_virtualPasteResultPaths —— 后台线程最终写出的真实路径（撤销记录要用）
    //
    // 进度条的显示细节（状态栏子类化、自绘、任务栏进度）都在 PasteProgressBar 里，
    // 这里只留"这一批的数据"：
    //   m_pasteItemSizes —— 清单每一项的字节数（0 = 文件夹或来源没给大小）
    //   m_pasteDoneBytes —— 已经写完的总字节（后台线程累加，界面线程读）
    std::atomic<bool>                            m_pasteInProgress{ false };

    // ---- 正在解压压缩包内部的项（双击 / 拖拽都走同一套）----
    //
    //   m_extractInProgress  —— 解压期间为 true：UpdateStatusBar 要让位，
    //                           不能把解压文字覆盖成"N 个项目"
    //   m_extractStatusShown —— 状态栏是否已经切成"左文字 / (按 ESC 取消)"两段
    //   m_extractStatusText  —— 当前左格文字（没变就不重写，少一次重绘）
    std::atomic<bool>                            m_extractInProgress{ false };
    bool                                         m_extractStatusShown = false;
    std::wstring                                 m_extractStatusText;

    // ---- 作业状态横条（删除 / 移动 / 复制 / 还原 / 清空，纵向堆叠在状态栏上方）----
    //
    //   触发口径（方案 A）：选中项数达到 kStatusStripThreshold 才出横条，不足阈值
    //   完全不反馈（不写状态栏、不出条）；清空回收站拿不到项数，无条件出条。
    //   正向作业条目从 m_jobs 派生；还原 / 清空各用一个在跑标志登记。
    //
    //   m_restoreRunning  —— 回收站还原在跑（不足阈值不置位）
    //   m_restoreText     —— 还原横条文案（“正在还原 N 项…”，置位时定好）
    //   m_emptyBinRunning —— 清空回收站在跑（无条件置位）
    //   m_statusStripRect —— 横条整体区域（供只作废横条区域重绘）
    bool                                         m_restoreRunning = false;
    std::wstring                                 m_restoreText;
    bool                                         m_emptyBinRunning = false;
    // 回收站加载中被拦过一次：提示横条只在用户尝试被拦操作后弹出，没操作不弹；
    // 新一轮枚举开始 / 本次枚举结束时清掉。
    bool                                         m_binHintShowing = false;
    // 通用加载提示：枚举超过 1 秒仍未落地时弹出「目录正在加载，请稍候…」。
    // 回收站被拦时让位给 m_binHintShowing 那条；新一轮枚举开始 / 本次枚举结束清掉。
    bool                                         m_loadingHintShowing = false;
    RECT                                         m_statusStripRect = {};

    // 取消标志用 shared_ptr 交给后台线程：窗口关闭/析构时线程可能还在跑，
    // 用共享所有权就不会读到已经销毁的成员
    std::shared_ptr<std::atomic<bool>>           m_pasteCancelRequested;

    // ---- 状态栏那条"字符进度条"要用的数据 ----
    //
    // 做法：一格代表相同的字节量，所以大文件占的格多、走得慢，小文件占的格少、
    // 走得快（视觉上就是"一个文件一格，文件越大格子越宽"）。
    //
    //   m_pasteItemSizes   —— 清单每一项的字节数（0 = 文件夹或来源没给大小）
    //   m_pasteDoneBytes   —— 已经写完的总字节（后台线程累加，界面线程读）
    std::shared_ptr<std::vector<LONGLONG>>       m_pasteItemSizes;
    std::shared_ptr<std::atomic<LONGLONG>>       m_pasteDoneBytes;

    // 进度条显示（状态栏子类化 + 自绘 + 任务栏按钮进度）
    PasteProgressBar                             m_pasteBar;

    // 粘贴虚拟文件（远程桌面那类）。剪贴板里没有这类东西时返回 false。
    bool DoPasteVirtualFiles(const std::wstring& targetDirectory);

    // 这次后台操作是干什么的（决定完成后是整表刷新还是局部增删）
    enum class FileOperationKind { None, Copy, Move, Delete };

    // 一次后台文件作业的完整上下文。
    //
    // 以前这些信息散在几个全局成员里，单作业时没问题；一旦并发，
    // 后发起的作业会覆盖全局成员，先完成的作业回传就会挂错账。
    // 现在每个作业自带一份，回传时按作业 ID 取自己的上下文。
    struct FileOperationJob
    {
        // 作业方向：正向复制/移动/删除；撤销（Ctrl+Z）；重做（Ctrl+Y）。
        // 撤销 / 重做也走同一条后台 STA 线程，避免在主线程同步堵死界面。
        enum class JobDirection { Forward, Undo, Redo };

        int                                          id = 0;
        FileOperationKind                           kind = FileOperationKind::None;
        JobDirection                                 direction = JobDirection::Forward;
        bool                                         permanent = false;            // 删除是否永久删除（不进回收站）
        bool                                         clearClipboardWhenDone = false; // 剪切成功后清空剪贴板
        bool                                         virtualPaste = false;          // 远程桌面那类虚拟文件粘贴
        std::vector<std::wstring>                    sourcePaths;
        std::wstring                                 targetDirectory;
        std::shared_ptr<std::vector<std::wstring>>   copyResults;      // 同目录副本的真实路径（带「 - 副本」后缀）
        std::shared_ptr<std::vector<std::wstring>>   virtualResults;   // 虚拟粘贴写出的目标路径
        std::shared_ptr<std::wstring>                virtualMessage;   // 虚拟粘贴失败 / 取消提示

        // 撤销 / 重做作业带回栈用的整条记录（正向作业留空）
        UndoRecord                                   record;

        // 需求八：回收站条目超阈值时，撤销删除改为跳转系统回收站手动还原。
        // recycleCount：本次撤销遍历顺带数到的回收站全部条目数；-1 = 没数到（未知）。
        // recycleJump：本次撤销是不是「去回收站撤销」跳转分支（不跑自动还原）。
        long long                                    recycleCount = -1;
        bool                                         recycleJump   = false;

        // 撤销时记录里要动的源路径已全部不存在：视为撤销目的已达到，
        // 收尾直接摘除该步记录、不压重做栈（没有可重做的东西）。
        bool                                         allSourceMissing = false;

        std::thread                                  thread;
        std::atomic<bool>                            running{ true };
        HRESULT                                      result = E_FAIL;

        // 后台操作带回的整批结果：是否被中止、逐项完成 / 失败情况。
        // 收尾只对确认完成的项摘行、记撤销；取消 / 部分失败的项保留在列表里可重试。
        shellops::OpResult                           opResult;
    };

    // 复制/移动完成后的那次刷新，是否要把"新出现的项"选中（和资源管理器一致）
    bool                                         m_selectNewAfterEnum = false;

    // 新建文件夹/文件后的那次刷新，选中新项后是否自动进入改名（新建体验：建完就起名）。
    // 仅新建流程置真；复制/移动粘贴完只选中、不进改名。
    bool                                         m_renameNewAfterEnum = false;

    // ----------------------------------------------------------------
    // 当前显示的是不是「压缩包内部」
    //
    // 枚举结果里带回来的标记（见 shell::EnumerateResult）：
    //   m_currentIsContainer —— 当前目录是压缩包这类容器（不分格式）
    //
    // 用途：右键菜单里该出现哪些项、Ctrl+X / 删除 / 粘贴要不要生效。
    // 压包内部一律只读（zip 也一样），所以没有"哪种格式能写"的第二套判断。
    // 存成成员是为了右键菜单弹出时零成本（不查磁盘、不碰 COM）。
    // ----------------------------------------------------------------
    bool                                         m_currentIsContainer = false;

    // 上次给「此电脑」排分组标题时用的"一行几格"。
    // 窗口宽度一变这个数就变，RefreshThisPcGrouping 拿它做比较。
    int                                          m_thisPcPerRow = 0;

    // ---- 排序状态 ----
    int                                          m_sortColumn    = 0;      // 0 名称 1 日期 2 类型 3 大小
    bool                                         m_sortAscending = true;

    // ---- 分组依据状态（全局一份，重启记住；None = 不分组）----
    core::GroupBy                                m_groupBy       = core::GroupBy::None;
    bool                                         m_resultReady = false;
    double                                       m_elapsedMs   = 0.0;
    std::wstring                                 m_enumPath;

    // 本次枚举是不是用户主动跳转（成功后才入历史栈）；以及是不是从地址栏
    // 编辑框回车进来的（失败时保留编辑框并把字标红）。
    bool                                         m_pendingPushHistory = false;
    bool                                         m_navFromEdit        = false;

    // 后台角标判定结果（枚举线程打包、UI 线程取走）：路径 → overlayIndex
    // 和 m_result 一样由 m_resultMutex 保护
    std::shared_ptr<std::vector<std::pair<std::wstring, int>>> m_overlayUpdates;
    std::wstring                                 m_overlayPath;

    // ---- 后台网络盘容量查询（限并发 2，懒启动常驻）----
    //
    // 掉线网络盘首次查容量会阻塞 11~21 秒且中途掐不断，不能放进枚举首屏同步段。
    // 网络盘项丢给两条复用工作线程：在线盘几毫秒补上容量，掉线盘在后台超时留空；
    // 切目录只递增批次号作废旧任务，不等后台线程收尾。
    struct DriveCapacityTask
    {
        std::wstring fullPath;        // 条目完整路径（回填按路径对行号）
        std::wstring entryPath;       // 本批次所属目录路径（回填前校验目录一致）
        wchar_t      driveLetter = 0;
        int          driveType = 0;
        std::wstring uncPath;
        unsigned long long batchId = 0;
    };
    std::mutex                                   m_driveMutex;
    std::condition_variable                      m_driveCv;
    std::deque<DriveCapacityTask>                m_driveQueue;
    std::vector<std::thread>                     m_driveWorkers;
    std::atomic<bool>                            m_driveStop{ false };
    std::atomic<unsigned long long>              m_driveBatch{ 0 };
    // 后台容量回填结果槽（类比 m_overlayUpdates）：路径 → (可用字节, 总字节)
    std::shared_ptr<std::vector<std::pair<std::wstring, std::pair<uint64_t, uint64_t>>>> m_driveUpdates;
    std::wstring                                 m_drivePath;

    // ---- 当前窗口标题 ----
    // 记一份，只在标题真的变了才去设置：
    // 每次刷新都重设标题会让任务栏按钮重新生成，视觉上窗口会"闪一下"
    std::wstring                                 m_lastTitle;

    // ---- 状态栏最后写进去的文字 ----
    // 同样只在文字真的变了才重设，否则「14 个项目」和「正在读取…」来回切，
    // 状态栏看着一直在闪
    std::wstring                                 m_lastStatusText;

    // ---- 选中变化后要不要再刷一次状态栏（合并通知用）----
    // 虚拟列表在 Shift 多选时先发通知、后提交选中状态，所以选中变化不立刻算，
    // 而是丢一条 WM_APP_SELECTION_CHANGED 到队尾；这个标志防止连发几十条。
    bool                                         m_selectionRefreshPending = false;

    // ---- 左栏宽度（拖中间那条分隔线时改变）----
    // 拖动只改这一次运行里的值；松手那一刻会写进配置文件（阶段 10 已做）
    int  m_navWidth         = 0;       // 0 表示还没拖过，用默认宽度
    bool m_draggingSplitter = false;   // 是不是正在拖那条线
    bool m_paneVisible      = false;   // 左栏当前是否显示（窗口太窄时会收起来）

    // 启动时要不要直接最大化（按上次关窗口时的状态）
    bool m_startMaximized   = false;

    // 两条分隔线的位置：LayoutChildren 里算好，WM_PAINT 直接照着画
    RECT m_addressDividerRect = {};    // 地址栏下面那条横线
    RECT m_paneDividerRect    = {};    // 左栏右边那条竖线

    // 上一次布局时两条线的位置。
    // 用途：窗口变窄/变矮以后，线会跟着变短，旧线多出来的那一截要把重画区域
    // 一起算进来，否则旧线会留在界面上擦不掉。
    RECT m_prevAddressDividerRect = {};
    RECT m_prevPaneDividerRect    = {};
};
