// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/ui/ContextMenuDialog.cpp
//
// 单列表版「自定义右键菜单」配置窗口。说明见 ContextMenuDialog.h。
// ============================================================================

#include "ui/ContextMenuDialog.h"

#include "core/Logger.h"
#include "shell/MenuApps.h"
#include "ui/FlatDraw.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlwapi.h>

#include <algorithm>
#include <string>
#include <vector>

#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shlwapi.lib")

namespace ui
{

namespace
{

const wchar_t* const kClassName = L"FileExplorerContextMenuDialog";

const int kIdList       = 3002;
const int kIdAddProgram = 3003;
const int kIdUp         = 3004;
const int kIdDown       = 3005;
const int kIdDelete     = 3006;
const int kIdRestore    = 3007;
const int kIdSave       = 3008;
const int kIdCancel     = 3009;
const int kIdAddSeparator = 3010;
const int kIdAliasEdit  = 3011;
const int kIdCheckClassic = 3013;  // 一键勾选全部场景的经典第三方项
const int kIdCheckModern  = 3014;  // 一键勾选全部场景的现代第三方项
const int kIdCheckHideBuiltin = 3015; // 设置界面隐藏内置项及其分隔线（不影响右键菜单）
const int kIdSceneTab0  = 3020;   // 4 个场景选项卡，序号 = ID - kIdSceneTab0（独立区间，避开按钮 ID）
const UINT kMsgCommitAlias = WM_APP + 31;
const UINT kMsgBeginAlias  = WM_APP + 32;

const int kDialogWidth  = 820;
const int kDialogHeight = 660;

const COLORREF kHintColor = RGB(96, 103, 111);

std::wstring FileStem(const std::wstring& path)
{
    const wchar_t* name = ::PathFindFileNameW(path.c_str());
    std::wstring stem = (name != nullptr) ? name : path;
    const size_t dot = stem.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) stem.resize(dot);
    return stem;
}

bool FileExists(const std::wstring& path)
{
    if (path.empty()) return false;
    const DWORD attr = ::GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

int NextActionOrder(const std::vector<CustomAction>& actions)
{
    int maxOrder = 0;
    for (const CustomAction& action : actions)
    {
        maxOrder = std::max(maxOrder, action.order);
    }
    return maxOrder + 10;
}

std::wstring SourceLabel(int source)
{
    return source == 1 ? L"现代" : L"经典";
}

std::wstring TrimText(const std::wstring& text)
{
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && iswspace(text[begin])) ++begin;
    while (end > begin && iswspace(text[end - 1])) --end;
    return text.substr(begin, end - begin);
}

} // namespace

// ============================================================================
// 构造 / 显示
// ============================================================================

ContextMenuDialog::ContextMenuDialog(HWND owner)
    : m_hOwner(owner)
{
    SetDpiSource(owner);
}

ContextMenuDialog::~ContextMenuDialog()
{
    if (m_font != nullptr)
    {
        ::DeleteObject(m_font);
        m_font = nullptr;
    }
}

bool ContextMenuDialog::EnsureClassRegistered()
{
    static bool registered = false;
    if (registered) return true;

    if (!RegisterWindowClass(kClassName, ::GetModuleHandleW(nullptr)))
    {
        return false;
    }
    registered = true;
    return true;
}

bool ContextMenuDialog::CreateDialogWindow()
{
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;

    RECT rect = { 0, 0, Scale(kDialogWidth), Scale(kDialogHeight) };
    ::AdjustWindowRectEx(&rect, style, FALSE, WS_EX_DLGMODALFRAME);

    const int width  = rect.right - rect.left;
    const int height = rect.bottom - rect.top;

    // 取父窗矩形算居中；父窗为空时退回工作区居中
    RECT ownerRect = {};
    if (m_hOwner != nullptr)
    {
        ::GetWindowRect(m_hOwner, &ownerRect);
    }

    RECT workArea = {};
    ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    if (m_hOwner == nullptr)
    {
        ownerRect = workArea;
    }

    int x = ownerRect.left + ((ownerRect.right - ownerRect.left) - width) / 2;
    int y = ownerRect.top  + ((ownerRect.bottom - ownerRect.top) - height) / 2;

    // 夹到显示器工作区内，避免窗口弹出屏幕外
    if (x + width > workArea.right)   { x = workArea.right - width; }
    if (y + height > workArea.bottom) { y = workArea.bottom - height; }
    if (x < workArea.left)            { x = workArea.left; }
    if (y < workArea.top)             { y = workArea.top; }

    HWND hWnd = ::CreateWindowExW(
        WS_EX_DLGMODALFRAME, kClassName, L"自定义右键菜单", style,
        x, y, width, height,
        m_hOwner, nullptr, ::GetModuleHandleW(nullptr), this);
    if (hWnd == nullptr) return false;

    CreateControls();
    Layout();
    return true;
}

bool ContextMenuDialog::ShowModal()
{
    if (!EnsureClassRegistered()) return false;

    LoadMenuLayout(m_layout);
    m_scene = MenuScene::File;
    m_saved = false;

    if (!CreateDialogWindow()) return false;

    // 先把窗口画出来：冷缓存探测要十几秒，若等进消息循环再画，窗口一直不出现，
    // 看起来像软件卡死。这里先显示窗口并放一行扫描占位提示，再跑探测与列表填充。
    ::ShowWindow(m_hWnd, SW_SHOW);
    ::UpdateWindow(m_hWnd);
    ShowScanningPlaceholder();

    HCURSOR oldCursor = ::SetCursor(::LoadCursorW(nullptr, IDC_WAIT));

    // 第一趟：确保 owner 缓存已建（缓存为空时在这里走普查冷建）。
    // 必须先建缓存，下面的经典补探才有对象可遍历；顺序反过来冷趟会空转、
    // 经典条要等到第二次开窗才补。
    (void)shell::CachedAppSourceRows();

    // 第二趟：在刚建好的缓存上补经典回退——WinRAR 这类“只注册现代、但 CLSID
    // 仍支持经典 IContextMenu”的应用，补一条经典 owner；结果写回 owner 缓存，
    // 后续不再探测。有补录才失效应用行缓存，下面 ReloadScene 重读全部条目，
    // 保证一次开窗列表就齐全。
    if (shell::EnsureClassicFallbacks())
    {
        shell::InvalidateAppSourceRows();
    }
    ::SetCursor(oldCursor);

    ReloadScene();
    ::SetFocus(m_hList);

    RunModalLoop(m_hOwner, m_hList);
    return m_saved;
}

// ============================================================================
// 控件
// ============================================================================

