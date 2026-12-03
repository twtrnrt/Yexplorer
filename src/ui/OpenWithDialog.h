// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/ui/OpenWithDialog.h
//
// 「打开方式」窗口（模态，仿系统原生：无标题栏 / 无边框 / 无系统关闭按钮）。
//
// 界面长这样（面板自绘，程序名列吃满，末尾是默认标记和行尾 X）：
//
//   ┌──────────────────────────────────────────────────────────┐
//   │  选择用哪个程序打开 .txt                                   │
//   │ ┌──────────────────────────────────────────────────────┐ │
//   │ │ [图标] 记事本                              默认    ✕     │ │
//   │ │ [图标] 豆包                                          ✕ │ │
//   │ │ [图标] WPS                                           ✕ │ │
//   │ └──────────────────────────────────────────────────────┘ │
//   │  [添加程序…] [恢复默认]              [始终] [仅一次]        │
//   └──────────────────────────────────────────────────────────┘
//
// 【账本模型】
//   · 首次（账本里这个扩展名一条记录都没有）从系统拉一次候选进账本；
//     之后开窗只显示账本，不再自动同步系统；
//   · 行尾 X 从账本删除，下次不再显示；
//   · 「恢复默认」重新从系统拉一次（被删的系统条目、本程序条目回来，
//     账本有系统没有的保留），当前默认保持不变；
//   · 「始终」把选中项设为默认并进账本，然后打开本次文件；
//   · 「仅一次」只用选中项打开本次文件，不进账本、不改默认；
//   · 双击某行等同「仅一次」；ESC / 窗外松开 / 失焦关闭，不打开、不改默认。
// ============================================================================

#pragma once

#include <windows.h>

#include <string>
#include <vector>

#include "core/Settings.h"
#include "shell/ShellIcon.h"
#include "ui/CustomWindow.h"

namespace ui
{

class OpenWithDialog : public CustomWindow
{
public:
    // 关闭窗口时用户的选择：
    //   Close  = 关闭 / ESC / 点窗外，不打开、不改默认；
    //   Always = 「始终」：记为默认并打开本次文件；
    //   Once   = 「仅一次」：不记默认，只打开本次文件。
    enum class Action
    {
        Close,
        Always,
        Once
    };

    // icons 用来取程序图标（传主窗口那份缓存即可）
    OpenWithDialog(HWND owner, shell::IconCache* icons);
    ~OpenWithDialog();

    OpenWithDialog(const OpenWithDialog&) = delete;
    OpenWithDialog& operator=(const OpenWithDialog&) = delete;

    // 显示窗口。
    //   extension：".txt" 这种（无扩展名的传 "(无扩展名)"）
    //   firstTime：是否首次询问（只影响标题文案）；账本有无条目由内部按配置判定
    //   filePath：本次要打开的文件（空串仅作兜底保护，正常各入口都会带上）
    //   preferSelf：候选列表里要不要加「Yexplorer（本程序）」（压缩包双击时 true）
    void ShowModal(const std::wstring& extension,
                   bool firstTime,
                   const std::wstring& filePath = L"",
                   bool preferSelf = false);

    // 窗口关闭时用户选了哪种动作
    Action UserAction() const { return m_action; }

    // 取出选中的程序（Always / Once 时有效）；没有选中返回 false。
    bool SelectedProgram(core::OpenWithItem& out) const;

private:
    LRESULT HandleMessage(HWND, UINT msg, WPARAM wParam, LPARAM lParam) override;

    static bool EnsureClassRegistered();

    bool CreateDialogWindow();
    void CreateControls();
    void Layout();
    void Draw(HDC dc);
    void DrawRow(HDC dc, const RECT& rowRect, int index, bool selected);
    void DrawFlatButton(HDC dc, int index);

    // 工作副本 → 配置文件（添加 / 删除 / 恢复默认 / 始终等账本改动即时落盘）
    void SaveNow();

    // 从系统重新拉一次候选：同一条以系统信息刷新，系统有账本没有的补回，
    // 账本有系统没有的保留；当前默认保持不变。
    void RefreshCandidatesFromSystem();

    // 工作副本 → ListView
    void ReloadList();

    // 探测所有条目的存在性，更新 alive
    void ProbeAll();

    int  DefaultIndex() const;
    int  SelectedIndex() const;

    void OnAddProgram();
    void OnRestoreDefault();
    void OnRemoveAt(int index);
    void OnButtonClick(int buttonIndex);

    // 列表控件子类：鼠标移动 / 离开时刷新悬停行（行尾 X、悬停底色靠它）
    static LRESULT CALLBACK ListSubclassProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
    void UpdateHoverRow(int clientX, int clientY);
    void ClearHoverRow();

    // 按钮序号（自绘按钮，按下标分派）
    //   左边一组管"列表内容"：添加程序 / 恢复默认
    //   右边一组管"这次打开"：始终 / 仅一次
    enum Button
    {
        ButtonAdd = 0,
        ButtonRestoreDefault,
        ButtonAlways,
        ButtonOnce,
        ButtonCount
    };

    // 行尾 X 的命中区（Layout 里按行算好，绘制 / 点击共用）
    RECT XRectForRow(const RECT& rowRect) const;

private:
    HWND m_hOwner  = nullptr;

    HWND m_hList   = nullptr;   // 程序列表

    shell::IconCache* m_icons = nullptr;

    std::wstring        m_extension;
    std::wstring        m_filePath;        // 本次要打开的文件（空 = 兜底保护，不开）
    bool                m_firstTime = false;

    Action              m_action = Action::Close;   // 用户最终选择
    int                 m_selectedIndex = -1;       // 当前选中行下标（-1 未选）

    // 候选列表里是否要加「Yexplorer（本程序）」
    // （压缩包双击时传 true）
    bool                m_preferSelf = false;

    // 正在弹出本窗口自己的子对话框（如系统"选择程序"文件框）期间置 true。
    // 这段时间收到失焦消息不能自动关窗：子框成为激活窗口会让本窗失焦，
    // 若照旧发 WM_CLOSE，owner 会被销毁，子框返回后再访问已销毁的窗口就会崩。
    bool                m_showingChild = false;

    core::OpenWithEntry m_entry;              // 工作副本（关闭时写回配置）

    // 每一行的 24px 图标（ReloadList 时从 32px 那一档缩出来，自绘行时直接用）
    std::vector<HICON>  m_rowIcons;

    // 32px 图标列表句柄（自绘行时用它取原始图标）
    HIMAGELIST          m_iconList = nullptr;

    // 把 m_rowIcons 里的图标句柄全部销毁（重载列表 / 窗口销毁时用）
    void ReleaseRowIcons();

    // 按钮区域（Layout 里算好，WM_PAINT / 鼠标消息都照着用）
    RECT m_buttonRects[ButtonCount] = {};
    int  m_hotButton   = -1;     // 鼠标悬停在哪个按钮
    int  m_pressedButton = -1;   // 正被按下的按钮

    int  m_hoverRow = -1;        // 鼠标悬停在哪一行（决定 X 是否显示、悬停底色）
    int  m_hoverX   = -1;        // 鼠标悬停在哪一行的行尾 X 上（决定 X 高亮块与深色）

    WNDPROC m_oldListProc = nullptr;   // 列表控件原来的窗口过程（子类化前保存）

    HFONT m_font = nullptr;

    RECT m_listRect = {};
    RECT m_frameRect = {};        // 列表区域外边界（Layout 里算好，列表贴在内侧）
};

} // namespace ui
