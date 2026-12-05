// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/core/Settings.h
//
// 本软件唯一的配置文件（公用）。
//
// 【为什么只做一个配置文件】
//   以后要记的东西会越来越多：窗口大小、各列宽度、左栏宽度、上次打开的目录、
//   左边的固定区……如果每样东西单独存一个文件，目录里很快就一堆零碎文件，
//   备份、排查、手工改都麻烦。
//   所以统一存到 %APPDATA%\FileExplorer\settings.json 一个文件里，
//   结构按功能分组（现在只有 "pinned"，以后加 "window" / "columns" / "lastFolder"）。
//
// 【为什么用 JSON】
//   纯文本、带缩进，出问题时用记事本就能打开看清楚哪里不对；
//   比注册表好备份（拷走文件就行），比二进制好排查。
// ============================================================================

#pragma once

#include <map>
#include <string>
#include <vector>

namespace core
{

// 左栏固定区里的一条：拖进来的文件夹或程序
struct PinnedItem
{
    std::wstring name;      // 显示名（一般就是文件名本身）
    std::wstring path;      // 完整路径（文件夹 / .exe / .lnk）
    bool         isFolder;  // true = 文件夹（点了进目录）；false = 程序（点了启动）
};

// 窗口位置与大小（重启后要回到原样）
// valid = false 表示配置文件里还没记过（首次运行），此时按默认大小居中开。
struct WindowState
{
    int  x         = 0;
    int  y         = 0;
    int  width     = 0;
    int  height    = 0;
    bool maximized = false;
    bool valid     = false;
};

// 详细信息视图里三列固定列的宽度。
// 名称列不存 —— 它永远"吃掉剩下的宽度"（和资源管理器一样），
// 只有「修改日期 / 类型 / 大小」是用户可能去拖的固定列。
struct ColumnWidths
{
    int  time  = 0;
    int  type  = 0;
    int  size  = 0;
    bool valid = false;
};

// ============================================================================
// 「打开方式」：我们自己记的一份账本
//
// 【为什么要自己记，不走系统关联】
//   "哪种文件用哪个程序打开"这件事写在注册表里，任何装过的软件都能往里塞自己：
//   往 FileExts\.xxx\OpenWithList 写一行、往 OpenWithProgids 挂一个 ProgID，
//   于是系统右键的"打开方式"里全是垃圾，默认程序也会被悄悄改掉。
//
//   这里改成：只有你主动打开「打开方式」设置窗口的那一刻，才去系统读一次候选；
//   读完存进我们自己的配置文件，之后右键菜单和双击一律按这份账本走。
//   系统那边怎么改都影响不到我们——除非你自己在窗口里改。
//
// 【两类程序】
//   kind = "exe"：普通 Win32 程序，启动方式是 CreateProcess(exe, "文件路径")；
//   kind = "uwp"：商店应用（照片、商店版记事本），没有 exe 可执行，
//                 要用 AppUserModelID 通过系统接口激活。
// ============================================================================

// 「打开方式」里的一条程序
struct OpenWithItem
{
    std::wstring kind;      // "exe" 或 "uwp"
    std::wstring path;      // kind=exe 时：exe 全路径
    std::wstring appId;     // kind=uwp 时：AppUserModelID（如 Microsoft.Windows.Photos_8wekyb3d8bbwe!App）
    // kind=uwp 时：这个商店应用在注册表里登记的类型标识（ProgID，如
    // AppX4ztfk9wxr86nxmzzq47px0nh0e58b8fw）。
    // 打开文件时必须用它——系统只认 ProgID 上挂的激活处理器，
    // 光有 AUMID 是打不开商店应用的（实测 ActivateForFile 一律失败）。
    std::wstring progId;
    std::wstring name;      // 给人看的名字（"记事本"、"照片"）
    std::wstring args;      // 命令行模板，可能含 %1（系统读来的才有）；自己添加的为空

