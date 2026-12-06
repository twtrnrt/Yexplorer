// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/ui/DisplayDefaultsDialog.cpp
//
// 「默认显示方式」配置窗口的实现。界面说明见 DisplayDefaultsDialog.h。
// ============================================================================

#include "ui/DisplayDefaultsDialog.h"

#include "core/Logger.h"

#include <windows.h>
#include <commctrl.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <uxtheme.h>

#include <algorithm>
#include <string>

#pragma comment(lib, "uxtheme.lib")

namespace ui
{

namespace
{

const wchar_t* const kClassName = L"FileExplorerDisplayDefaultsDialog";

// 客户区尺寸（逻辑像素）
const int kDialogWidth  = 620;
const int kDialogHeight = 430;
const int kPadding      = 14;

// 视图档位（与 FileListView::ViewMode 枚举顺序一致，下拉索引即枚举值）
const wchar_t* const kViewOptions[] =
{
    L"大图标",
    L"小图标",
    L"列表",
    L"详细信息",
    L"平铺",
    L"大图标 96",
    L"大图标 128",
    L"大图标 256",
};

// 排序列（索引即 m_sortColumn：0 名称 1 日期 2 类型 3 大小）
const wchar_t* const kSortColumnOptions[] =
{
    L"名称",
    L"修改日期",
    L"类型",
    L"大小",
};

// 方向（索引 0 = 升序，1 = 降序）
const wchar_t* const kSortOrderOptions[] =
{
    L"升序",
    L"降序",
};

// 分组依据（索引即 core::GroupBy 值）
const wchar_t* const kGroupOptions[] =
{
    L"不分组",
    L"按类型",
    L"按日期",
    L"按名称首字母",
    L"按大小",
};

// 内置位置的显示名
std::wstring BuiltinName(const std::wstring& key)
{
    if (key == core::kDisplayKeyGlobal)        return L"全局（未单独配置的位置）";
    if (key == core::kDisplayKeyThisPc)       return L"此电脑";
    if (key == core::kDisplayKeyControlPanel) return L"控制面板";
    if (key == core::kDisplayKeyDownloads)    return L"下载";
    if (key == core::kDisplayKeyRecycleBin)   return L"回收站";
    return std::wstring();
}

} // namespace

// ============================================================================
// 构造 / 析构
// ============================================================================

DisplayDefaultsDialog::DisplayDefaultsDialog(HWND owner)
    : m_hOwner(owner)
{
    SetDpiSource(owner);
}

DisplayDefaultsDialog::~DisplayDefaultsDialog()
{
    if (m_font != nullptr)
    {
        ::DeleteObject(m_font);
        m_font = nullptr;
    }
}

bool DisplayDefaultsDialog::EnsureClassRegistered()
{
    static bool registered = false;
    if (registered)
    {
        return true;
    }

    if (!RegisterWindowClass(kClassName, ::GetModuleHandleW(nullptr), CS_HREDRAW | CS_VREDRAW))
    {
        return false;
    }

    registered = true;
    return true;
}

// ============================================================================
// 显示（模态）
// ============================================================================

bool DisplayDefaultsDialog::ShowModal()
{
    // 拷一份工作副本，确定才写回
    m_items = core::Settings::Instance().DisplayDefaults();
    m_selected = m_items.empty() ? -1 : 0;

    if (!CreateDialogWindow())
    {
        return false;
    }

    RunModalLoop(m_hOwner);
    return m_confirmed;
}

bool DisplayDefaultsDialog::CreateDialogWindow()
{
    if (!EnsureClassRegistered())
    {
        return false;
    }

    NONCLIENTMETRICSW metrics = {};
    metrics.cbSize = sizeof(metrics);
    if (::SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0))
    {
        m_font = ::CreateFontIndirectW(&metrics.lfMessageFont);
    }
    if (m_font == nullptr)
    {
        m_font = static_cast<HFONT>(::GetStockObject(DEFAULT_GUI_FONT));
    }

    int dpi = ::GetDpiForWindow(m_hOwner != nullptr ? m_hOwner : ::GetDesktopWindow());
    if (dpi <= 0)
    {
        dpi = 96;
    }

    RECT windowRect = { 0, 0, ::MulDiv(kDialogWidth, dpi, 96), ::MulDiv(kDialogHeight, dpi, 96) };
    ::AdjustWindowRectEx(&windowRect, WS_POPUP | WS_CAPTION | WS_SYSMENU, FALSE,
                         WS_EX_DLGMODALFRAME);