void ContextMenuDialog::CreateControls()
{
    const HINSTANCE instance = ::GetModuleHandleW(nullptr);

    LOGFONTW lf = {};
    lf.lfHeight = -Scale(13);
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    wcscpy_s(lf.lfFaceName, L"Microsoft YaHei UI");
    m_font = ::CreateFontIndirectW(&lf);

    // 底部自绘按钮：前 6 个左组靠左，最后两个（取消 / 确定）右组靠右。
    // 上移 / 下移用箭头字符；「确定」是蓝底主按钮。
    m_buttons = {
        { kIdAddProgram,    L"+ 添加程序", {}, false, false, false },
        { kIdDelete,        L"- 删除",     {}, false, false, false },
        { kIdUp,            L"↑",         {}, false, false, false },
        { kIdDown,          L"↓",         {}, false, false, false },
        { kIdAddSeparator,  L"+ 分隔线",  {}, false, false, false },
        { kIdRestore,       L"恢复默认",   {}, false, false, false },
        { kIdCancel,        L"取消",      {}, false, false, false },
        { kIdSave,          L"确定",       {}, false, false, true  },
    };

    // 4 个场景选项卡（owner-draw 自绘，选中态由当前 m_scene 决定）
    for (int i = 0; i < 4; ++i)
    {
        m_hSceneTabs[i] = ::CreateWindowExW(
            0, L"BUTTON", nullptr,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            0, 0, 10, 30, m_hWnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdSceneTab0 + i)),
            instance, nullptr);
    }

    // 右侧两个一键批量勾选复选框：经典 / 现代（跨全部场景）
    m_hCheckClassic = ::CreateWindowExW(
        0, L"BUTTON", L"经典",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
        0, 0, 10, 26, m_hWnd,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdCheckClassic)),
        instance, nullptr);
    m_hCheckModern = ::CreateWindowExW(
        0, L"BUTTON", L"现代",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
        0, 0, 10, 26, m_hWnd,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdCheckModern)),
        instance, nullptr);
    // 仅本窗口隐藏内置项；默认勾选，状态不写配置（会话内有效）。
    m_hCheckHideBuiltin = ::CreateWindowExW(
        0, L"BUTTON", L"隐藏内置项",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
        0, 0, 10, 26, m_hWnd,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdCheckHideBuiltin)),
        instance, nullptr);
    ::SendMessageW(m_hCheckHideBuiltin, BM_SETCHECK, BST_CHECKED, 0);

    m_hList = ::CreateWindowExW(
        WS_EX_CLIENTEDGE, WC_LISTVIEWW, nullptr,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
        0, 0, 10, 10, m_hWnd,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdList)), instance, nullptr);

    LVCOLUMNW column = {};
    column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
    column.pszText = const_cast<wchar_t*>(L"菜单项");
    column.cx = Scale(370);
    column.iSubItem = 0;
    ::SendMessageW(m_hList, LVM_INSERTCOLUMNW, 0, reinterpret_cast<LPARAM>(&column));

    column.pszText = const_cast<wchar_t*>(L"类型");
    column.cx = Scale(160);
    column.iSubItem = 1;
    ::SendMessageW(m_hList, LVM_INSERTCOLUMNW, 1, reinterpret_cast<LPARAM>(&column));

    column.pszText = const_cast<wchar_t*>(L"右键显示名");
    column.cx = Scale(250);
    column.iSubItem = 2;
    ::SendMessageW(m_hList, LVM_INSERTCOLUMNW, 2, reinterpret_cast<LPARAM>(&column));

    ::SendMessageW(m_hList, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                   LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);

    for (HWND control : { m_hSceneTabs[0], m_hSceneTabs[1], m_hSceneTabs[2],
                          m_hSceneTabs[3], m_hCheckClassic, m_hCheckModern,
                          m_hCheckHideBuiltin, m_hList })
    {
        if (control != nullptr && m_font != nullptr)
        {
            ::SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
        }
    }
}

void ContextMenuDialog::Layout()
{
    RECT client = {};
    ::GetClientRect(m_hWnd, &client);

    const int padding = Scale(16);
    const int controlHeight = Scale(26);
    const int buttonHeight = Scale(30);
    const int listTop = Scale(96);
    const int bottomY = static_cast<int>(client.bottom) - padding - buttonHeight;
    const int listHeight = std::max(Scale(180),
                                    bottomY - listTop - Scale(10));

    const int width = static_cast<int>(client.right) - padding * 2;

    // 顶部一行：左侧 4 个场景选项卡（间距 1px），右侧三个复选框
    const int tabY = Scale(50);
    const int tabWidth = Scale(112);
    const int tabGap = Scale(1);
    int tabX = padding;
    for (int i = 0; i < 4; ++i)
    {
        ::MoveWindow(m_hSceneTabs[i], tabX, tabY, tabWidth, controlHeight, TRUE);
        tabX += tabWidth + tabGap;
    }

    const int checkWidth = Scale(76);
    const int hideWidth = Scale(104);
    const int checkGap = Scale(16);
    int checkX = static_cast<int>(client.right) - padding;
    ::MoveWindow(m_hCheckModern, checkX - checkWidth, tabY + Scale(2), checkWidth, controlHeight, TRUE);
    checkX -= checkWidth + checkGap;
    ::MoveWindow(m_hCheckClassic, checkX - checkWidth, tabY + Scale(2), checkWidth, controlHeight, TRUE);
    checkX -= checkWidth + checkGap;
    ::MoveWindow(m_hCheckHideBuiltin, checkX - hideWidth, tabY + Scale(2), hideWidth, controlHeight, TRUE);

    ::MoveWindow(m_hList, padding, listTop, width, listHeight, TRUE);

    // ---- 底部一行：左组靠左依次排，取消 / 确定靠右 ----
    const int btnGap = Scale(8);
    const int arrowSize = Scale(30);

    // 右组：确定（蓝底主按钮）贴最右，取消排在它左边
    FlatButton* saveBtn = ButtonById(kIdSave);
    FlatButton* cancelBtn = ButtonById(kIdCancel);
    if (saveBtn != nullptr && cancelBtn != nullptr)
    {
        const int saveW = MeasureButtonWidth(saveBtn->text);
        saveBtn->rect = { client.right - padding - saveW, bottomY,
                          client.right - padding, bottomY + buttonHeight };
        const int cancelW = MeasureButtonWidth(cancelBtn->text);
        cancelBtn->rect = { saveBtn->rect.left - btnGap - cancelW, bottomY,
                            saveBtn->rect.left - btnGap, bottomY + buttonHeight };
    }

    // 左组：按数组顺序从左排到「恢复默认」；上移 / 下移是 30×30 箭头方块
    int leftX = padding;
    for (FlatButton& btn : m_buttons)
    {
        if (btn.id == kIdSave || btn.id == kIdCancel) continue;
        const bool isArrow = (btn.id == kIdUp || btn.id == kIdDown);
        const int w = isArrow ? arrowSize : MeasureButtonWidth(btn.text);
        btn.rect = { leftX, bottomY, leftX + w, bottomY + buttonHeight };
        leftX += w + btnGap;
    }
}

