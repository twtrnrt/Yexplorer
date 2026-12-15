// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/shell/ShellIcon.h
//
// 系统图标缓存。
//
// 【为什么这样做才快】
//   资源管理器显示图标并不慢，慢的是缩略图。图标走的是系统图标缓存。
//   这里做两件事保证速度：
//     1. 直接用系统图像列表（SHGetImageList），不自己构造图标
//     2. 文件图标按「扩展名」缓存，同一个扩展名只查一次；
//        查询时用 SHGFI_USEFILEATTRIBUTES，不实际访问文件，
//        只按扩展名从系统图标表里取，耗时在微秒级
//
//   结果：一万个文件也不会因为取图标而卡。代价是「同一扩展名的文件共用一个图标」，
//   和资源管理器默认行为一致（资源管理器也是按扩展名给图标）。
// ============================================================================

#pragma once

#include <windows.h>
#include <commctrl.h>       // HIMAGELIST 定义
#include <shellapi.h>       // SHGetFileInfoW / SHFILEINFOW / SHGFI_* 标志
#include <commoncontrols.h> // IImageList / SHGetImageList
#include <wil/com.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <map>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "IconDiskCache.h"  // 磁盘成品缓存（exe/lnk 这类图标的落盘层）

namespace shell
{

// 后台线程取好图标后，往界面窗口发的通知消息（wParam/lParam 都不用，数据在 IconCache 里）
inline constexpr UINT kMessageIconReady = WM_APP + 301;

// 图标缓存
class IconCache
{
public:
    IconCache();
    ~IconCache();

    IconCache(const IconCache&) = delete;
    IconCache& operator=(const IconCache&) = delete;

    // ------------------------------------------------------------------
    // 初始化：拿系统小图标图像列表
    // 返回 false 表示初始化失败（此时界面仍可用，只是没有图标）
    // ------------------------------------------------------------------
    bool Initialize();

    // ------------------------------------------------------------------
    // 图标尺寸
    //
    //   Small  —— 16px，详细信息/列表/小图标视图、左栏导航都用这个
    //   Medium —— 32px，「打开方式」设置窗口、添加程序窗口的列表用（图标清楚又不占地方）
    //   Large  —— 48px，只有「大图标」视图用
    //
    // 三个尺寸都是系统现成的图像列表（SHIL_SMALL / SHIL_LARGE / SHIL_EXTRALARGE），
    // 我们只是引用它们、并不自己画图标，所以三条列表的内存都不额外占。
    //
    // 【索引为什么能通用】SHGetFileInfo 带 SHGFI_LARGEICON 拿回来的索引，
    // 在 SHIL_LARGE(32) 和 SHIL_EXTRALARGE(48) 两套列表里指的是同一个图标，
    // 所以 Medium 和 Large 共用同一份查询结果与缓存，不用各查一遍。
    // ------------------------------------------------------------------
    enum class IconSize
    {
        Small,
        Medium,
        Large,
        Extra96,    // 2.4 新增：96px 档（菜单不显示，Ctrl+滚轮切换）
        Extra128,   // 2.4 新增：128px 档
        Extra256    // 2.4 新增：256px 档
    };

    // 各档位对应的图标边长（像素）。缓存 key、图像列表尺寸、占位图标都按它走。
    static int SideOf(IconSize size);

    // 系统图标图像列表句柄（可直接塞给 ListView_SetImageList）
    HIMAGELIST ImageList(IconSize size = IconSize::Small) const
    {
        return TargetImageList(size);
    }

    // 统一的文件夹图标索引（导航栏「快速访问」这类分组标题用）
    int FolderIconIndex(IconSize size = IconSize::Small) const
    {
        if (size == IconSize::Large || size == IconSize::Extra96 ||
            size == IconSize::Extra128 || size == IconSize::Extra256)
        {
            return m_largeFolderIconIndex;
        }
        return (size == IconSize::Medium) ? m_largeFolderIconIndex : m_folderIconIndex;
    }