    const int width  = windowRect.right - windowRect.left;
    const int height = windowRect.bottom - windowRect.top;

    RECT ownerRect = {};
    if (m_hOwner != nullptr)
    {
        ::GetWindowRect(m_hOwner, &ownerRect);
    }

    int x = ownerRect.left + ((ownerRect.right - ownerRect.left) - width) / 2;
    int y = ownerRect.top  + ((ownerRect.bottom - ownerRect.top) - height) / 2;

    RECT workArea = {};
    if (::SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0))
    {
        if (x + width > workArea.right)  { x = workArea.right - width; }
        if (y + height > workArea.bottom) { y = workArea.bottom - height; }
        if (x < workArea.left)           { x = workArea.left; }
        if (y < workArea.top)            { y = workArea.top; }
    }

    m_hWnd = ::CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT,
                               kClassName,
                               L"默认显示方式",
                               WS_POPUP | WS_CAPTION | WS_SYSMENU,
                               x, y, width, height,
                               m_hOwner,
                               nullptr,
                               ::GetModuleHandleW(nullptr),
                               this);

    if (m_hWnd == nullptr)
    {
        Logger::Error(L"默认显示方式窗口创建失败");
        return false;
    }

    CreateControls();
    Layout();
    ReloadList();
    FillControlsFromSelection();
    return true;
}

// ----------------------------------------------------------------------------
// 控件创建
// ----------------------------------------------------------------------------