void ContextMenuDialog::DrawHint(HDC dc)
{
    RECT client = {};
    ::GetClientRect(m_hWnd, &client);

    RECT hint = { Scale(16), Scale(12), client.right - Scale(16), Scale(44) };
    ::SetBkMode(dc, TRANSPARENT);
    ::SetTextColor(dc, kHintColor);
    HGDIOBJ oldFont = ::SelectObject(dc, m_font);
    ::DrawTextW(dc,
                L"勾选要显示的项，列表顺序就是右键菜单的顺序，"
                L"内置项不建议修改，支持双击修改右键显示名。",
                -1, &hint, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    ::SelectObject(dc, oldFont);
}

// ----------------------------------------------------------------------------
// 底部自绘按钮辅助
// ----------------------------------------------------------------------------

ContextMenuDialog::FlatButton* ContextMenuDialog::ButtonById(UINT id)
{
    for (FlatButton& btn : m_buttons)
    {
        if (btn.id == id) return &btn;
    }
    return nullptr;
}

ContextMenuDialog::FlatButton* ContextMenuDialog::ButtonAt(POINT pt)
{
    for (FlatButton& btn : m_buttons)
    {
        if (::PtInRect(&btn.rect, pt)) return &btn;
    }
    return nullptr;
}

void ContextMenuDialog::DrawButton(HDC dc, FlatButton& btn)
{
    ui::FlatButtonVisual visual;
    visual.hot     = btn.hot;
    visual.pressed = btn.pressed;
    visual.primary = btn.primary;
    visual.enabled = true;
    ui::DrawFlatButton(dc, btn.rect, btn.text.c_str(), m_font, visual);
}

void ContextMenuDialog::ActivateButton(UINT id)
{
    switch (id)
    {
    case kIdAddProgram:   AddProgram(); break;
    case kIdAddSeparator: AddSeparator(); break;
    case kIdUp:          MoveRow(-1); break;
    case kIdDown:        MoveRow(1); break;
    case kIdDelete:      DeleteRow(); break;
    case kIdRestore:     RestoreDefaults(); break;
    case kIdSave:        Save(); break;
    case kIdCancel:      Cancel(); break;
    default: break;
    }
}

int ContextMenuDialog::MeasureButtonWidth(const std::wstring& text)
{
    const int minWidth = Scale(76);
    if (m_hWnd == nullptr || m_font == nullptr) return minWidth;

    HDC dc = ::GetDC(m_hWnd);
    HGDIOBJ oldFont = ::SelectObject(dc, m_font);
    SIZE size = {};
    ::GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &size);
    ::SelectObject(dc, oldFont);
    ::ReleaseDC(m_hWnd, dc);

    // 文字宽 + 左右各 14px 余量；不低于最小宽度
    const int textWidth = static_cast<int>(size.cx) + Scale(28);
    return std::max(minWidth, textWidth);
}

// ============================================================================
// 场景 → 行
// ============================================================================

std::wstring ContextMenuDialog::SceneKeyOf(MenuScene scene) const
{
    return MenuSceneKey(scene);
}

std::wstring ContextMenuDialog::SceneTitle(MenuScene scene) const
{
    switch (scene)
    {
    case MenuScene::Background: return L"文件夹空白处";
    case MenuScene::File:       return L"单选文件";
    case MenuScene::Folder:     return L"单选文件夹";
    case MenuScene::Multiple:   return L"多选";
    }
    return L"单选文件";
}

MenuScene ContextMenuDialog::SceneAtTab(int index)
{
    switch (index)
    {
    case 0: return MenuScene::Background;
    case 2: return MenuScene::Folder;
    case 3: return MenuScene::Multiple;
    default: return MenuScene::File;
    }
}

int ContextMenuDialog::SectionOf(const Row& row) const
{
    return row.section;
}

std::wstring ContextMenuDialog::RowAliasKey(const Row& row) const
{
    switch (row.kind)
    {
    case Row::Kind::Builtin:    return BuiltinAliasKey(row.id);
    case Row::Kind::ThirdParty: return ThirdPartyAliasKey(row.key);
    case Row::Kind::Manual:     return ManualAliasKey(row.id);
    case Row::Kind::Separator:  return std::wstring();
    }
    return std::wstring();
}

std::wstring ContextMenuDialog::RowDefaultName(const Row& row) const
{
    switch (row.kind)
    {
    case Row::Kind::Builtin:    return row.label;
    case Row::Kind::ThirdParty: return row.appName;
    case Row::Kind::Manual:     return row.label;
    case Row::Kind::Separator:  return std::wstring();
    }
    return row.label;
}

std::wstring ContextMenuDialog::RowEffectiveName(const Row& row) const
{
    const std::wstring alias = TrimText(row.alias);
    return alias.empty() ? RowDefaultName(row) : alias;
}

void ContextMenuDialog::BeginAliasEdit()
{
    if (m_hAliasEdit != nullptr) CommitAliasEdit();

    const int row = ListView_GetNextItem(m_hList, -1, LVNI_SELECTED);
    if (row < 0 || row >= static_cast<int>(m_rows.size())) return;
    if (m_rows[row].kind == Row::Kind::Separator) return;

    RECT rc = {};
    if (!ListView_GetSubItemRect(m_hList, row, 2, LVIR_BOUNDS, &rc))
    {
        if (!ListView_GetItemRect(m_hList, row, &rc, LVIR_BOUNDS)) return;
    }
    ::MapWindowPoints(m_hList, m_hWnd, reinterpret_cast<POINT*>(&rc), 2);
    if (rc.bottom <= rc.top) rc.bottom = rc.top + Scale(22);

    const std::wstring text = RowEffectiveName(m_rows[row]);
    m_hAliasEdit = ::CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", text.c_str(),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
        rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
        m_hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdAliasEdit)),
        ::GetModuleHandleW(nullptr), nullptr);
    if (m_hAliasEdit == nullptr) return;

    if (m_font != nullptr)
    {
        ::SendMessageW(m_hAliasEdit, WM_SETFONT,
                       reinterpret_cast<WPARAM>(m_font), TRUE);
    }
    ::SetWindowSubclass(m_hAliasEdit, AliasEditSubclass, 1,
                        reinterpret_cast<DWORD_PTR>(this));
    ::SetWindowSubclass(m_hList, ListClickSubclass, 2,
                        reinterpret_cast<DWORD_PTR>(this));
    m_aliasRow = row;
    ::SetFocus(m_hAliasEdit);
    ::SendMessageW(m_hAliasEdit, EM_SETSEL, 0, -1);
}

void ContextMenuDialog::CommitAliasEdit(bool selectRow)
{
    if (m_hAliasEdit == nullptr) return;

    const int row = m_aliasRow;
    const int length = ::GetWindowTextLengthW(m_hAliasEdit);
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    if (length > 0)
    {
        ::GetWindowTextW(m_hAliasEdit, text.data(), length + 1);
    }
    text.resize(static_cast<size_t>(length));

    ::RemoveWindowSubclass(m_hAliasEdit, AliasEditSubclass, 1);
    ::RemoveWindowSubclass(m_hList, ListClickSubclass, 2);
    ::DestroyWindow(m_hAliasEdit);
    m_hAliasEdit = nullptr;
    m_aliasRow = -1;

    if (row >= 0 && row < static_cast<int>(m_rows.size()))
    {
        const std::wstring trimmed = TrimText(text);
        const std::wstring defaultName = TrimText(RowDefaultName(m_rows[row]));
        if (trimmed.empty() || trimmed == defaultName)
        {
            m_rows[row].alias.clear();
        }
        else
        {
            m_rows[row].alias = trimmed;
        }

        // 只改这一行的第三列，不重建整张表
        const std::wstring displayName = RowEffectiveName(m_rows[row]);
        LVITEMW aliasText = {};
        aliasText.iSubItem = 2;
        aliasText.pszText = const_cast<wchar_t*>(displayName.c_str());
        ::SendMessageW(m_hList, LVM_SETITEMTEXTW, row,
                       reinterpret_cast<LPARAM>(&aliasText));

        if (selectRow)
        {
            ListView_SetItemState(m_hList, row, LVIS_SELECTED | LVIS_FOCUSED,
                                  LVIS_SELECTED | LVIS_FOCUSED);
            ListView_EnsureVisible(m_hList, row, FALSE);
            ::SetFocus(m_hList);
        }
    }
}