    // ------------------------------------------------------------------
    // 取某个条目的图标索引
    //   name     —— 文件/文件夹名称（不是完整路径，只用来取扩展名）
    //   isFolder —— 是否文件夹
    //   size     —— 要小图标还是大图标
    // ------------------------------------------------------------------
    int GetIconIndex(const std::wstring& name, bool isFolder,
                     IconSize size = IconSize::Small);

    // ------------------------------------------------------------------
    // 按「完整路径」取图标（左侧导航栏用）
    //
    // 和上面按扩展名的区别：这里会真的去问系统这个路径是什么图标，
    // 所以桌面、下载、各个硬盘都能拿到各自的正确图标。
    // 只用于导航栏那十几个固定项，一次性查询，不影响列表性能。
    // ------------------------------------------------------------------
    int GetIconIndexByPath(const std::wstring& path, IconSize size = IconSize::Small);

    // ------------------------------------------------------------------
    // 按「完整路径」取图标并缓存（exe / lnk 这类"每个文件有自己的图标"的条目用）
    //
    // 为什么需要它：按扩展名取图标用的是假文件名 + SHGFI_USEFILEATTRIBUTES，
    // 系统不会去读真实文件，所以所有 .exe 只能拿到同一个"通用程序"图标。
    // exe 的图标是打包在 exe 自己文件里的，必须拿真实路径去问系统。
    //
    // 代价：每个条目一次 shell 查询（系统有图标缓存，通常零点几毫秒），
    //       所以只在"可见行需要画图标"时才会调用，并且结果按路径缓存。
    //
    // fileSize / modified —— 文件大小和修改时间（列表枚举时已经有，直接传进来，
    //                       省掉一次属性查询）。带上这两个值才会启用磁盘缓存：
    //                       文件被替换（大小或时间变了）时 key 自动变，图标跟着更新。
    // ------------------------------------------------------------------
    int GetIconIndexByFullPath(const std::wstring& path, IconSize size = IconSize::Small,
                               unsigned long long fileSize = 0,
                               FILETIME modified = {});

    // ------------------------------------------------------------------
    // 异步版：只用于 exe/lnk 这类"要读文件"的项
    //
    //   内存表/磁盘命中 → 立即返回索引（>=0），和同步版一样快；
    //   没命中      → 把提取任务丢给后台线程，返回 -1
    //
    // 返回 -1 时调用方用 PlaceholderIndex() 顶住格子（全透明，屏幕上不显示图案），
    // 后台取到后会发 kMessageIconReady，界面重画即可拿到真图标。
    // ------------------------------------------------------------------
    int GetIconIndexAsync(const std::wstring& path, unsigned long long fileSize,
                          FILETIME modified, IconSize size = IconSize::Small);

    // ------------------------------------------------------------------
    // 大档（96/128/256）普通关联类图标：按扩展名共享缓存（方案甲）
    //
    // 和按路径的 GetIconIndexAsync 区别：同后缀的关联图标长得一样，缓存按扩展名存一份，
    // 目录里所有该后缀文件共用同一个自建列表槽位。
    //   name              —— 文件名（只用来取扩展名）
    //   representativePath —— 同后缀的真实文件路径，仅作后台工厂提取的"代表"，不进缓存键
    // 返回口径同 GetIconIndexAsync：>=0 命中，-1 排队中先用占位，0 取不到。
    // ------------------------------------------------------------------
    int GetExtraExtensionIconAsync(const std::wstring& name,
                                   const std::wstring& representativePath, IconSize size);

    // ------------------------------------------------------------------
    // 异步取「虚拟命名空间项」的大档图标（96/128/256）
    //
    // 背景：虚拟项手里有绝对 PIDL，但大档列表是程序自建的，不能把系统图像列表
    // 的槽位号塞进去（两套编号对不上会串成别人的图标）。这里把 PIDL 交后台，
    // 由工厂按请求边长取位图、追加进自建大列表，返回自建槽位索引。
    //   parsingName 仅用于拼缓存 key 和兜底解析；建对象优先用 pidl。
    // 返回口径同 GetIconIndexAsync：>=0 命中，-1 排队中先用占位，0 取不到。
    // ------------------------------------------------------------------
    int GetIconIndexAsyncByPidl(const std::vector<unsigned char>& pidl,
                                const std::wstring& parsingName, IconSize size);

