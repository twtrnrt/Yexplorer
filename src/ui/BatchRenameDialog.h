// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/ui/BatchRenameDialog.h
//
// 「批量重命名」窗口（选中多个文件/文件夹后右键进来）。
//
// 【界面结构】
//   上半部分：预览列表（原名 → 新名 → 状态），规则改一下列表立刻重算；
//   中间参数区，三行：
//       行1  前缀 / 后缀 / 扩展名（不修改·修改 + 值）/ 大小写
//       行2  查找（右边一个「普通 / 正则」按钮，点开弹菜单选查找方式）/ 替换为 /
//            ☐含扩展名 / ☐区分大小写
//       行3  ☐加序号 + 起始 / 步长 / 位数 / 位置 / 分隔符
//   底部一条：左边排序 + ☐倒序，中间「共 N 项 · 会改动 M 项」，右边 取消 / 清空 / 保存 / 应用。
//
// 【风格】
//   和「设置」「打开方式」两个窗口一套：白底无边框客户区，只有系统控件
//   （编辑框、复选框、下拉框、列表）用原生的，按钮自己画。
//
// 【现状】
//   规则、预览、校验、模板保存、两段式改名、回滚都已经接上：
//     · 规则全部就位，任何改动都会即时算出新名字并刷到右边；
//     · 状态列会标出"未改动 / 已修改 / 冲突（重名、非法字符、空名）"；
//     · 点「应用」会真正改名，整批记进撤销栈（Ctrl+Z 不响应，走右键菜单撤）。
// ============================================================================

#pragma once

#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

#include "ui/BatchRenameRules.h"
#include "ui/CustomWindow.h"

// ----------------------------------------------------------------------------
// 一条待改名的项
// ----------------------------------------------------------------------------
struct BatchRenameItem
{
    std::wstring path;        // 完整路径（改名前）
    std::wstring name;        // 原文件名（含扩展名）
    bool         isFolder = false;
    uint64_t     size     = 0;   // 文件大小（排序用）
    FILETIME     modified = {};  // 修改时间（排序用）
};

// ----------------------------------------------------------------------------
// 应用后回传的一条结果
// ----------------------------------------------------------------------------
struct BatchRenameResult
{
    std::wstring oldPath;
    std::wstring newName;   // 只含文件名，不含目录
};

// ----------------------------------------------------------------------------
// 一套可保存的规则（"模板"）
//
// 规则字段全在 RenameRules 里（和界面上的控件一一对应），模板只是多存一个槽名字。
// 用继承而不是把字段再抄一遍，是为了保证"算名字用的规则"和"存模板用的规则"
// 永远是同一份字段，不会改漏一边。
// ----------------------------------------------------------------------------
struct RenameTemplate : RenameRules
{
    std::wstring name;          // 模板槽的名字（空 = 这个槽没用过）
};

class BatchRenameDialog : public CustomWindow
{
public:
    BatchRenameDialog() = default;
    ~BatchRenameDialog();

    BatchRenameDialog(const BatchRenameDialog&) = delete;
    BatchRenameDialog& operator=(const BatchRenameDialog&) = delete;