void DisplayDefaultsDialog::CreateControls()
{
    auto makeCombo = [this](ControlId id) -> HWND
    {
        HWND combo = ::CreateWindowExW(0, L"COMBOBOX", nullptr,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
            0, 0, 0, 0, m_hWnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            ::GetModuleHandleW(nullptr), nullptr);
        if (combo != nullptr)
        {
            ::SendMessageW(combo, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
            ::SetWindowTheme(combo, L"Explorer", nullptr);
        }
        return combo;
    };

    auto makeButton = [this](const wchar_t* text, ControlId id) -> HWND
    {
        HWND btn = ::CreateWindowExW(0, L"BUTTON", text,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            0, 0, 0, 0, m_hWnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            ::GetModuleHandleW(nullptr), nullptr);
        if (btn != nullptr)
        {
            ::SendMessageW(btn, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
        }
        return btn;
    };

    m_hList = ::CreateWindowExW(0, L"LISTBOX", nullptr,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_HASSTRINGS,
        0, 0, 0, 0, m_hWnd,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(IdList)),
        ::GetModuleHandleW(nullptr), nullptr);
    if (m_hList != nullptr)
    {
        ::SendMessageW(m_hList, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
    }

    m_hFixed = ::CreateWindowExW(0, L"BUTTON", L"固定（自动记忆右键修改）",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
        0, 0, 0, 0, m_hWnd,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(IdFixed)),
        ::GetModuleHandleW(nullptr), nullptr);
    if (m_hFixed != nullptr)
    {
        ::SendMessageW(m_hFixed, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
    }

    m_hView       = makeCombo(IdView);
    m_hSortColumn = makeCombo(IdSortColumn);
    m_hSortOrder  = makeCombo(IdSortOrder);
    m_hGroup      = makeCombo(IdGroup);

    for (const wchar_t* opt : kViewOptions)
    {
        ::SendMessageW(m_hView, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(opt));
    }
    for (const wchar_t* opt : kSortColumnOptions)
    {
        ::SendMessageW(m_hSortColumn, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(opt));
    }
    for (const wchar_t* opt : kSortOrderOptions)
    {
        ::SendMessageW(m_hSortOrder, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(opt));
    }
    for (const wchar_t* opt : kGroupOptions)
    {
        ::SendMessageW(m_hGroup, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(opt));
    }

    m_hAdd    = makeButton(L"+ 添加目录", IdAdd);
    m_hRemove = makeButton(L"删除条目", IdRemove);
    m_hOk     = makeButton(L"确定", IdOk);
    m_hCancel = makeButton(L"取消", IdCancel);
}

// ----------------------------------------------------------------------------
// 布局
// ----------------------------------------------------------------------------

void DisplayDefaultsDialog::Layout()
{
    RECT clientRect = {};
    ::GetClientRect(m_hWnd, &clientRect);
    const int width = clientRect.right - clientRect.left;

    const int listW    = Scale(230);
    const int rightX   = kPadding + listW + Scale(14);
    const int rightW    = width - rightX - kPadding;
    const int btnH      = Scale(28);
    const int rowGap    = Scale(14);

    // 左侧列表
    ::MoveWindow(m_hList, kPadding, kPadding, listW,
                 clientRect.bottom - kPadding - btnH - rowGap, TRUE);

    // 右侧各行
    int y = kPadding;
    ::MoveWindow(m_hFixed, rightX, y, rightW, btnH, TRUE);

    y += btnH + rowGap;
    ::MoveWindow(m_hView, rightX, y, rightW, btnH, TRUE);

    y += btnH + rowGap;
    ::MoveWindow(m_hSortColumn, rightX, y, rightW, btnH, TRUE);

    y += btnH + rowGap;
    ::MoveWindow(m_hSortOrder, rightX, y, rightW, btnH, TRUE);

    y += btnH + rowGap;
    ::MoveWindow(m_hGroup, rightX, y, rightW, btnH, TRUE);

    // 底部按钮
    const int bottomY = clientRect.bottom - kPadding - btnH;
    ::MoveWindow(m_hAdd,    kPadding, bottomY, Scale(96), btnH, TRUE);
    ::MoveWindow(m_hRemove, kPadding + Scale(104), bottomY, Scale(96), btnH, TRUE);

    const int okW = Scale(80);
    ::MoveWindow(m_hOk,     width - kPadding - okW * 2 - Scale(10), bottomY, okW, btnH, TRUE);
    ::MoveWindow(m_hCancel, width - kPadding - okW, bottomY, okW, btnH, TRUE);
}

// ----------------------------------------------------------------------------
// 条目显示名 / 禁用判断
// ----------------------------------------------------------------------------

std::wstring DisplayDefaultsDialog::DisplayNameOf(const core::DisplayDefault& item)
{
    const std::wstring builtin = BuiltinName(item.key);
    return builtin.empty() ? item.key : builtin;
}

bool DisplayDefaultsDialog::SortDisabledForKey(const std::wstring& key)
{
    // 此电脑是分组视图，不参与按列排序（和主窗口 IsSortDisabledHere 一致）
    return key == core::kDisplayKeyThisPc;
}

bool DisplayDefaultsDialog::GroupDisabledForKey(const std::wstring& key)
{
    // 分组只对普通磁盘目录 + 回收站生效；此电脑 / 控制面板这类虚拟位置不分组。
    // 回收站按「删除日期」分组，已纳入可用范围。
    return key == core::kDisplayKeyThisPc ||
           key == core::kDisplayKeyControlPanel;
}

// ----------------------------------------------------------------------------
// 工作副本 ↔ 控件
// ----------------------------------------------------------------------------

void DisplayDefaultsDialog::ReloadList()
{
    ::SendMessageW(m_hList, LB_RESETCONTENT, 0, 0);
    for (const auto& item : m_items)
    {
        ::SendMessageW(m_hList, LB_ADDSTRING, 0,
                        reinterpret_cast<LPARAM>(DisplayNameOf(item).c_str()));
    }
    if (m_selected >= 0 && m_selected < static_cast<int>(m_items.size()))
    {
        ::SendMessageW(m_hList, LB_SETCURSEL, m_selected, 0);
    }
}

void DisplayDefaultsDialog::FillControlsFromSelection()
{
    const bool has = m_selected >= 0 && m_selected < static_cast<int>(m_items.size());
    const core::DisplayDefault* item = has ? &m_items[m_selected] : nullptr;

    ::EnableWindow(m_hFixed,    item != nullptr);
    ::EnableWindow(m_hView,     item != nullptr);
    ::EnableWindow(m_hSortColumn, item != nullptr);
    ::EnableWindow(m_hSortOrder,  item != nullptr);
    ::EnableWindow(m_hGroup,     item != nullptr);
    ::EnableWindow(m_hRemove,    item != nullptr && !item->builtin);

    if (item == nullptr)
    {
        ::SendMessageW(m_hFixed, BM_SETCHECK, BST_UNCHECKED, 0);
        ::SendMessageW(m_hView, CB_SETCURSEL, static_cast<WPARAM>(-1), 0);
        ::SendMessageW(m_hSortColumn, CB_SETCURSEL, static_cast<WPARAM>(-1), 0);
        ::SendMessageW(m_hSortOrder, CB_SETCURSEL, static_cast<WPARAM>(-1), 0);
        ::SendMessageW(m_hGroup, CB_SETCURSEL, static_cast<WPARAM>(-1), 0);
        return;
    }

    ::SendMessageW(m_hFixed, BM_SETCHECK, item->fixed ? BST_CHECKED : BST_UNCHECKED, 0);
    ::SendMessageW(m_hView, CB_SETCURSEL, static_cast<WPARAM>(item->viewMode), 0);
    ::SendMessageW(m_hSortColumn, CB_SETCURSEL, static_cast<WPARAM>(item->sortColumn), 0);
    ::SendMessageW(m_hSortOrder, CB_SETCURSEL, item->sortAscending ? 0 : 1, 0);
    ::SendMessageW(m_hGroup, CB_SETCURSEL, static_cast<WPARAM>(item->groupBy), 0);

    // 不支持排序 / 分组的位置，对应下拉禁用
    ::EnableWindow(m_hSortColumn, !SortDisabledForKey(item->key));
    ::EnableWindow(m_hSortOrder,  !SortDisabledForKey(item->key));
    ::EnableWindow(m_hGroup,      !GroupDisabledForKey(item->key));

    RefreshFixedLabel();
}

// 按固定勾选态刷新复选框括号说明：勾上=不记忆右键修改；不勾=自动记忆右键修改。
void DisplayDefaultsDialog::RefreshFixedLabel()
{
    if (m_hFixed == nullptr)
    {
        return;
    }

    const bool has = m_selected >= 0 && m_selected < static_cast<int>(m_items.size());
    const bool fixed = has && m_items[m_selected].fixed;
    ::SetWindowTextW(m_hFixed, fixed ? L"固定（不记忆右键修改）"
                                     : L"固定（自动记忆右键修改）");
}

void DisplayDefaultsDialog::SaveControlsToSelection()
{
    if (m_selected < 0 || m_selected >= static_cast<int>(m_items.size()))
    {
        return;
    }
    core::DisplayDefault& item = m_items[m_selected];

    item.fixed = ::SendMessageW(m_hFixed, BM_GETCHECK, 0, 0) == BST_CHECKED;

    const int viewSel = static_cast<int>(::SendMessageW(m_hView, CB_GETCURSEL, 0, 0));
    if (viewSel >= 0)
    {
        item.viewMode = viewSel;
    }

    const int colSel = static_cast<int>(::SendMessageW(m_hSortColumn, CB_GETCURSEL, 0, 0));
    if (colSel >= 0)
    {
        item.sortColumn = colSel;
    }

    const int orderSel = static_cast<int>(::SendMessageW(m_hSortOrder, CB_GETCURSEL, 0, 0));
    if (orderSel >= 0)
    {
        item.sortAscending = (orderSel == 0);
    }

    const int groupSel = static_cast<int>(::SendMessageW(m_hGroup, CB_GETCURSEL, 0, 0));
    if (groupSel >= 0)
    {
        item.groupBy = groupSel;
    }
}

// ----------------------------------------------------------------------------
// 添加 / 删除 / 写回
// ----------------------------------------------------------------------------

void DisplayDefaultsDialog::AddCustomFolder()
{
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&dialog))) || dialog == nullptr)
    {
        return;
    }

    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options)))
    {
        dialog->SetOptions((options | FOS_PICKFOLDERS) & ~FOS_FORCEFILESYSTEM);
    }
    dialog->SetTitle(L"选择要单独设置的目录");

    if (FAILED(dialog->Show(m_hWnd)))
    {
        dialog->Release();
        return;
    }

    std::wstring chosen;
    IShellItem* shellItem = nullptr;
    if (SUCCEEDED(dialog->GetResult(&shellItem)) && shellItem != nullptr)
    {
        PWSTR value = nullptr;
        if (SUCCEEDED(shellItem->GetDisplayName(SIGDN_FILESYSPATH, &value)) && value != nullptr)
        {
            chosen.assign(value);
            ::CoTaskMemFree(value);
        }
        else
        {
            value = nullptr;
            if (SUCCEEDED(shellItem->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &value)) &&
                value != nullptr)
            {
                chosen.assign(value);
                ::CoTaskMemFree(value);
            }
        }
        shellItem->Release();
    }
    dialog->Release();

    if (chosen.empty())
    {
        return;
    }

    // 已存在则切过去；否则追加一条默认条目
    for (size_t i = 0; i < m_items.size(); ++i)
    {
        if (::_wcsicmp(m_items[i].key.c_str(), chosen.c_str()) == 0)
        {
            m_selected = static_cast<int>(i);
            ReloadList();
            FillControlsFromSelection();
            return;
        }
    }

    core::DisplayDefault entry;
    entry.key          = chosen;
    entry.viewMode     = 3;   // 详细信息
    entry.sortColumn   = 0;   // 名称
    entry.sortAscending = true;
    entry.groupBy      = 0;   // 不分组
    entry.fixed        = true;  // 后加的自定义目录默认固定：右键改动只临时生效、不回写
    entry.builtin      = false;
    m_items.push_back(std::move(entry));

    m_selected = static_cast<int>(m_items.size()) - 1;
    ReloadList();
    FillControlsFromSelection();
}