void ContextMenuDialog::CancelAliasEdit()
{
    if (m_hAliasEdit == nullptr) return;
    ::RemoveWindowSubclass(m_hAliasEdit, AliasEditSubclass, 1);
    ::RemoveWindowSubclass(m_hList, ListClickSubclass, 2);
    ::DestroyWindow(m_hAliasEdit);
    m_hAliasEdit = nullptr;
    m_aliasRow = -1;
    ::SetFocus(m_hList);
}

LRESULT CALLBACK ContextMenuDialog::AliasEditSubclass(
    HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR id, DWORD_PTR refData)
{
    auto* self = reinterpret_cast<ContextMenuDialog*>(refData);
    if (self == nullptr) return ::DefSubclassProc(hWnd, msg, wParam, lParam);

    if (msg == WM_KEYDOWN)
    {
        if (wParam == VK_RETURN)
        {
            ::PostMessageW(self->m_hWnd, kMsgCommitAlias, 1, 0);
            return 0;
        }
        if (wParam == VK_ESCAPE)
        {
            ::PostMessageW(self->m_hWnd, kMsgCommitAlias, 0, 0);
            return 0;
        }
    }
    else if (msg == WM_KILLFOCUS)
    {
        // 失焦提交但不抢回选中行；用户点到别的行就跟着新行走
        ::PostMessageW(self->m_hWnd, kMsgCommitAlias, 2, 0);
        return 0;
    }
    else if (msg == WM_NCDESTROY)
    {
        ::RemoveWindowSubclass(hWnd, AliasEditSubclass, id);
    }

    return ::DefSubclassProc(hWnd, msg, wParam, lParam);
}

LRESULT CALLBACK ContextMenuDialog::ListClickSubclass(
    HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR id, DWORD_PTR refData)
{
    (void)id;
    auto* self = reinterpret_cast<ContextMenuDialog*>(refData);
    if (self == nullptr || self->m_hAliasEdit == nullptr || !::IsWindow(self->m_hAliasEdit))
    {
        return ::DefSubclassProc(hWnd, msg, wParam, lParam);
    }

    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK || msg == WM_LBUTTONUP)
    {
        POINT pt = { static_cast<int>(static_cast<short>(LOWORD(lParam))),
                     static_cast<int>(static_cast<short>(HIWORD(lParam))) };
        ::MapWindowPoints(hWnd, HWND_DESKTOP, &pt, 1);

        RECT editRect = {};
        ::GetWindowRect(self->m_hAliasEdit, &editRect);
        if (::PtInRect(&editRect, pt))
        {
            if (msg != WM_LBUTTONUP)
            {
                POINT editPt = pt;
                ::ScreenToClient(self->m_hAliasEdit, &editPt);
                const LRESULT index = ::SendMessageW(self->m_hAliasEdit, EM_CHARFROMPOS, 0,
                                                     MAKELPARAM(editPt.x, editPt.y));
                ::SetFocus(self->m_hAliasEdit);
                if (index >= 0)
                {
                    ::SendMessageW(self->m_hAliasEdit, EM_SETSEL, index, index);
                }
            }
            return 0;
        }
    }

    return ::DefSubclassProc(hWnd, msg, wParam, lParam);
}

void ContextMenuDialog::ReloadScene()
{
    m_rows.clear();

    const std::wstring sceneKey = SceneKeyOf(m_scene);
    const unsigned sceneBit = 1u << static_cast<unsigned>(m_scene);

    auto orderIt = m_layout.scenes.find(sceneKey);
    const std::vector<std::wstring> order =
        (orderIt != m_layout.scenes.end()) ? orderIt->second : DefaultMenuOrder(m_scene);

    // ---- 第三方行：已勾的按配置顺序在前，其余按应用名在后 ----
    std::vector<Row> thirdRows;
    std::vector<ThirdPartySelection> selections;
    auto selectionIt = m_layout.thirdParty.find(sceneKey);
    if (selectionIt != m_layout.thirdParty.end())
    {
        selections = selectionIt->second;
    }

    std::vector<std::wstring> usedKeys;
    for (const ThirdPartySelection& selection : selections)
    {
        if (selection.key == L"sep")
        {
            Row row;
            row.kind = Row::Kind::Separator;
            row.section = 1;
            row.label = L"──────── 分隔线 ────────";
            row.note = L"第三方 · 分隔线";
            row.checked = true;
            thirdRows.push_back(std::move(row));
            continue;
        }

        const shell::AppSourceRow* app = shell::FindAppSourceRow(selection.key);
        if (app == nullptr) continue;
        if ((app->scenes & sceneBit) == 0) continue;

        Row row;
        row.kind = Row::Kind::ThirdParty;
        row.section = 1;
        row.key = selection.key;
        row.appName = selection.appName.empty() ? app->appName : selection.appName;
        row.source = selection.source;
        row.label = row.appName + (row.source == 1 ? L"（现代）" : L"（经典）");
        row.note = L"第三方 · " + SourceLabel(row.source);
        row.checked = true;
        thirdRows.push_back(std::move(row));
        usedKeys.push_back(selection.key);
    }

    for (const shell::AppSourceRow& app : shell::CachedAppSourceRows())
    {
        if ((app.scenes & sceneBit) == 0) continue;
        if (std::find(usedKeys.begin(), usedKeys.end(), app.key) != usedKeys.end()) continue;

        Row row;
        row.kind = Row::Kind::ThirdParty;
        row.section = 1;
        row.key = app.key;
        row.appName = app.appName;
        row.source = static_cast<int>(app.source);
        row.label = app.appName + (row.source == 1 ? L"（现代）" : L"（经典）");
        row.note = L"第三方 · " + SourceLabel(row.source);
        row.checked = false;
        thirdRows.push_back(std::move(row));
    }

    // ---- 手动程序行 ----
    std::vector<Row> manualRows;
    for (const CustomAction& action : m_layout.actions)
    {
        Row row;
        row.kind = Row::Kind::Manual;
        row.section = 2;
        row.id = action.id;
        row.label = action.title.empty() ? L"（未命名程序）" : action.title;
        row.note = L"手动程序";
        row.checked = action.enabled;
        manualRows.push_back(std::move(row));
    }

    // ---- 内置行 + 在 properties 前插入第三/手动块 ----
    bool blockInserted = false;
    auto insertBlock = [&]()
    {
        if (blockInserted) return;
        blockInserted = true;
        for (Row& row : thirdRows) m_rows.push_back(std::move(row));
        for (Row& row : manualRows) m_rows.push_back(std::move(row));
    };

    for (const std::wstring& token : order)
    {
        if (token == L"actions")
        {
            insertBlock();
            continue;
        }

        if (token == L"sep")
        {
            Row row;
            row.kind = Row::Kind::Separator;
            row.section = 0;
            row.label = L"──────── 分隔线 ────────";
            row.note = L"分隔线";
            row.checked = true;
            m_rows.push_back(std::move(row));
            continue;
        }

        if (token == L"properties")
        {
            insertBlock();
        }

        const MenuItemInfo* info = nullptr;
        for (const MenuItemInfo& candidate : MenuItemCatalog())
        {
            if (candidate.id == token)
            {
                info = &candidate;
                break;
            }
        }
        if (info == nullptr) continue;

        // 回收站专属项（还原 / 清空回收站）不进普通目录的配置清单，
        // 避免在普通目录右键配置里出现这两行用不到的勾选项。
        if (IsRecycleBinBuiltin(info->id)) continue;

        Row row;
        row.kind = Row::Kind::Builtin;
        row.section = 0;
        row.id = info->id;
        row.label = info->label;
        row.note = L"内置项";
        row.checked = true;
        m_rows.push_back(std::move(row));
    }

    insertBlock();

    for (Row& row : m_rows)
    {
        const std::wstring key = RowAliasKey(row);
        if (key.empty()) continue;
        auto it = m_layout.aliases.find(key);
        if (it != m_layout.aliases.end()) row.alias = it->second;
    }

    // 仅本窗口隐藏内置项及其内置区分隔线；第三方、手动程序、第三方分隔线保留。
    // 这里只过滤显示用的 m_rows，不改 m_layout 里的内置清单（右键菜单不受影响）。
    if (m_hideBuiltin)
    {
        m_rows.erase(
            std::remove_if(m_rows.begin(), m_rows.end(), [](const Row& row) {
                return row.kind == Row::Kind::Builtin ||
                       (row.kind == Row::Kind::Separator && row.section == 0);
            }),
            m_rows.end());
    }

    ReloadList();
}