    // 程序还在不在：-1 还没查过 / 1 还在 / 0 已经不在了（卸载、移动、磁盘没连）
    // 只会在两个时候更新：打开「打开方式」设置窗口时、真正打开文件时。
    // 右键菜单弹出时一律不查（查注册表/碰文件系统会拖慢右键），只读这个结果。
    int          alive = -1;
};

// 一个扩展名对应的一份账本
struct OpenWithEntry
{
    std::wstring              ext;         // ".txt"、"(无扩展名)"
    std::vector<OpenWithItem> items;       // 登记过的程序
    std::wstring              defaultKey;  // 默认程序的身份串（见 OpenWithKey）；空 = 还没设过
};

// 一条程序的身份串：exe 用小写全路径，商店应用用 "uwp:<AUMID>"。
// 勾选状态、默认程序都按这个串比对，改路径时不会张冠李戴。
std::wstring OpenWithKey(const OpenWithItem& item);

// 「启动位置」：无参数启动 / Win+E 时打开哪里
enum class StartupLocation
{
    LastFolder = 0,   // 最后一次打开的文件夹（默认，保持旧行为）
    ThisPc     = 1,   // 此电脑
    Home       = 2,   // 主文件夹（Shell 的 Home 视图）
    Custom     = 3,   // 用户自定义目录
};

// 列表「分组依据」：只对普通磁盘目录生效；None = 不分组，纯按列排序。
// 分组是在数据里插标题行（虚拟模式不支持原生分组），不做折叠。
enum class GroupBy
{
    None        = 0,  // 不分组
    Type        = 1,  // 按类型列文案（扩展名 / 文件夹 / 快捷方式）分组
    Date        = 2,  // 按修改日期分段：今天 / 昨天 / 本周 / 本月 / 上个月 / 更早
    NameInitial = 3,  // 按名称首字母分组（汉字走拼音首字母，其余归「其它」）
    Size        = 4,  // 按大小区间分组
};

// ----------------------------------------------------------------------------
// 「位置显示默认」：某个位置单独一套 视图 / 排序 / 分组
//
// 一张表里每条对应一个位置：
//   · 内置位置用固定英文 key（见下面 kDisplayKey* 常量）；
//   · 用户在设置窗口里手动加的目录，key 就是它的真实路径。
//
// fixed（固定）= 勾上以后，在管理器里右键改查看 / 排序 / 分组只在本次会话
// 临时生效，不回写本表；只有在设置窗口里改这条才真正存盘。不勾则右键改动
// 直接记到这条上。
// ----------------------------------------------------------------------------
struct DisplayDefault
{
    std::wstring key;          // 位置标识：内置 key 或真实路径
    int  viewMode      = 3;    // FileListView::ViewMode 整数；3 = 详细信息
    int  sortColumn    = 0;    // 0 名称 1 日期 2 类型 3 大小
    bool sortAscending = true;
    int  groupBy       = 0;    // core::GroupBy 整数；0 = 不分组
    bool fixed         = false; // 固定：右键改动不回写本表
    bool builtin       = false; // 内置条目：设置界面里不可删除
};

// 内置位置的固定标识（不用路径：GUID / shell: 前缀写法以后改了，配置记录也不失效）
constexpr const wchar_t* kDisplayKeyGlobal       = L"global";        // 兜底：没单独配的位置都套它
constexpr const wchar_t* kDisplayKeyThisPc      = L"thispc";       // 此电脑
constexpr const wchar_t* kDisplayKeyControlPanel = L"controlpanel"; // 控制面板
constexpr const wchar_t* kDisplayKeyDownloads   = L"downloads";     // 下载
constexpr const wchar_t* kDisplayKeyRecycleBin  = L"recyclebin";    // 回收站

// 重启恢复标签用：只记路径和视图/排序，不记选中和滚动
struct TabSessionEntry
{
    std::wstring path;
    int  viewMode = 3;          // FileListView::ViewMode 的整数值
    bool viewModeManual = false;
    int  sortColumn = 0;
    bool sortAscending = true;
};

// ============================================================================
// 同步状态角标（Overlay）：一套处理器的显示范围配置
//
//   allPaths = true  → 这套处理全部路径（paths 忽略）
//   allPaths = false → 白名单：只处理 paths 及其子目录；paths 为空即这套禁用
//
// 一期界面阶段：套列表还没接真实注册表枚举，这里先把配置结构定下来，
// 弹窗用占位套填充；后续接入处理器时按 id 对齐。
// ============================================================================
struct OverlaySet
{
    std::wstring              id;        // 套标识（一期占位用英文名，二期对齐处理器）
    std::wstring              name;      // 界面显示名（应用名）
    bool                      allPaths = true;
    std::vector<std::wstring> paths;     // 白名单目录（含子目录）
};

// 本软件公用配置。全程序只有一个实例（Settings::Instance()）。
class Settings
{
public:
    static Settings& Instance();