    // ------------------------------------------------------------------
    // 异步取「缩略图」索引（2.4 新增）
    //
    // 只对注册成可出缩略图的位图格式调用（格式表见 ShellIcon.cpp 匿名命名空间）。
    //   命中内存 / 磁盘缓存 → 立即返回索引（>=0）
    //   没命中             → 排队给后台线程，返回 -1（调用方先用占位顶住）
    //   确定取不到（负缓存 / 提取失败）→ 返回 0，调用方回退普通图标管线
    // ------------------------------------------------------------------
    int GetThumbnailIndexAsync(const std::wstring& path, unsigned long long fileSize,
                               FILETIME modified, IconSize size);

    // ------------------------------------------------------------------
    // 刷新目录前调用：清掉该目录下「缩略图」的负缓存（内存表 + 磁盘 negative 文件）。
    //
    // 早先批量加载时偶发失败会被永久记成负缓存、不再重试；文件就绪后刷新一次，
    // 清掉这些标记，让文件重新排队提取。已成功的成品缩略图保留不动；图标负缓存不动。
    // ------------------------------------------------------------------
    void ClearThumbnailNegativeUnderPath(const std::wstring& dir);

    // 全透明占位图标的索引（保留图标位，文字不会因为没图标而左移）
    int PlaceholderIndex(IconSize size = IconSize::Small) const;

    // 大档（96/128/256）后台取不到图时的自建兜底槽：文件夹给默认文件夹图，其余给默认信封图；
    // 预填失败再回退透明占位。只服务自建大档，绝不返回系统列表槽位号。
    int FallbackExtraIndex(bool isFolder, IconSize size) const;

    // 取该文件名当前关联的默认程序 ProgId（进缓存键，换默认程序后旧缓存自然失效）。
    // 走系统关联接口沿完整链解析；内嵌图标类 / 接口解析不到时返回空串；
    // 结果按扩展名记内存表，刷新目录时清空重读。
    std::wstring AssociationProgId(const std::wstring& name);

    // 清空关联 ProgId 内存表：刷新目录时调用，重枚举重读当前默认程序关联。
    void ClearAssociationCache();

    // 这个文件名是不是可出缩略图的位图格式（第一轮：jpg/png/bmp/gif/webp/tiff）。
    // 纯扩展名判定，零磁盘查询；后续加格式只扩 ShellIcon.cpp 里的表。
    static bool IsThumbnailable(const std::wstring& name);

    // ----------------------------------------------------------------------
    // 扩展名分组：这个后缀的图该「逐文件」还是「按扩展名共享一张」
    //
    // 为什么不查注册表、不维护清单：声明不等于事实。
    //   装了 WPS 的机器上 .pdf 注册了「预览处理器」但没注册缩略图处理器；
    //   装了 CorelDRAW 的机器上 .cdr 的图标是按文件内容画的，每个文件都不一样。
    // 这两种情况在注册表层面看起来一样，靠声明判断必然判错。
    //
    // 所以这里的判据只有「实际取到的图」：
    //   ① 该后缀有文件成功出过缩略图  → 逐文件（最硬的证据）
    //   ② 该后缀的逐文件图标出现两种不同像素 → 逐文件（图标随内容变）
    //   ③ 连取 3 个样本像素完全一样 → 共享一张
    // 判定结果落在 %LOCALAPPDATA%\FileExplorer\iconclass.txt，一行一个后缀，可手改。
    // ----------------------------------------------------------------------
    enum class ExtIconClass
    {
        Unknown,   // 还没定论：先按逐文件试，本次运行连失败 3 次就改按共享
        PerFile,   // 逐文件（能出内容图，或图标随内容变）
        Shared     // 按扩展名共享一张
    };

    // 这个文件当前该走哪条路（UI 线程调用；内部会解析关联 ProgId）
    ExtIconClass ClassOf(const std::wstring& name);