void ContextMenuDialog::ShowScanningPlaceholder()
{
    if (m_hList == nullptr) return;

    // 只插一行临时提示，不进 m_rows 数据模型；ReloadList() 会先清空再填真实列表。
    LVITEMW item = {};
    item.mask = LVIF_TEXT;
    item.pszText = const_cast<wchar_t*>(L"正在扫描系统右键菜单，首次打开较慢，请稍候…");
    const int index = static_cast<int>(::SendMessageW(
        m_hList, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&item)));
    if (index >= 0)
    {
        LVITEMW note = {};
        note.iSubItem = 1;
        note.pszText = const_cast<wchar_t*>(L"扫描中");
        ::SendMessageW(m_hList, LVM_SETITEMTEXTW, index,
                       reinterpret_cast<LPARAM>(&note));
    }
}

void ContextMenuDialog::ReloadList()
{
    ::SendMessageW(m_hList, LVM_DELETEALLITEMS, 0, 0);

    for (size_t i = 0; i < m_rows.size(); ++i)
    {
        const Row& row = m_rows[i];

        LVITEMW item = {};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(i);
        item.pszText = const_cast<wchar_t*>(row.label.c_str());
        const int index = static_cast<int>(::SendMessageW(
            m_hList, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&item)));
        if (index < 0) continue;

        FillListItem(index);
    }

    if (!m_rows.empty())
    {
        ListView_SetItemState(m_hList, 0, LVIS_SELECTED | LVIS_FOCUSED,
                              LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(m_hList, 0, FALSE);
    }
}

void ContextMenuDialog::FillListItem(int index)
{
    if (index < 0 || index >= static_cast<int>(m_rows.size())) return;
    const Row& row = m_rows[index];

    LVITEMW text = {};
    text.iSubItem = 0;
    text.pszText = const_cast<wchar_t*>(row.label.c_str());
    ::SendMessageW(m_hList, LVM_SETITEMTEXTW, index,
                   reinterpret_cast<LPARAM>(&text));

    text.iSubItem = 1;
    text.pszText = const_cast<wchar_t*>(row.note.c_str());
    ::SendMessageW(m_hList, LVM_SETITEMTEXTW, index,
                   reinterpret_cast<LPARAM>(&text));

    const std::wstring displayName = RowEffectiveName(row);
    text.iSubItem = 2;
    text.pszText = const_cast<wchar_t*>(displayName.c_str());
    ::SendMessageW(m_hList, LVM_SETITEMTEXTW, index,
                   reinterpret_cast<LPARAM>(&text));

    ListView_SetCheckState(m_hList, index, row.checked ? TRUE : FALSE);
}

int ContextMenuDialog::InsertRow(int index, Row row)
{
    if (index < 0 || index > static_cast<int>(m_rows.size())) return -1;

    m_rows.insert(m_rows.begin() + index, std::move(row));

    LVITEMW item = {};
    item.mask = LVIF_TEXT;
    item.iItem = index;
    item.pszText = const_cast<wchar_t*>(m_rows[index].label.c_str());
    const int actual = static_cast<int>(::SendMessageW(
        m_hList, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&item)));
    if (actual < 0)
    {
        m_rows.erase(m_rows.begin() + index);
        return -1;
    }

    FillListItem(actual);
    return actual;
}

void ContextMenuDialog::RemoveRow(int index)
{
    if (index < 0 || index >= static_cast<int>(m_rows.size())) return;
    ::SendMessageW(m_hList, LVM_DELETEITEM, index, 0);
    m_rows.erase(m_rows.begin() + index);
}