    // 从磁盘读。文件不存在算正常情况（首次运行），返回 true。
    // 文件坏了会把坏文件改名成 settings.json.bad 再返回 false，不会悄悄丢内容。
    bool Load();

    // 写回磁盘。先写 .tmp 再替换，写到一半出错也不会把原文件弄坏。
    bool Save();

    // 标记"即将清除全部配置、退出程序"：之后所有 Save() 都直接返回成功、不落盘，
    // 避免退出时把内存里的旧配置又写回刚删掉的配置文件。
    void DiscardOnExit() { m_discardOnExit = true; }

    const std::vector<PinnedItem>& PinnedItems() const { return m_pinnedItems; }

    // 加一条固定项。同路径（忽略大小写）已经有了就不重复加，返回 false。
    bool AddPinned(const PinnedItem& item);

    // 删掉一条固定项。路径不存在返回 false。
    bool RemovePinned(const std::wstring& path);

    bool IsPinned(const std::wstring& path) const;

    // ---------------- 阶段 10：记住窗口状态 ----------------
    // 说明：这一组不做"每改一次就自动存盘"，由调用方决定什么时候写。
    // 现在只在两处写：关窗口时、拖完分隔线 / 拖完表头列宽时。

    // 配置是否已经从磁盘读过了（读是幂等的，重复调用不会重读）
    bool Loaded() const { return m_loaded; }

    const WindowState&  Window() const { return m_window; }
    void                SetWindow(const WindowState& state) { m_window = state; }

    // 左栏宽度。0 表示没记过（用默认值）
    int  PaneWidth() const { return m_paneWidth; }
    void SetPaneWidth(int width) { m_paneWidth = width; }

    const ColumnWidths& Columns() const { return m_columns; }
    void                SetColumns(const ColumnWidths& widths) { m_columns = widths; }

    // 上次用的查看模式（FileListView::ViewMode 的整数值）。-1 表示没记过。
    // manual = 用户是不是从「查看」菜单亲手选的（是的话以后不再按目录自动切）
    int  ViewMode() const { return m_viewMode; }
    bool ViewModeManual() const { return m_viewModeManual; }
    void SetViewMode(int mode, bool manual)
    {
        m_viewMode       = mode;
        m_viewModeManual = manual;
    }

    // ---------------- 按位置单独记忆的查看模式 ----------------
    //
    // 「此电脑」「控制面板」这两处不跟全局的 view.mode 走，各有一份自己的模式，
    // 互相之间也不影响（在控制面板里切视图不会把此电脑带跑）。
    //
    // key 用程序内部固定的英文标识（"thispc" / "controlpanel"），不用路径：
    // 路径写法（GUID、shell:: 前缀）万一以后改，配置里的记录也不会失效。
    //
    // 返回 -1 表示这个位置还没记过，调用方用该位置自己的默认值（现在都是平铺）。
    int  LocationViewMode(const std::wstring& key) const;
    void SetLocationViewMode(const std::wstring& key, int mode);