    // 这个文件当前要不要「逐文件」取图：
    //   图片永远 true；判成 PerFile 的 true；判成 Shared 的 false；
    //   Unknown 时只要本次运行该后缀缩略图还没连失败 3 次就 true（失败账只存内存，重启重试）。
    bool WantsPerFileImage(const std::wstring& name);

    // 判定文件路径（%LOCALAPPDATA%\FileExplorer\iconclass.txt），供诊断/清理用
    static std::wstring ClassFilePath();

    // 图标是否内嵌在文件自身（exe/lnk/ico/scr/cpl/url/msi/appref-ms），不依赖扩展名关联程序。
    // 这类图标不进「按关联程序」的缓存键；判断表只此一份，列表分流与图标缓存共用。
    static bool IsEmbeddedIconExtension(const std::wstring& name);

    // 后台取好图标后往哪个窗口发通知（列表控件创建时设置）
    void SetNotifyWindow(HWND window) { m_notifyWindow = window; }

    // 界面线程收到 kMessageIconReady 后调用：把后台结果塞进图像列表
    // 返回 true 表示有新图标进来，调用方重画即可
    bool ConsumeReadyIcons();

    // ------------------------------------------------------------------
    // 按「绝对 PIDL」取图标
    //
    // 为什么需要它：控制面板里那些项（「字体」「恢复」「程序和功能」…）的
    // 解析名是 `::{26EE0668-…}\0\显示名` 这种形式，Shell 根本解析不回 PIDL
    // （实测 SHParseDisplayName 一律失败），所以按字符串取图标必然拿到 0，
    // 结果就是这些项全都显示成空白。枚举时我们手里已经有每项的绝对 PIDL，
    // 直接拿它问系统就准了。
    // ------------------------------------------------------------------
    int GetIconIndexByPidl(const std::vector<unsigned char>& pidl, IconSize size = IconSize::Small);

    // ------------------------------------------------------------------
    // 取「半透明版」图标索引（被剪切的项目要看起来淡一点，和资源管理器一致）
    //
    // 做法：把原图标按 50% 透明度重画一份，追加进同一个图像列表，返回新索引。
    // 同一个原索引只生成一次，之后走缓存。
    // 生成失败时返回原始索引（宁可不变淡，也不能显示不出来）
    // ------------------------------------------------------------------
    int GetDimmedIconIndex(int originalIndex, IconSize size = IconSize::Small);

    // ------------------------------------------------------------------
    // 取「主图标 + overlay 小角标」合成后的图标索引。
    //
    // overlay 角标贴在主图标左下角，边长约为主图标 1/4（对齐原生经验值）。
    // overlay 传 nullptr 时原样返回 baseIndex。合成结果按「主索引 + overlay 图标」
    // 组合缓存，不重复合成；失败返回原始索引。
    // ------------------------------------------------------------------
    int GetCompositeIconIndex(int baseIndex, HICON overlay, IconSize size = IconSize::Small);

    // ------------------------------------------------------------------
    // 取「快捷方式箭头」小角标（系统自带的那个左下角箭头）。
    //
    // 懒加载：第一次调用时向系统查询快捷方式 overlay 在系统图像列表里的槽位，
    // 按尺寸各取一份 HICON 缓存；取不到返回 nullptr（调用方不叠加即可）。
    // 只在「设置里开启快捷方式箭头」且条目是 .lnk/.url 时才会被调到。
    // ------------------------------------------------------------------
    HICON ArrowOverlay(IconSize size = IconSize::Small);

private:
    // ---- 后台取图标 ----