void DisplayDefaultsDialog::RemoveSelected()
{
    if (m_selected < 0 || m_selected >= static_cast<int>(m_items.size()))
    {
        return;
    }
    if (m_items[m_selected].builtin)
    {
        return;  // 内置条目不可删
    }

    m_items.erase(m_items.begin() + m_selected);
    if (m_selected >= static_cast<int>(m_items.size()))
    {
        m_selected = static_cast<int>(m_items.size()) - 1;
    }
    ReloadList();
    FillControlsFromSelection();
}

void DisplayDefaultsDialog::SaveNow()
{
    auto& settings = core::Settings::Instance();

    // 先删掉工作副本里已不存在的自定义条目（内置保留）
    auto& table = settings.MutableDisplayDefaults();
    table.erase(
        std::remove_if(table.begin(), table.end(),
            [&](const core::DisplayDefault& existing)
            {
                if (existing.builtin)
                {
                    return false;
                }
                for (const auto& kept : m_items)
                {
                    if (::_wcsicmp(existing.key.c_str(), kept.key.c_str()) == 0)
                    {
                        return false;
                    }
                }
                return true;
            }),
        table.end());

    // 再 upsert 工作副本全部条目
    for (const auto& item : m_items)
    {
        settings.SetDisplayDefault(item);
    }

    settings.Save();
}