    // 上次停留的目录（下次启动直接打开这里）
    const std::wstring& LastFolder() const { return m_lastFolder; }
    void                SetLastFolder(const std::wstring& path) { m_lastFolder = path; }

    // ---------------- 启动位置 ----------------
    StartupLocation Startup() const { return m_startupLocation; }
    void SetStartup(StartupLocation location) { m_startupLocation = location; }

    const std::wstring& CustomStartupFolder() const { return m_customStartupFolder; }
    void SetCustomStartupFolder(const std::wstring& path) { m_customStartupFolder = path; }

    // 无参数启动时的实际路径：把上面四项解析成主窗口能接受的路径
    // （此电脑/主文件夹是 Shell 命名空间路径，不是文件系统目录）。
    std::wstring ResolveStartupPath() const;

    // 后台宿主用：丢掉内存里的旧值，重新读一次磁盘
    void ReloadFromDisk();

    // ---------------- 快速启动 ----------------
    bool BackgroundStartup() const { return m_backgroundStartup; }
    void SetBackgroundStartup(bool enabled) { m_backgroundStartup = enabled; }

    bool TakeOverWinE() const { return m_takeOverWinE; }
    void SetTakeOverWinE(bool enabled) { m_takeOverWinE = enabled; }

    // ---------------- 窗口模式 ----------------
    // 多标签模式（默认开）；关掉就是原来的"一个窗口一个目录"
    bool TabsEnabled() const { return m_tabsEnabled; }
    void SetTabsEnabled(bool enabled) { m_tabsEnabled = enabled; }

    // 只允许一个实例（仅多标签模式；默认开）
    bool SingleInstance() const { return m_singleInstance; }
    void SetSingleInstance(bool enabled) { m_singleInstance = enabled; }

    // ---------------- 需求八：回收站撤销分支 ----------------
    // 0 = 撤销删除（程序自动还原）；1 = 去回收站撤销（跳转系统回收站）。
    // 记住上次关掉时的分支，重开直接沿用；配置里没记过默认 1（数量未知时保守先走跳转）。
    int  RecycleBranch() const { return m_recycleBranch; }
    void SetRecycleBranch(int branch) { m_recycleBranch = branch; }

    // ---------------- 重启恢复标签 ----------------
    const std::vector<TabSessionEntry>& TabSession() const { return m_tabSession; }
    void SetTabSession(const std::vector<TabSessionEntry>& entries) { m_tabSession = entries; }
    int  ActiveTabIndex() const { return m_activeTabIndex; }
    void SetActiveTabIndex(int index) { m_activeTabIndex = index; }

    // ---------------- 界面开关 ----------------
    // 右键菜单里是否显示程序图标（「打开方式」各项、「新建」各项前面）。
    // 默认关：不显示图标就是以前的纯文字菜单，最省事也最快。
    // 打开以后菜单项改成自绘，图标来自后台预先取好的内存缓存，弹出菜单时仍然零成本。
    bool MenuIcons() const { return m_menuIcons; }
    void SetMenuIcons(bool show) { m_menuIcons = show; }

    // ---------------- 显示隐藏文件 / 系统文件 ----------------
    // 对应资源管理器「查看」选项卡里的两个选项：
    //   showHiddenFiles —— 显示隐藏的文件、文件夹（FILE_ATTRIBUTE_HIDDEN）
    //   showSystemFiles —— 显示受保护的操作系统文件（FILE_ATTRIBUTE_SYSTEM）
    // 两个都默认关，行为和以前一样（隐藏项根本不会枚举出来）。
    // 注意：系统文件通常本身也带隐藏属性，所以只勾"显示隐藏"时系统文件照样不出来，
    // 这一点和资源管理器一致（它也是"受保护的系统文件"单独一个开关）。
    bool ShowHiddenFiles() const { return m_showHiddenFiles; }
    void SetShowHiddenFiles(bool show) { m_showHiddenFiles = show; }