    // 一条提取任务：只带纯数据（key、路径、边长），不带任何 COM 指针
    struct IconTask
    {
        std::wstring key;
        std::wstring path;
        IconSize     size = IconSize::Small;
        bool         isThumbnail = false;   // true=缩略图位图任务；false=图标 HICON 任务
        // 绝对 PIDL 字节：纯虚拟项（控制面板子项、此电脑等）解析名回不去 Shell，
        // 后台必须靠它建 IShellItem；物理文件/文件夹留空，按 path 解析即可。
        std::vector<unsigned char> pidl;
        // true=虚拟项图标只存内存、不写磁盘缓存（没有大小/修改时间可做失效 key）。
        bool         noDisk = false;
        // true=按扩展名共享的普通关联类图标：提取结果挂扩展名 key，回插进扩展名内存表，
        // 而不是按路径进路径表。代表路径仅用于后台提取，不进 key。
        bool         extShared = false;
        // true=「文件类型图标」任务：不读代表文件本身，只按扩展名问系统要该类型的标准图标
        // （cdr 的绿色图标、pdf 的 PDF 图标这类），再缩放到目标边长。
        // 缩略图没到货前顶格子用，保证不会显示成"某个同后缀文件的缩略图"。
        bool         typeIcon = false;
    };

    // 后台取好的结果，交给界面线程处理（界面线程负责塞图像列表）
    struct IconReady
    {
        std::wstring      key;
        IconSize          size = IconSize::Small;
        bool              negative = false;
        bool              isThumbnail = false;
        // 对应任务的 extShared：回插时决定进扩展名共享表还是路径表
        bool              extShared = false;
        int               width  = 0;
        int               height = 0;
        std::vector<BYTE> pixels;
    };

    void EnsureWorkerStarted();
    void StopWorker();
    void WorkerMain();

    // ---- 扩展名分组（见 public 里 ExtIconClass 的说明）----

    // 一条扩展名的分组记录。samples/distinct/firstHash 只在本次运行里累积，
    // 落盘只落最终判定（cls + progId），这样手改文件就能直接覆盖结论。
    struct ExtClassEntry
    {
        ExtIconClass       cls      = ExtIconClass::Unknown;
        std::wstring       progId;                       // 判定时该后缀的关联程序
        int                samples  = 0;                 // 成功取到的图标样本数
        int                fails    = 0;                 // 提取失败的次数（一个都没成功时用来收手）
        int                distinct = 0;                 // 出现过几种不同像素
        unsigned long long firstHash = 0;                // 第一个样本的像素哈希
        bool               thumbnailOk = false;          // 是否成功出过缩略图
    };

    // 后台线程调用：记一个图标样本（像素哈希）进来，够证据就改判定
    void RecordIconSample(const std::wstring& extension, unsigned long long pixelHash);

    // 后台线程调用：这个后缀又有一个文件取图失败了。
    // 一个样本都没成功过、连续失败 3 次 → 收手，按共享走（别让整个目录反复白跑）。
    void RecordIconFailure(const std::wstring& extension);

    // 后台线程调用：该后缀成功出过一张缩略图 —— 最强的证据，直接判逐文件
    void RecordThumbnailSuccess(const std::wstring& extension);

    // 后台线程调用：该后缀又有一个文件的缩略图没取到。
    // 只在"这个后缀从来没成功出过缩略图"时累计；本次运行累计 3 次就暂停为它排队，
    // 免得没装处理器的机器上每次进目录都把同一个后缀的每个文件白跑一遍。
    // 只存内存、不落盘：重启程序自动重新给机会，换台有处理器的机器照样能出图。
    void RecordThumbnailFailure(const std::wstring& extension);

    // 后台线程调用：这个后缀在本次运行里是不是已经放弃取缩略图了。
    // 用来在任务出队后、真去调工厂之前拦一道（首次进目录时整批任务同时排队，
    // 排队那一刻失败账还是 0，等它们排到队头才发现没处理器，会白跑几十次）。
    bool ThumbnailGivenUp(const std::wstring& extension);

    // 判定表：读一次（懒加载）、有结论变化时整体重写
    void LoadClassesIfNeeded();
    void SaveClasses();

    // 取像素哈希（后台线程用，纯计算）
    static unsigned long long HashPixels(const std::vector<BYTE>& pixels);

    // 在后台线程里真正去系统取图标，并转成 32 位像素
    bool ExtractTaskIcon(const IconTask& task, std::vector<BYTE>& pixels,
                         int& width, int& height);