    // 以模态方式打开。
    // paths：要改名的项的完整路径（调用方保证至少 2 项、且都是文件系统路径）
    // 返回 true 表示整批都改成功了，results 里**只**含真正改过名的项（原名 + 新名字）；
    // 返回 false 表示取消 / 中途失败。
    //
    // 注意：这里刻意不包含"名字没变"的行，也不包含"跳过异常"时被跳过的行 ——
    // 调用方拿这份结果去更新列表、写日志、记撤销，多一项都会对不上真实磁盘状态。
    bool ShowModal(HWND owner, const std::vector<std::wstring>& paths,
                   std::vector<BatchRenameResult>& results);

private:
    LRESULT HandleMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) override;

    // 正在改名编辑时 ESC 由编辑框自己用来取消编辑，不触发关窗；其余时候 ESC 关窗
    bool EscHandledLocally() const override { return m_editRow >= 0; }

    static bool EnsureClassRegistered();

    bool CreateDialogWindow();
    void Layout();
    void CreateControls();

    // 整窗背景 + 标题 + 分隔线 + 底部按钮
    void Draw(HDC dc);
    void DrawButton(HDC dc, const RECT& rect, const wchar_t* text, bool hot, bool pressed,
                    bool primary, bool enabled = true);
    void DrawTemplateSlot(HDC dc, const RECT& rect, int index);

    // 按当前规则算一遍新名字，并刷新右侧列表与底部统计。
    // 这里只算名字（纯内存），不碰磁盘；磁盘那一部分交给 30ms 防抖定时器。
    void Recalculate();

    // 真正的那一次重算。scanDisk 为 true 时才去问磁盘
    // （目标名是不是已经被别人占了），由防抖定时器或者「应用」前的复检触发。
    void RecalculateNow(bool scanDisk);

    // 挂了 30ms 防抖：用户停手之后再去扫一遍磁盘（占用 / 权限 / 目标名冲突）
    void ScheduleDiskScan();

    // 查每一项"现在能不能改名"：还在不在、有没有权限、是不是正被别的程序用着。
    // 这个跟规则无关（只看源文件），打开窗口、防抖到点、点应用前各扫一次。
    void ScanSourceStates();

    // 预览列表：填充所有行
    void FillPreviewList();

    // 状态文字与颜色（0 正常、1 已修改、2 冲突）
    struct PreviewRow
    {
        size_t       itemIndex = 0;   // 对应 m_items 里的下标（列表按排序显示，和这个不是一回事）
        std::wstring oldName;
        std::wstring newName;
        int          state = 0;       // 0 未改动 / 1 已修改 / 2 冲突
        std::wstring stateText;
    };

    // 把规则控件收成一份 RenameRules（只收一次），再重算 rows。
    // 新名字由 BatchRenameRules.h 里的纯函数 ComputeNewName 逐项算。
    void BuildPreviewRows(bool scanDisk);

    // ---- 手工就地改名（双击「新文件名」列）----
    //
    // m_manualEdited / m_manualName 都按 itemIndex（文件固定身份）存，不按显示行号，
    // 拖拽排序后不会错位。手工改过的行在规则重算时优先保留手工名，直到用户在
    // 覆盖确认框里点「确定」同意被规则覆盖。
    bool HasManualEdit() const;                       // 有没有手工改过的行
    void ClearManualEdits();                          // 清空手工标记与手工名（确认覆盖后调用）
    bool ConfirmManualOverwrite();                    // 有手工行时弹覆盖确认框；true=继续覆盖，false=取消返回
    bool ConfirmDiscardManualEdit();                  // 关窗前问是否放弃手工改名；true=放弃并退出，false=取消留下
    void RollbackToLastRules();                       // 取消覆盖：把控件回填到上次生效的规则快照
    void BeginNameEdit(int row);                      // 双击新名列：打开浮动输入框
    void CommitNameEdit();                            // 确认提交手工改名
    void NavigateEdit(int delta);                      // 编辑框内导航：+1 下一行 / -1 上一行（先提交当前）
    void CancelNameEdit();                             // 放弃本次编辑
    void CloseNameEdit();                              // 兜底销毁输入框（滚动 / 切模板 / 关窗时调用）
    static LRESULT CALLBACK NameEditProc(HWND, UINT, WPARAM, LPARAM); // 输入框子类过程

    // ---- 落盘改名（点「应用」之后真正做的事）----

    // 点「应用」：先复检一遍 → 有问题就弹窗说清楚（不动文件）→ 没问题就去改
    void OnApplyClick();

    // 收集所有"拦路"的问题（重名 / 已存在同名 / 非法字符 / 可能被占用 / 正则写错 …）。
    // 返回 true 表示一项问题都没有，可以放心改。
    bool PreflightIssues(std::vector<std::wstring>& issues);

    // 两段式改名：先把所有项改成同目录下的临时名，再改成目标名；
    // 任何一条失败就把已经动过的倒序改回原名，一个都不留。
    // skipProblemRow 为 true 时，预览表里标红（state==2）的行整行跳过，只改其它行。
    // 成功返回 true；失败返回 false，并把中文原因写进 errorText。
    bool PerformBatchRename(std::wstring& errorText, bool skipProblemRow = false);

    // 居中提示框（MessageBox 会跑到屏幕角落，这里和"模板没保存"那个提醒一样用 TaskDialog）
    void ShowCenteredMessage(const wchar_t* instruction, const std::wstring& content, bool warning);

    // 有异常文件时的三选弹窗：跳过异常继续重命名 / 返回修改 / 取消重命名。
    // 返回值用文件里定义的 kMsgAbnormal* 编号（直接关掉弹窗或按 Esc 当作"返回修改"）。
    int ShowAbnormalChoice(const wchar_t* instruction, const std::wstring& content);

    // 只重画底部那条状态行（统计文字 / 改名进度 / 失败原因都写在这）
    void UpdateStatusLine();

    // 改名过程中把参数控件、四个按钮、列表全部禁掉；结束后按原规则恢复
    void SetRunningUi(bool running);

    // 控件值读取小工具
    std::wstring GetTextOf(HWND control) const;
    int          ComboSelection(HWND control) const;

    void EnableRuleControls();

    // ---- 模板（固定 10 个槽，点一下载入，右键就地改名，改过不许直接应用）----
    static const size_t kTemplateSlotCount = 10;   // 模板槽固定 10 个，一行排满，不增不减

    void LoadTemplatesFromDisk();
    bool SaveTemplatesToDisk() const;    // 写盘成功返回 true（失败时由调用方提示，不再只写日志）
    void EnsureTemplateSlots();                            // 保证 m_templates 正好 10 条
    void CaptureCurrentRules(RenameRules& out) const;      // 把界面上的规则收成一份纯数据（算名字用）
    void CaptureCurrentRules(RenameTemplate& out) const;   // 把界面上的规则收成一份模板（多带槽名）
    void ApplyTemplateToControls(const RenameTemplate& tpl); // 把模板回填到控件
    void ClearAllRules();                                  // 「清空」：规则区全部回默认值

    // 选中的槽改过没有（改过的话「应用」变灰、必须先把「保存」点亮）
    bool HasSlotChanges() const;
    bool ApplyButtonEnabled() const;
    bool SaveCurrentSlot();            // 把规则区当前参数写进高亮的槽，成功返回 true
    bool ConfirmLeaveSlot();           // 切槽/关窗前问一句：true = 可以继续，false = 留在原处

    void OnTemplateSlotClick(int index);    // 左键点槽：高亮 + 载入
    void BeginTemplateRename(int index);    // 右键点槽：在按钮上原地改名
    void UpdateRenameEditLayout();           // 让改名输入框里的字保持在按钮正中间
    void CommitTemplateRename();
    void CancelTemplateRename();

    // ---- 拖动排序（在预览列表里手动排）----
    void BeginListDrag(int itemIndex);
    void UpdateListDrag(int clientY);
    void FinishListDrag();

    // ---- 内置正则写法表 ----
    // 每一条 = 「怎么写」（左列，会被原样填进「查找」）+ 「什么意思」（右列，给人看的），
    // 菜单按两列排版（左列等宽字体、右列中文说明），照用户给的速查表格式。
    // 编号特意留空：1~8 是前几版就有的常用写法（模板文件里存的就是这几个数字，不能改），
    // 20 起是后来照语法速查表补进来的「语法元素」，10 单独留给「自定义正则」。