    bool ShowSystemFiles() const { return m_showSystemFiles; }
    void SetShowSystemFiles(bool show) { m_showSystemFiles = show; }

    // 两个开关里只要有一个是开的，枚举时就得把隐藏项一起拿回来（SHCONTF_INCLUDEHIDDEN），
    // 再按上面的两个开关逐项过滤。两个都关时走老路径，一个隐藏项都不枚举，零额外开销。
    bool NeedHiddenItems() const { return m_showHiddenFiles || m_showSystemFiles; }

    // ---------------- Shell 窗口集成（实验性，默认关） ----------------
    // 打开后把主窗口注册进 IShellWindows：
    //   - Chrome/Edge/WPS 的「打开文件夹并选中」能把文件选中；
    //   - Listary 这类工具能读到当前打开的目录。
    // 关闭 = 完全不注册，行为和以前一模一样（零副作用）。
    bool ShellWindowIntegration() const { return m_shellWindowIntegration; }
    void SetShellWindowIntegration(bool enabled) { m_shellWindowIntegration = enabled; }

    // ---------------- 同步状态角标（Overlay） ----------------
    // 总开关：默认勾上（首次安装默认显示同步状态）。关闭时不加载任何处理器，等价现状。
    bool OverlayEnabled() const { return m_overlayEnabled; }
    void SetOverlayEnabled(bool enabled) { m_overlayEnabled = enabled; }

    // 各套的显示范围配置（顺序即优先级，数组下标 = 优先级序号）
    const std::vector<OverlaySet>& OverlaySets() const { return m_overlaySets; }
    void SetOverlaySets(const std::vector<OverlaySet>& sets) { m_overlaySets = sets; }

    // ---------------- 快捷方式箭头 ----------------
    // 总开关：默认勾上（首次安装默认在 .lnk / .url 图标左下角叠系统箭头）。
    // 关闭时不取箭头、不合成，图标走原有流程，等价现状。
    bool ShowShortcutArrow() const { return m_showShortcutArrow; }
    void SetShowShortcutArrow(bool enabled) { m_showShortcutArrow = enabled; }

    // ---------------- 地址栏运行命令 / 打开网址 ----------------
    // 总开关：默认勾上。关闭时地址栏回车只按目录路径导航，不解析命令 / 网址，等价现状。
    bool AddressBarRunEnabled() const { return m_addressBarRunEnabled; }
    void SetAddressBarRunEnabled(bool enabled) { m_addressBarRunEnabled = enabled; }

    // ---------------- 缩略图（2.4 新增） ----------------
    // 总开关：默认勾上。打开后可出图的位图文件在各档位显示内容缩略图；
    // 关闭时一律显示普通图标，等价改动前。
    bool ShowThumbnails() const { return m_showThumbnails; }
    void SetShowThumbnails(bool enabled) { m_showThumbnails = enabled; }

    // ---------------- 列表分组依据（2.4 新增） ----------------
    // 全局一份，重启记住；不按目录单独记忆。None = 不分组。
    GroupBy GroupByMode() const { return m_groupBy; }
    void    SetGroupByMode(GroupBy mode) { m_groupBy = mode; }

    // ---------------- 位置显示默认（视图 / 排序 / 分组，按位置记忆） ----------------
    // 每条对应一个位置（内置或自定义目录）；进目录按表恢复，右键改动按固定开关决定是否回写。
    const std::vector<DisplayDefault>& DisplayDefaults() const { return m_displayDefaults; }
    std::vector<DisplayDefault>& MutableDisplayDefaults() { return m_displayDefaults; }
    const DisplayDefault* FindDisplayDefault(const std::wstring& key) const;
    DisplayDefault* FindDisplayDefault(const std::wstring& key);
    // 按 key 覆盖已有条目；没有就追加。
    void SetDisplayDefault(const DisplayDefault& item);
    // 删除一条自定义条目（内置条目调用方不应删）。
    void RemoveDisplayDefault(const std::wstring& key);