    // 后台经 IShellItemImageFactory 取图：thumbnail=true 取内容缩略图，false 取普通图标
    bool ExtractTaskImage(const IconTask& task, bool thumbnail,
                          std::vector<BYTE>& pixels, int& width, int& height);

    // 在后台线程里取缩略图位图（IShellItemImageFactory），转成 32 位 BGRA 像素
    bool ExtractTaskThumbnail(const IconTask& task, std::vector<BYTE>& pixels,
                              int& width, int& height);

    // 工厂提取失败后的 WIC 自解码兜底：绕过 Shell 缩略图处理器，直接用 WIC 读
    // 文件流解码（云占位重解析替身走不通处理器链路时靠这一级），等比贴进方形透明画布。
    bool ExtractTaskImageWic(const IconTask& task, std::vector<BYTE>& pixels,
                             int& width, int& height);

    // 「文件类型图标」提取：不碰代表文件，只按扩展名问系统要该类型的标准图标，
    // 取当前系统能给的最大尺寸（Jumbo 256 → 48），再缩放到目标边长贴进方形透明画布。
    // 用途：大档缩略图没到货前顶格子，绝不能显示成"某个同后缀文件的缩略图"。
    bool ExtractTypeIcon(const IconTask& task, std::vector<BYTE>& pixels,
                         int& width, int& height);

    // 组装缩略图缓存 key：路径 + 大小 + 修改时间 + 边长 + 版本
    std::wstring BuildThumbKey(const std::wstring& path, IconSize size,
                               unsigned long long fileSize, const FILETIME& modified) const;

    // ---- 磁盘缓存（只服务 exe/lnk 这类"必须读文件"的图标）----

    // 统一小写：缓存 key 里的路径必须大小写无关（同一个文件不应存两份）
    static std::wstring Lowercase(std::wstring text);

    // 组装缓存 key：路径 + 文件大小 + 修改时间 + 边长 + 版本
    std::wstring BuildDiskKey(const std::wstring& path, IconSize size,
                              unsigned long long fileSize, const FILETIME& modified,
                              const std::wstring& assocProgId) const;

    // 组装「大档按扩展名共享」的图标 key：扩展名 + 边长 + 版本 + 关联标识（不带路径/大小/时间）
    std::wstring BuildExtKey(const std::wstring& extension, IconSize size,
                              const std::wstring& assocProgId) const;

    // 组装虚拟命名空间项的图标 key：解析名优先，取不到用 PIDL 字节哈希；只带边长。
    std::wstring BuildNsKey(const std::wstring& parsingName,
                            const std::vector<unsigned char>& pidl, IconSize size) const;

    // 该尺寸的图标往哪张图像列表里追加
    HIMAGELIST TargetImageList(IconSize size) const;

    // 初始化时往一张自建大列表预填默认信封文件图、默认文件夹图，槽位记到对应字段；
    // 系统大列表取不到时两槽留 -1（由 FallbackExtraIndex 回退透明占位）。
    void AddFallbackIcons(HIMAGELIST list, IconSize size);

    // 从磁盘读一条并塞进图像列表：
    //   返回 -1 表示没命中（调用方去问系统），-2 表示负缓存（确定取不到），>=0 是索引
    int LoadIconFromDisk(const std::wstring& key, IconSize size);

    // 缩略图版本：从 thumbs 缓存读一条塞进对应档列表，返回口径同上
    int LoadThumbFromDisk(const std::wstring& key, IconSize size);

    // 把刚挖出来的图标转成像素存盘（失败只影响下次还得重取）
    void SaveIconToDisk(const std::wstring& key, HICON icon);

    // 从名称里提取扩展名（小写，含点号，如 ".dll"；没有扩展名返回空串）
    static std::wstring ExtractExtension(const std::wstring& name);

    // 把图标做成 50% 透明的版本；失败返回 nullptr
    HICON CreateDimmedIcon(HICON source, int size);

    // 把主图标与 overlay 小角标合成一张图；失败返回 nullptr
    HICON CreateCompositeIcon(HICON base, HICON overlay, int size);