// ----------------------------------------------------------------------------
// 消息处理
// ----------------------------------------------------------------------------

LRESULT DisplayDefaultsDialog::HandleMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
    {
        PAINTSTRUCT ps = {};
        HDC dc = ::BeginPaint(hWnd, &ps);
        RECT rc = {};
        ::GetClientRect(hWnd, &rc);
        HBRUSH background = ::CreateSolidBrush(RGB(255, 255, 255));
        ::FillRect(dc, &rc, background);
        ::DeleteObject(background);
        ::EndPaint(hWnd, &ps);
        return 0;
    }

    case WM_CLOSE:
        ::DestroyWindow(hWnd);
        return 0;

    case WM_COMMAND:
    {
        const int controlId = static_cast<int>(LOWORD(wParam));
        const int notifyCode = static_cast<int>(HIWORD(wParam));

        switch (controlId)
        {
        case IdList:
            if (notifyCode == LBN_SELCHANGE)
            {
                SaveControlsToSelection();
                m_selected = static_cast<int>(::SendMessageW(m_hList, LB_GETCURSEL, 0, 0));
                FillControlsFromSelection();
            }
            break;

        case IdFixed:
            SaveControlsToSelection();
            RefreshFixedLabel();
            break;

        case IdView:
        case IdSortColumn:
        case IdSortOrder:
        case IdGroup:
            if (notifyCode == CBN_SELENDOK || notifyCode == CBN_SELCHANGE)
            {
                SaveControlsToSelection();
            }
            break;

        case IdAdd:
            AddCustomFolder();
            break;

        case IdRemove:
            RemoveSelected();
            break;

        case IdOk:
            SaveControlsToSelection();
            m_confirmed = true;
            SaveNow();
            ::DestroyWindow(hWnd);
            break;

        case IdCancel:
            ::DestroyWindow(hWnd);
            break;
        }
        return 0;
    }

    default:
        break;
    }

    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}

} // namespace ui