    // ---------------- 「打开方式」账本 ----------------
    const std::vector<OpenWithEntry>& OpenWithEntries() const { return m_openWith; }

    // 查某个扩展名的账本；没有返回 nullptr（只读用）
    const OpenWithEntry* FindOpenWith(const std::wstring& ext) const;

    // 同上，但可以改（没有就新建一条空账本）
    OpenWithEntry& EnsureOpenWith(const std::wstring& ext);

private:
    Settings() = default;

    // 宽字符 ↔ UTF-8。JSON 里存的是 UTF-8 文字，程序内部用 wchar_t
    static std::string  ToUtf8(const std::wstring& text);
    static std::wstring FromUtf8(const std::string& text);

    // %APPDATA%\FileExplorer\settings.json
    static std::wstring ConfigFilePath();

    // 把配置文件所在目录建出来（首次运行时还没有）
    static bool EnsureDirectory(const std::wstring& filePath);

    std::vector<PinnedItem> m_pinnedItems;

    // 阶段 10 的窗口状态
    bool          m_loaded         = false;   // 已经读过磁盘了
    WindowState   m_window;
    int           m_paneWidth      = 0;       // 0 = 没记过
    ColumnWidths  m_columns;
    int           m_viewMode       = -1;      // -1 = 没记过
    bool          m_viewModeManual = false;

    // 按位置单独记的视图：位置标识 → FileListView::ViewMode 整数值
    // 只在内存里查，导航时不开销（启动读一次，关闭写一次）
    std::map<std::wstring, int> m_viewByLocation;
    std::wstring  m_lastFolder;
    StartupLocation m_startupLocation = StartupLocation::LastFolder;
    std::wstring  m_customStartupFolder;
    bool          m_backgroundStartup = false;
    bool          m_takeOverWinE = false;
    bool          m_tabsEnabled = true;
    bool          m_singleInstance = true;
    int           m_recycleBranch = 1;   // 需求八：回收站撤销分支（0 自动还原 / 1 跳转回收站），默认 1
    std::vector<TabSessionEntry> m_tabSession;
    int           m_activeTabIndex = 0;
    bool          m_menuIcons      = false;   // 右键菜单是否显示图标（默认关）

    // 显示隐藏文件 / 系统文件（默认都关，和资源管理器的默认一致）
    bool          m_showHiddenFiles = false;
    bool          m_showSystemFiles = false;
    bool          m_shellWindowIntegration = false;   // 实验性：注册成 Shell 窗口

    // 同步状态角标：总开关默认开；各套显示范围（顺序即优先级）
    bool                      m_overlayEnabled = true;
    std::vector<OverlaySet>   m_overlaySets;

    // 快捷方式箭头：默认开；关闭时不叠箭头，等价现状
    bool                      m_showShortcutArrow = true;

    // 地址栏运行命令 / 打开网址：默认开；关闭时只按目录导航，等价现状
    bool                      m_addressBarRunEnabled = true;

    // 缩略图：默认开；关闭时各档位一律显示普通图标，等价现状
    bool                      m_showThumbnails = true;

    // 列表分组依据：默认不分组；全局一份，重启记住
    GroupBy                   m_groupBy = GroupBy::None;

    // 位置显示默认表：每条一个位置的 视图/排序/分组/固定 开关（见 DisplayDefault）
    std::vector<DisplayDefault> m_displayDefaults;

    // 补齐内置条目（全局 / 此电脑 / 控制面板 / 下载 / 回收站），缺哪条补哪条
    void EnsureBuiltinDisplayDefaults();

    // 「打开方式」账本（按扩展名分组）
    std::vector<OpenWithEntry> m_openWith;

    // 一键恢复-清除模式：置位后 Save() 不再写盘（见 DiscardOnExit）
    bool m_discardOnExit = false;
};

} // namespace core