    // 向系统查询快捷方式箭头 overlay 在系统图像列表里的槽位号；取不到返回 -1
    int QueryShortcutOverlayIndex(bool large);

private:
    wil::com_ptr<IImageList> m_systemImageList;       // 系统小图标图像列表（16px）
    wil::com_ptr<IImageList> m_mediumSystemImageList; // 系统中图标图像列表（32px）
    wil::com_ptr<IImageList> m_largeSystemImageList;  // 系统大图标图像列表（48px）
    HIMAGELIST               m_hImageList        = nullptr;
    HIMAGELIST               m_hMediumImageList  = nullptr;
    HIMAGELIST               m_hLargeImageList   = nullptr;
    HIMAGELIST               m_hList96           = nullptr;  // 2.4：自建 96px 列表
    HIMAGELIST               m_hList128         = nullptr;  // 2.4：自建 128px 列表
    HIMAGELIST               m_hJumboList       = nullptr;  // 2.4：自建 256px 列表

    // 缓存分两套：小图标一套、大图标一套（两种尺寸的索引彼此不通用）
    std::unordered_map<std::wstring, int> m_extensionIconCache;       // 扩展名 → 小图标索引
    std::unordered_map<std::wstring, int> m_largeExtensionIconCache;  // 扩展名 → 大图标索引
    std::unordered_map<std::wstring, int> m_pathIconCache;            // 完整路径 → 小图标索引
    std::unordered_map<std::wstring, int> m_mediumPathIconCache;      // 完整路径 → 中图标索引（和大小图标分开）
    std::unordered_map<std::wstring, int> m_largePathIconCache;       // 完整路径 → 大图标索引

    // 扩展名 → 当前关联 ProgId（空串表示读不到 / 内嵌图标类）。只在本次运行内缓存，
    // 刷新目录时整体清空重读；换默认程序后配合新缓存键让旧图标缓存自然失效。
    std::unordered_map<std::wstring, std::wstring> m_assocProgIdCache;

    // 扩展名分组表（后台线程写、界面线程读，都要持锁）
    std::unordered_map<std::wstring, ExtClassEntry> m_extClasses;
    std::mutex                                      m_extClassMutex;
    bool                                            m_extClassesLoaded = false;
    bool                                            m_extClassesDirty  = false;

    // 磁盘缓存：key（路径+大小+时间+边长）→ 图像列表索引
    // 这个索引是本进程追加进图像列表时拿到的，重启后失效，所以内存表只活在本次运行
    std::map<std::wstring, int>                m_diskIndexCache;
    // 大档按扩展名共享表：ext key → 自建列表槽位。和按路径的 m_diskIndexCache 分开存，
    // 同后缀所有文件共用一个槽位；索引同样只在本次运行有效。
    std::map<std::wstring, int>                m_extraExtIndexCache;

    // 共享键的失败计数（只在本次运行内有效，永不落盘）：
    // 试够 3 次才放弃，避免一个坏文件把整个后缀拖成白纸。
    std::unordered_map<std::wstring, int>      m_extKeyFailCount;

    // 缩略图失败计数（按后缀，只在本次运行内有效，永不落盘）：
    // 某后缀从来没成功出过缩略图、又连失败 3 次 → 本次运行不再为它排队，
    // 免得没装处理器的机器上每次进目录都把每个文件白跑一遍。持 m_extClassMutex。
    std::unordered_map<std::wstring, int>      m_thumbFailCount;
    std::unordered_set<std::wstring>           m_diskNegativeKeys;    // 确认取不到的 key，不再重试
    std::unique_ptr<IconDiskCache>             m_diskCache;

    // 缩略图磁盘成品缓存（thumbs 目录，200MB 预算）；和图标缓存分开算账
    std::unique_ptr<IconDiskCache>             m_thumbDiskCache;
    std::map<std::wstring, int>                m_thumbIndexCache;     // 缩略图 key → 本进程列表索引
    std::unordered_set<std::wstring>           m_thumbNegativeKeys;  // 确定取不到缩略图的 key