void ContextMenuDialog::Commit()
{
    const std::wstring sceneKey = SceneKeyOf(m_scene);

    std::vector<std::wstring> builtins;
    // 隐藏内置项时，列表里没有内置行；内置清单沿用原有配置，不据此重建，
    // 避免把右键菜单里的内置项配置误清空。
    if (m_hideBuiltin)
    {
        const auto existing = m_layout.scenes.find(sceneKey);
        builtins = (existing != m_layout.scenes.end())
                       ? existing->second : DefaultMenuOrder(m_scene);
    }
    std::vector<ThirdPartySelection> third;
    std::vector<CustomAction> actions;
    bool needActionsToken = false;

    for (size_t i = 0; i < m_rows.size(); ++i)
    {
        const Row& row = m_rows[i];
        const bool checked = ListView_GetCheckState(m_hList, static_cast<int>(i)) != FALSE;

        switch (row.kind)
        {
        case Row::Kind::Separator:
            if (!checked) break;
            if (row.section == 0)
            {
                if (!builtins.empty() && builtins.back() != L"sep")
                {
                    builtins.push_back(L"sep");
                }
            }
            else if (row.section == 1)
            {
                ThirdPartySelection selection;
                selection.key = L"sep";
                third.push_back(std::move(selection));
            }
            break;

        case Row::Kind::Builtin:
            if (checked) builtins.push_back(row.id);
            break;

        case Row::Kind::ThirdParty:
            if (checked)
            {
                ThirdPartySelection selection;
                selection.key = row.key;
                selection.appName = row.appName;
                selection.source = row.source;
                third.push_back(std::move(selection));
                needActionsToken = true;
            }
            break;

        case Row::Kind::Manual:
        {
            // 手动程序即使取消勾选也保留在配置里，只置 enabled=false
            for (const CustomAction& action : m_layout.actions)
            {
                if (action.id == row.id)
                {
                    CustomAction copy = action;
                    copy.enabled = checked;
                    copy.order = static_cast<int>(actions.size()) * 10;
                    actions.push_back(std::move(copy));
                    if (checked) needActionsToken = true;
                    break;
                }
            }
            break;
        }
        }
    }

    // 重建出来的内置清单才需要折叠首尾多余分隔线；沿用的原清单不做清理。
    if (!m_hideBuiltin)
    {
        while (!builtins.empty() && builtins.back() == L"sep")
        {
            builtins.pop_back();
        }
    }

    for (const Row& row : m_rows)
    {
        const std::wstring key = RowAliasKey(row);
        if (key.empty()) continue;

        const std::wstring alias = TrimText(row.alias);
        const std::wstring defaultName = TrimText(RowDefaultName(row));
        if (alias.empty() || alias == defaultName)
        {
            m_layout.aliases.erase(key);
        }
        else
        {
            m_layout.aliases[key] = alias;
        }
    }

    if (!m_hideBuiltin)
    {
        // 第三/手动的插入点：在内置属性之前；没有属性就放末尾
        const size_t actionsPos = std::find(builtins.begin(), builtins.end(), L"actions") - builtins.begin();
        if (actionsPos < builtins.size())
        {
            builtins.erase(builtins.begin() + actionsPos);
        }
    }
    if (needActionsToken &&
        std::find(builtins.begin(), builtins.end(), L"actions") == builtins.end())
    {
        auto properties = std::find(builtins.begin(), builtins.end(), L"properties");
        builtins.insert(properties, L"actions");
    }

    // 回收站专属项（还原 / 清空回收站 / 还原所有项目）不进普通目录配置清单，
    // 重建内置清单时只收界面勾选行，会把这三项剔掉，之后回收站右键不再显示。
    // 这里以原顺序清单为骨架：回收站专属项按原位置保底保留，普通内置项仍按勾选去留。
    {
        const auto existingIt = m_layout.scenes.find(sceneKey);
        if (existingIt != m_layout.scenes.end())
        {
            // 本次界面勾选后保留下来的内置项（去重）
            std::vector<std::wstring> kept;
            for (const std::wstring& token : builtins)
            {
                if (std::find(kept.begin(), kept.end(), token) == kept.end())
                {
                    kept.push_back(token);
                }
            }

            std::vector<std::wstring> rebuilt;
            auto pushOnce = [&rebuilt](const std::wstring& token)
            {
                if (std::find(rebuilt.begin(), rebuilt.end(), token) == rebuilt.end())
                {
                    rebuilt.push_back(token);
                }
            };

            for (const std::wstring& oldToken : existingIt->second)
            {
                if (IsRecycleBinBuiltin(oldToken))
                {
                    pushOnce(oldToken);          // 回收站专属项：原位保底
                }
                else if (oldToken == L"sep")
                {
                    // 分隔线是位置占位符、可以有多根：按原骨架位置逐根保留，
                    // 不参与 kept 匹配和按值去重，否则多根会被折叠成一根。
                    rebuilt.push_back(oldToken);
                }
                else if (std::find(kept.begin(), kept.end(), oldToken) != kept.end())
                {
                    pushOnce(oldToken);          // 普通内置项：勾选保留才留
                }
            }
            // 兜底：保留清单里有、但原骨架里没有的项，追加在后（正常不会走到）；
            // 分隔线跟随骨架，不在兜底里追加到末尾。
            for (const std::wstring& token : kept)
            {
                if (token == L"sep") continue;
                pushOnce(token);
            }

            builtins = std::move(rebuilt);
        }
    }

    m_layout.scenes[sceneKey] = std::move(builtins);
    m_layout.thirdParty[sceneKey] = std::move(third);
    m_layout.actions = std::move(actions);
}

void ContextMenuDialog::OnSceneChanged(MenuScene target)
{
    if (m_hAliasEdit != nullptr) CommitAliasEdit();
    Commit();
    if (m_scene == target) return;
    m_scene = target;
    ReloadScene();

    // 选项卡选中态变化，重绘四个按钮
    for (HWND tab : m_hSceneTabs) ::InvalidateRect(tab, nullptr, FALSE);
}

void ContextMenuDialog::OnSceneTabClicked(int index)
{
    OnSceneChanged(SceneAtTab(index));
}

void ContextMenuDialog::OnHideBuiltinChanged()
{
    if (m_hAliasEdit != nullptr) CommitAliasEdit();
    Commit();
    m_hideBuiltin = ::SendMessageW(m_hCheckHideBuiltin, BM_GETCHECK, 0, 0) == BST_CHECKED;
    ReloadScene();
}

// 跨全部四个场景，把探测到的某一来源（0 经典 / 1 现代）第三方项批量勾选或取消。
//   check=true ：补齐该来源在各场景出现的第三方项（已勾的保留，未配置的追加）；
//   check=false：移除该来源的条目，另一来源、内置项、手动程序、分隔线都不动。
void ContextMenuDialog::ApplySourceBatch(int source, bool check)
{
    if (m_hAliasEdit != nullptr) CommitAliasEdit();

    static const MenuScene kAllScenes[] = {
        MenuScene::Background, MenuScene::File,
        MenuScene::Folder, MenuScene::Multiple };

    for (MenuScene scene : kAllScenes)
    {
        const std::wstring sceneKey = SceneKeyOf(scene);
        const unsigned sceneBit = 1u << static_cast<unsigned>(scene);
        auto& list = m_layout.thirdParty[sceneKey];

        if (check)
        {
            for (const shell::AppSourceRow& app : shell::CachedAppSourceRows())
            {
                if (static_cast<int>(app.source) != source) continue;
                if ((app.scenes & sceneBit) == 0) continue;

                const bool exists = std::any_of(
                    list.begin(), list.end(),
                    [&app](const ThirdPartySelection& sel) { return sel.key == app.key; });
                if (exists) continue;

                ThirdPartySelection selection;
                selection.key = app.key;
                selection.appName = app.appName;
                selection.source = source;
                list.push_back(std::move(selection));
            }
        }
        else
        {
            list.erase(
                std::remove_if(list.begin(), list.end(),
                    [source](const ThirdPartySelection& sel) {
                        return sel.source == source;
                    }),
                list.end());
        }
    }

    ReloadScene();
}