public:
    struct RegexEntry
    {
        int            id;        // 编号（存进模板 / 菜单里打勾都靠它）
        const wchar_t* pattern;   // 左列：写法
        const wchar_t* desc;      // 右列：说明
        bool           common;    // true = 常用写法组，false = 语法元素组
    };

    static size_t RegexEntryCount();
    static const RegexEntry* FindRegexEntry(int id);   // 按编号找一条，找不到返回 nullptr

private:
    void DrawRegexMenuItem(DRAWITEMSTRUCT* draw);      // 自绘菜单项（两列）

    // 查找方式菜单里"自定义正则"那一项的编号（选它 = 用户在查找框里自己写正则）
    static const int kRegexCustomItem = 10;

    // 查找方式（点「普通 / 正则」按钮弹出菜单，选一条就生效）
    void OnRegexButtonClick();
    void SetRegexPreset(int preset);   // 改查找方式（选了内置正则会顺手把写法填进「查找」）

    // 当前是不是按正则查找（除了「普通查找」以外都算）
    bool RegexOn() const;

private:
    HWND m_hOwner = nullptr;

    std::vector<BatchRenameItem> m_items;
    std::vector<PreviewRow>      m_rows;
    std::vector<size_t>          m_order;      // 当前显示顺序（元素是 m_items 的下标）

    // ---- 手工就地改名状态（按 itemIndex 索引）----
    std::vector<bool>          m_manualEdited;  // 这一项是否被用户手工改过
    std::vector<std::wstring> m_manualName;     // 手工改后的新名（含扩展名）；未手工改过为空

    // 上次成功重算生效的规则快照：覆盖确认框点「取消」时回填控件，让界面退回旧状态
    RenameRules m_lastRules;
    bool         m_hasLastRules = false;

    // 双击新名列弹出的浮动输入框
    HWND        m_hNameEdit = nullptr;
    WNDPROC     m_oldNameEditProc = nullptr;
    int         m_editRow = -1;                 // 正在编辑的显示行号（-1 = 没在编辑）
    size_t      m_editItemIndex = 0;              // 对应 m_items 的下标
    std::wstring m_editExt;                      // 锁定的扩展名（含点；无扩展名时为空）

    // ---- 正则 ----
    bool m_regexValid = true;   // 当前正则能不能编译通过

    // 一次性回填很多控件时（载入模板）先把这个置 true，
    // 免得每设一个框都触发一遍重算
    bool m_suppressRecalculate = false;

    // ---- 控件句柄 ----
    HWND m_hList = nullptr;         // 预览列表（report 模式的 ListView）

    HWND m_hPrefix = nullptr;       // 前缀
    HWND m_hSuffix = nullptr;       // 后缀
    HWND m_hFind = nullptr;         // 查找
    HWND m_hReplace = nullptr;      // 替换为
    // 替换为右边紧挨着的两格：替换范围（替换全部 / 从左往右 / 从右往左）+ 替换次数（30px 窄框）
    HWND m_hReplaceMode = nullptr;  // 替换范围（下拉）
    HWND m_hReplaceCount = nullptr; // 替换几处（选「替换全部」时灰掉）
    HWND m_hCaseSensitive = nullptr; // 区分大小写（复选框）
    HWND m_hIncludeExt = nullptr;   // 含扩展名（复选框：查找替换是否连扩展名一起处理）
    HWND m_hCnNumeral = nullptr;    // 替换中文序列（复选框：章节中文数字转阿拉伯数字）

    // 查找方式（不再用下拉框，改成「普通 / 正则」按钮 + 弹出菜单）：
    // 0 = 普通查找；1~9 = 内置正则；10 = 自定义正则
    int  m_regexPreset       = 0;
    RECT m_regexButtonRect   = {};
    bool m_hotRegexButton    = false;
    bool m_pressedRegexButton = false;

    // ---- 模板栏：固定 10 个自绘按钮，一行排满 ----
    std::vector<RenameTemplate> m_templates;        // 恒为 kTemplateSlotCount 条
    std::vector<RECT>           m_templateRects;    // 10 个槽的矩形
    int  m_hotTemplate     = -1;   // 鼠标悬停的槽（-1 = 没有）
    int  m_pressedTemplate = -1;   // 正按下的槽
    int  m_selectedTemplate = -1;  // 当前高亮（载入）的槽，-1 = 没选中任何模板

    // 选中槽"上次保存/载入时的样子"，用来判断有没有改动（名字不参与比较）
    RenameTemplate m_baseline;
    bool           m_hasBaseline = false;

    // 右键就地改名用的输入框（叠在槽按钮上，回车/失焦提交、Esc 放弃）
    HWND m_hRenameEdit = nullptr;
    int  m_renameIndex = -1;

    HWND m_hNumberEnable = nullptr; // 加序号（复选框）
    HWND m_hNumberStart = nullptr;  // 起始
    HWND m_hNumberStep = nullptr;   // 步长
    HWND m_hNumberDigits = nullptr; // 位数
    HWND m_hNumberPos = nullptr;    // 位置（前缀 / 后缀）
    HWND m_hNumberSep = nullptr;    // 分隔符
    HWND m_hNumberReplace = nullptr; // 替换（序号直接当新名字，不要原名）

    HWND m_hExtMode = nullptr;      // 扩展名：保留 / 改为 / 删除
    HWND m_hExtValue = nullptr;     // 扩展名改成什么

    HWND m_hCaseMode = nullptr;     // 大小写：保持 / 大写 / 小写 / 首字母大写

    HWND m_hSortMode = nullptr;     // 排序：名称 / 修改时间 / 大小 / 自定义顺序（在底部一行）
    HWND m_hSortReverse = nullptr;  // 反向（复选框，在底部一行）

    // ---- 预览列表的拖动排序状态 ----
    bool                m_dragging      = false;  // 正拖着
    std::vector<size_t> m_dragRows;               // 被拖的行（m_rows 的下标）
    int                 m_dropRow       = -1;     // 要插到第几行前面（-1 = 没算出位置）
    bool                m_dropAfter     = false;  // 插在该行后面

    // ---- 自绘按钮（底部一排：取消 / 清空 / 保存 / 应用）----
    RECT m_cancelRect = {};
    RECT m_clearRect  = {};
    RECT m_saveRect   = {};
    RECT m_applyRect  = {};
    bool m_hotCancel  = false;
    bool m_hotClear   = false;
    bool m_hotSave    = false;
    bool m_hotApply   = false;
    bool m_pressedCancel = false;
    bool m_pressedClear  = false;
    bool m_pressedSave   = false;
    bool m_pressedApply  = false;
    bool m_trackingLeave = false;

    // 底部统计文字的矩形（每次只重画这一块，避免整窗闪）
    RECT m_statsRect = {};

    // ---- 字体 ----
    // 说明：字体兜底时会退到系统 stock 字体（那东西不归我们管，不能删），
    // 而 m_fontTitle / m_fontSmall 在兜底时又可能和 m_font 是同一个句柄，
    // 所以用 m_ownedFonts 记住"这几个是我自己 CreateFontIndirect 出来的"，析构时只删它们。
    HFONT m_font       = nullptr;
    HFONT m_fontTitle  = nullptr;
    HFONT m_fontSmall  = nullptr;   // 底部提示用
    bool  m_ownedFonts = false;
    HBRUSH m_whiteBrush = nullptr;
    HBRUSH m_disabledBrush = nullptr;   // 被禁用的输入框用这个灰底

    // ---- 结果 ----
    bool m_applied = false;    // 用户点了「应用」（并且真的改成功了）

    // 真正改成功的项（ShowModal 就把它当成 results 回传）。
    // 只有两段式改名全程成功之后才会往这里塞，回滚过的一次都不会留。
    std::vector<BatchRenameResult> m_renamedResults;

    // ---- 落盘改名 ----
    // 每一项源文件的"能不能改名"：0 正常 / 1 可能被占用 / 2 没有改名权限 / 3 已经不在了
    // （只跟源文件有关，跟规则无关，所以规则变了不用重扫，防抖到点再扫一次就行）
    std::vector<int> m_sourceState;

    // 每一项"算出来的目标名"是不是已经被目录里别的文件占着：0 空位 / 1 已被占
    // （这个跟规则有关，每次带磁盘扫描的重算都会刷一遍）
    std::vector<int> m_targetState;

    bool m_diskScanPending = false;   // 防抖定时器已经挂上了，别重复挂
    bool m_running         = false;   // 正在改名：这时什么都不接

    // 上一次"逐项试探打开源文件"的时间（毫秒，GetTickCount64）。
    // 防抖到点时用它做节流：源文件的占用情况变得慢，没必要每停一次手就全量开一遍句柄，
    // 800ms 内已经扫过就沿用上次结果，只重算目标名冲突（那个只是查属性，很便宜）。
    ULONGLONG m_lastSourceProbeTick = 0;

    std::wstring m_statusText;             // 状态行临时文字（空 = 平时那句统计）
    bool         m_statusIsError = false;  // 状态文字用红字（失败了）还是灰字（进度）
};