    // 诊断：真正去系统"挖图标"的次数和合计耗时（验证磁盘缓存的收益靠它们）
    // 后台线程也会累加，所以用原子变量
    std::atomic<long long> m_extractCount{0};
    std::atomic<long long> m_extractTotalMs{0};

    // ---- 后台线程 ----
    std::thread                       m_worker;
    std::mutex                        m_workerMutex;
    std::condition_variable           m_workerSignal;
    std::deque<IconTask>              m_taskQueue;      // 待提取队列
    std::unordered_set<std::wstring>  m_pendingKeys;    // 已在队列里的 key，避免重复排队
    bool                              m_workerStop = false;
    HWND                              m_notifyWindow = nullptr;

    // 后台取好、等界面线程处理的图标
    std::mutex                       m_readyMutex;
    std::vector<IconReady>           m_readyIcons;

    // 全透明占位图标（16 / 48 / 96 / 128 / 256）的索引
    int m_placeholderSmall = -1;
    int m_placeholderLarge = -1;
    int m_placeholder96     = -1;
    int m_placeholder128   = -1;
    int m_placeholder256    = -1;

    // 大档自建列表预填的兜底图标槽：后台取不到图时，文件给默认信封、文件夹给默认文件夹。
    // 每张自建列表各存一份（编号是自建体系内的，不与系统列表槽位混用）；-1 表示预填失败，回退透明占位。
    int m_defaultFile96   = -1;  int m_defaultFolder96   = -1;
    int m_defaultFile128  = -1;  int m_defaultFolder128  = -1;
    int m_defaultFile256  = -1;  int m_defaultFolder256  = -1;

    // 快捷方式箭头 overlay（16 / 48 各一份，懒加载；nullptr 表示还没取到）
    HICON m_arrowSmall  = nullptr;
    HICON m_arrowLarge  = nullptr;
    // 箭头在系统图像列表里的槽位号（-1 表示还没查过 / 取不到）
    int   m_arrowIndexSmall = -1;
    int   m_arrowIndexLarge  = -1;

    // 后台线程自己的系统图像列表：COM 对象不能跨线程用，线程里自己拿一份
    IImageList* m_workerSmallList = nullptr;
    IImageList* m_workerLargeList = nullptr;
    // Jumbo（256×256）系统列表：取"文件类型图标"时优先用它，能拿到高分辨率原图，
    // 缩到 96/128 也清晰；拿不到再退回 48。只在后台线程用。
    IImageList* m_workerJumboList = nullptr;
    std::unordered_map<int, int>          m_dimmedIconCache;          // 小图标(16)原索引 → 半透明索引
    std::unordered_map<int, int>          m_largeDimmedIconCache;     // 中/大(32/48，系统列表)原索引 → 半透明索引
    // 96/128/256 三档是程序自建列表，槽位编号各自独立，淡化副本必须分档缓存，不能共用一套
    std::unordered_map<int, int>          m_dimmed96;                 // 自建 96 列表：原索引 → 半透明索引
    std::unordered_map<int, int>          m_dimmed128;               // 自建 128 列表：原索引 → 半透明索引
    std::unordered_map<int, int>          m_dimmed256;                // 自建 256 列表：原索引 → 半透明索引
    std::map<std::pair<int, const void*>, int> m_overlayCompositeCache;      // 小(16)：(主索引, overlay) → 合成索引
    std::map<std::pair<int, const void*>, int> m_largeOverlayCompositeCache; // 32/48 系统列表：同上
    // 96/128/256 三档是程序自建列表，槽位编号各自独立，合成结果必须分档缓存，不能共用一本（跨档同号会串成别档的图）
    std::map<std::pair<int, const void*>, int> m_comp96;    // 自建 96 列表：(主索引, overlay) → 合成索引
    std::map<std::pair<int, const void*>, int> m_comp128;  // 自建 128 列表：同上
    std::map<std::pair<int, const void*>, int> m_comp256;  // 自建 256 列表：同上

    int  m_folderIconIndex      = 0;   // 文件夹统一小图标
    int  m_largeFolderIconIndex = 0;   // 文件夹统一大图标
    bool m_initialized          = false;
};

} // namespace shell