// 自绘一个场景选项卡：选中项白底深字 + 底部蓝色指示条；未选中浅灰底灰字。
void ContextMenuDialog::DrawSceneTab(LPDRAWITEMSTRUCT dis)
{
    if (dis == nullptr || dis->hDC == nullptr) return;

    const int index = static_cast<int>(dis->CtlID) - kIdSceneTab0;
    const bool active = (SceneAtTab(index) == m_scene);
    const RECT rc = dis->rcItem;

    const COLORREF fill = active ? RGB(255, 255, 255) : RGB(244, 245, 247);
    const COLORREF textColor = active ? RGB(32, 32, 32) : RGB(96, 103, 111);

    HBRUSH brush = ::CreateSolidBrush(fill);
    ::FillRect(dis->hDC, &rc, brush);
    ::DeleteObject(brush);

    if (active)
    {
        HPEN pen = ::CreatePen(PS_SOLID, Scale(2), RGB(0, 103, 192));
        HPEN oldPen = static_cast<HPEN>(::SelectObject(dis->hDC, pen));
        ::MoveToEx(dis->hDC, rc.left, rc.bottom - Scale(1), nullptr);
        ::LineTo(dis->hDC, rc.right, rc.bottom - Scale(1));
        ::SelectObject(dis->hDC, oldPen);
        ::DeleteObject(pen);
    }

    RECT textRc = rc;
    textRc.left += Scale(10);
    textRc.right -= Scale(10);
    ::SetBkMode(dis->hDC, TRANSPARENT);
    ::SetTextColor(dis->hDC, textColor);
    HGDIOBJ oldFont = ::SelectObject(dis->hDC, m_font);
    ::DrawTextW(dis->hDC, SceneTitle(SceneAtTab(index)).c_str(), -1, &textRc,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    ::SelectObject(dis->hDC, oldFont);
}

// ============================================================================
// 按钮
// ============================================================================

void ContextMenuDialog::MoveRow(int delta)
{
    if (m_rows.empty()) return;
    SyncRowChecks();

    const int selected = ListView_GetNextItem(m_hList, -1, LVNI_SELECTED);
    if (selected < 0) return;

    const int target = selected + delta;
    if (target < 0 || target >= static_cast<int>(m_rows.size())) return;

    const int fromSection = SectionOf(m_rows[selected]);
    const int toSection = SectionOf(m_rows[target]);
    if (fromSection != toSection)
    {
        // 普通项不跨区；分隔线可以在内置区和第三方区之间移动
        if (m_rows[selected].kind != Row::Kind::Separator || toSection == 2)
        {
            return;
        }
        m_rows[selected].section = toSection;
        m_rows[selected].note = toSection == 1 ? L"第三方 · 分隔线" : L"分隔线";
    }

    std::swap(m_rows[selected], m_rows[target]);
    FillListItem(selected);
    FillListItem(target);

    ListView_SetItemState(m_hList, target, LVIS_SELECTED | LVIS_FOCUSED,
                          LVIS_SELECTED | LVIS_FOCUSED);
    ListView_EnsureVisible(m_hList, target, FALSE);
}

void ContextMenuDialog::AddProgram()
{
    wchar_t file[MAX_PATH] = {};

    OPENFILENAMEW dialog = {};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = m_hWnd;
    dialog.lpstrFilter = L"程序 (*.exe)\0*.exe\0所有文件 (*.*)\0*.*\0\0";
    dialog.lpstrFile = file;
    dialog.nMaxFile = MAX_PATH;
    dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;

    if (!::GetOpenFileNameW(&dialog)) return;

    const std::wstring program = file;
    if (!FileExists(program)) return;

    CustomAction action;
    action.id        = NewActionId(m_layout);
    action.title     = L"用 " + FileStem(program) + L" 打开";
    action.program   = program;
    action.arguments = L"%1";
    action.startIn   = L"%dir%";
    action.scenes    = SceneBitFile | SceneBitFolder | SceneBitMultiple;
    action.enabled   = true;
    action.order     = NextActionOrder(m_layout.actions);

    const std::wstring actionId = action.id;
    const std::wstring actionTitle = action.title;
    const bool actionEnabled = action.enabled;

    m_layout.actions.push_back(std::move(action));

    // 手动程序块在第三方块之后、属性之前；插到已有手动程序末尾。
    int insertAt = static_cast<int>(m_rows.size());
    bool sawManual = false;
    for (size_t i = 0; i < m_rows.size(); ++i)
    {
        if (m_rows[i].kind == Row::Kind::Manual)
        {
            insertAt = static_cast<int>(i) + 1;
            sawManual = true;
        }
    }
    if (!sawManual)
    {
        insertAt = static_cast<int>(m_rows.size());
        for (size_t i = 0; i < m_rows.size(); ++i)
        {
            if (m_rows[i].kind == Row::Kind::Builtin && m_rows[i].id == L"properties")
            {
                insertAt = static_cast<int>(i);
                break;
            }
        }
    }

    Row row;
    row.kind = Row::Kind::Manual;
    row.section = 2;
    row.id = actionId;
    row.label = actionTitle.empty() ? L"（未命名程序）" : actionTitle;
    row.note = L"手动程序";
    row.checked = actionEnabled;

    const int actual = InsertRow(insertAt, std::move(row));
    if (actual < 0) return;

    ListView_SetItemState(m_hList, actual, LVIS_SELECTED | LVIS_FOCUSED,
                          LVIS_SELECTED | LVIS_FOCUSED);
    ListView_EnsureVisible(m_hList, actual, FALSE);
}

void ContextMenuDialog::SyncRowChecks()
{
    for (size_t i = 0; i < m_rows.size(); ++i)
    {
        m_rows[i].checked =
            ListView_GetCheckState(m_hList, static_cast<int>(i)) != FALSE;
    }
}

void ContextMenuDialog::AddSeparator()
{
    SyncRowChecks();

    const int selected = ListView_GetNextItem(m_hList, -1, LVNI_SELECTED);

    int insertAt = static_cast<int>(m_rows.size());
    int section = 0;

    if (selected >= 0 && selected < static_cast<int>(m_rows.size()))
    {
        section = SectionOf(m_rows[selected]);
        if (section == 2)
        {
            // 手动程序区没有分隔线模型：放到第三方块末尾（手动块之前）
            section = 1;
            insertAt = static_cast<int>(m_rows.size());
            for (size_t i = 0; i < m_rows.size(); ++i)
            {
                if (SectionOf(m_rows[i]) == 2)
                {
                    insertAt = static_cast<int>(i);
                    break;
                }
            }
        }
        else
        {
            insertAt = selected + 1;
        }
    }
    else
    {
        // 没选中：插到第三方/手动块前面；没有就插在属性前面/末尾
        section = 0;
        for (size_t i = 0; i < m_rows.size(); ++i)
        {
            if (SectionOf(m_rows[i]) > 0)
            {
                insertAt = static_cast<int>(i);
                section = 1;
                break;
            }
        }
        if (section == 0)
        {
            for (size_t i = 0; i < m_rows.size(); ++i)
            {
                if (m_rows[i].kind == Row::Kind::Builtin && m_rows[i].id == L"properties")
                {
                    insertAt = static_cast<int>(i);
                    break;
                }
            }
        }
    }

    Row separator;
    separator.kind = Row::Kind::Separator;
    separator.section = section;
    separator.label = L"──────── 分隔线 ────────";
    separator.note = section == 1 ? L"第三方 · 分隔线" : L"分隔线";
    separator.checked = true;

    const int actual = InsertRow(insertAt, std::move(separator));
    if (actual < 0) return;

    ListView_SetItemState(m_hList, actual, LVIS_SELECTED | LVIS_FOCUSED,
                          LVIS_SELECTED | LVIS_FOCUSED);
    ListView_EnsureVisible(m_hList, actual, FALSE);
}

void ContextMenuDialog::DeleteRow()
{
    const int selected = ListView_GetNextItem(m_hList, -1, LVNI_SELECTED);
    if (selected < 0 || selected >= static_cast<int>(m_rows.size())) return;

    SyncRowChecks();

    const Row& row = m_rows[selected];
    if (row.kind == Row::Kind::Separator)
    {
        RemoveRow(selected);
        const int next = std::min(selected, static_cast<int>(m_rows.size()) - 1);
        if (next >= 0)
        {
            ListView_SetItemState(m_hList, next, LVIS_SELECTED | LVIS_FOCUSED,
                                  LVIS_SELECTED | LVIS_FOCUSED);
        }
        return;
    }

    if (row.kind != Row::Kind::Manual)
    {
        // 第三方靠取消勾选；内置项不能删
        MessageBeep(MB_ICONINFORMATION);
        return;
    }

    const std::wstring id = row.id;
    m_layout.actions.erase(
        std::remove_if(m_layout.actions.begin(), m_layout.actions.end(),
                       [&id](const CustomAction& action) { return action.id == id; }),
        m_layout.actions.end());

    RemoveRow(selected);
    const int next = std::min(selected, static_cast<int>(m_rows.size()) - 1);
    if (next >= 0)
    {
        ListView_SetItemState(m_hList, next, LVIS_SELECTED | LVIS_FOCUSED,
                              LVIS_SELECTED | LVIS_FOCUSED);
    }
}

void ContextMenuDialog::RestoreDefaults()
{
    m_layout.scenes[SceneKeyOf(m_scene)] = DefaultMenuOrder(m_scene);
    m_layout.thirdParty[SceneKeyOf(m_scene)].clear();
    ReloadScene();
}

void ContextMenuDialog::Save()
{
    if (m_hAliasEdit != nullptr) CommitAliasEdit();
    Commit();

    if (!SaveMenuLayout(m_layout))
    {
        ::MessageBoxW(m_hWnd, L"保存失败：%APPDATA%\\FileExplorer\\context-menu.json 写不进去。\n"
                              L"请检查目录权限后重试。",
                      L"自定义右键菜单", MB_OK | MB_ICONERROR);
        return;
    }

    InvalidateMenuLayoutCache();
    Logger::Info(L"自定义右键菜单：已保存，第三方 " +
                 std::to_wstring(m_layout.thirdParty[SceneKeyOf(m_scene)].size()) +
                 L" 条（当前场景），手动程序 " +
                 std::to_wstring(m_layout.actions.size()) + L" 个");

    m_saved = true;
    ::DestroyWindow(m_hWnd);
}

void ContextMenuDialog::Cancel()
{
    CancelAliasEdit();
    ::DestroyWindow(m_hWnd);
}

// ============================================================================
// 消息
// ============================================================================

LRESULT ContextMenuDialog::HandleMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_ERASEBKGND:
    {
        HDC dc = reinterpret_cast<HDC>(wParam);
        RECT rect = {};
        ::GetClientRect(hWnd, &rect);
        ::FillRect(dc, &rect, reinterpret_cast<HBRUSH>(::GetStockObject(WHITE_BRUSH)));
        return 1;
    }

    case WM_PAINT:
    {
        PAINTSTRUCT paint = {};
        HDC dc = ::BeginPaint(hWnd, &paint);
        RECT rect = {};
        ::GetClientRect(hWnd, &rect);
        ::FillRect(dc, &rect, reinterpret_cast<HBRUSH>(::GetStockObject(WHITE_BRUSH)));
        DrawHint(dc);
        for (FlatButton& btn : m_buttons) DrawButton(dc, btn);
        ::EndPaint(hWnd, &paint);
        return 0;
    }

    case WM_CTLCOLORSTATIC:
    {
        HDC dc = reinterpret_cast<HDC>(wParam);
        ::SetBkMode(dc, TRANSPARENT);
        ::SetTextColor(dc, RGB(31, 35, 40));
        return reinterpret_cast<LRESULT>(::GetStockObject(WHITE_BRUSH));
    }

    // ---- 底部自绘按钮：悬停 / 按下命中跟踪 ----
    case WM_MOUSEMOVE:
    {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        FlatButton* over = ButtonAt(pt);
        for (FlatButton& btn : m_buttons)
        {
            const bool hot = (&btn == over);
            if (hot != btn.hot)
            {
                btn.hot = hot;
                ::InvalidateRect(hWnd, &btn.rect, FALSE);
            }
        }

        if (!m_trackingLeave)
        {
            TRACKMOUSEEVENT track = {};
            track.cbSize    = sizeof(track);
            track.dwFlags   = TME_LEAVE;
            track.hwndTrack = hWnd;
            ::TrackMouseEvent(&track);
            m_trackingLeave = true;
        }
        return 0;
    }

    case WM_MOUSELEAVE:
    {
        m_trackingLeave = false;
        for (FlatButton& btn : m_buttons)
        {
            if (btn.hot || btn.pressed)
            {
                btn.hot = false;
                btn.pressed = false;
                ::InvalidateRect(hWnd, &btn.rect, FALSE);
            }
        }
        return 0;
    }

    case WM_LBUTTONDOWN:
    {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        FlatButton* btn = ButtonAt(pt);
        if (btn != nullptr)
        {
            btn->pressed = true;
            ::InvalidateRect(hWnd, &btn->rect, FALSE);
        }
        return 0;
    }

    case WM_LBUTTONUP:
    {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        for (FlatButton& btn : m_buttons)
        {
            if (!btn.pressed) continue;
            btn.pressed = false;
            ::InvalidateRect(hWnd, &btn.rect, FALSE);
            // 按下去后拖出按钮再松开，不触发
            if (::PtInRect(&btn.rect, pt)) ActivateButton(btn.id);
        }
        return 0;
    }

    case kMsgCommitAlias:
        if (wParam == 1) CommitAliasEdit(true);
        else if (wParam == 2) CommitAliasEdit(false);
        else CancelAliasEdit();
        return 0;

    case WM_NOTIFY:
    {
        NMHDR* header = reinterpret_cast<NMHDR*>(lParam);
        if (header != nullptr && header->hwndFrom == m_hList &&
            header->code == NM_DBLCLK)
        {
            // 延迟一拍：双击的第二次 mouse-up 还会回到列表，
            // 立刻建 EDIT 会被那次松开抢走焦点并误提交。
            ::PostMessageW(hWnd, kMsgBeginAlias, 0, 0);
            return 0;
        }
        break;
    }

    case WM_DRAWITEM:
    {
        auto* dis = reinterpret_cast<LPDRAWITEMSTRUCT>(lParam);
        if (dis != nullptr && dis->CtlID >= kIdSceneTab0 &&
            dis->CtlID < kIdSceneTab0 + 4)
        {
            DrawSceneTab(dis);
            return TRUE;
        }
        break;
    }

    case kMsgBeginAlias:
        BeginAliasEdit();
        return 0;

    case WM_COMMAND:
    {
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);

        // 选项卡按钮：点击即切换场景（owner-draw 按钮，不依赖通知码）
        if (id >= kIdSceneTab0 && id < kIdSceneTab0 + 4)
        {
            OnSceneTabClicked(id - kIdSceneTab0);
            return 0;
        }

        if (code != BN_CLICKED) break;

        switch (id)
        {
        case kIdCheckClassic:
            ApplySourceBatch(0, ::SendMessageW(m_hCheckClassic, BM_GETCHECK, 0, 0) == BST_CHECKED);
            break;
        case kIdCheckModern:
            ApplySourceBatch(1, ::SendMessageW(m_hCheckModern, BM_GETCHECK, 0, 0) == BST_CHECKED);
            break;
        case kIdCheckHideBuiltin:
            OnHideBuiltinChanged();
            break;
        default: break;
        }
        return 0;
    }

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE)
        {
            Cancel();
            return 0;
        }
        break;

    case WM_CLOSE:
        Cancel();
        return 0;

    case WM_DESTROY:
        CancelAliasEdit();
        break;

    default:
        break;
    }

    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}

} // namespace ui
