// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/ui/OpenWithDialog.cpp
//
// 「打开方式」窗口的实现。界面说明见 OpenWithDialog.h。
//
// 几个关键决定：
//   1. 按钮自己画（跟主界面那种扁平的按钮保持一致）；
//   2. 列表整行自绘（LVS_OWNERDRAWFIXED）：图标、名字、默认标记、行尾 X 全部自己画；
//   3. 窗口无标题栏 / 无边框 / 无系统关闭按钮，外形全靠自绘面板；
//   4. 关闭途径：ESC、鼠标在窗外松开、窗口失焦。
// ============================================================================

#include "ui/OpenWithDialog.h"

#include "core/Logger.h"
#include "core/Settings.h"
#include "shell/ShellFolder.h"     // IsContainerExtension：压缩包要有「本程序」这一项
#include "shell/ShellOpenWith.h"
#include "ui/FlatDraw.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlwapi.h>
#include <shellapi.h>

#include <algorithm>

namespace ui
{

namespace
{

const wchar_t* const kClassName = L"FileExplorerOpenWithDialog";

const int kControlIdList = 2001;

// 窗口客户区尺寸（逻辑像素）
const int kDialogWidth  = 460;
const int kDialogHeight = 420;

const int kHintHeight   = 22;   // 列表上方那一行说明字
const int kPadding      = 14;
const int kButtonHeight = 28;

// 列表控件相对面板内缩 1 像素
const int kFrameInset   = 1;

// 列表行高（逻辑像素）：24px 图标 + 上下留白
const int kRowHeight = 36;

// 行尾 X 区域宽度、默认标记文字区域宽度（逻辑像素）
const int kXColumnWidth     = 40;
const int kDefaultTagWidth  = 56;

// 列表配色（对照参考窗口）
const COLORREF kRowLineColor        = RGB(232, 235, 239);
const COLORREF kRowSelectedColor   = RGB(232, 240, 254);   // 选中行的浅蓝底
const COLORREF kRowSelectedLine    = RGB(196, 214, 244);
const COLORREF kRowHoverColor      = RGB(242, 245, 249);   // 悬停未选中行的浅灰底
const COLORREF kRowTextColor        = RGB(31, 35, 40);
const COLORREF kRowDimmedText       = RGB(150, 150, 150);   // 已卸载的行标灰
const COLORREF kDefaultTagColor     = RGB(47, 111, 208);    // 「默认」文字蓝
const COLORREF kXColor             = RGB(120, 125, 132);
const COLORREF kXHotColor          = RGB(60, 64, 70);
const COLORREF kXHotBg             = RGB(228, 231, 236);   // 悬停在 X 上时，X 位置的高亮块底

// 底部提示文字灰
const COLORREF kHintTextColor = RGB(96, 103, 111);

// 行分隔线两端离表格左右边框的距离（用户要求 3 像素，别顶着边框）
const int kRowLineInset = 3;

} // namespace

// ============================================================================
// 构造 / 析构
// ============================================================================

OpenWithDialog::OpenWithDialog(HWND owner, shell::IconCache* icons)
    : m_hOwner(owner), m_icons(icons)
{
    SetDpiSource(owner);
}

OpenWithDialog::~OpenWithDialog()
{
    ReleaseRowIcons();

    if (m_font != nullptr)
    {
        ::DeleteObject(m_font);
        m_font = nullptr;
    }
}

// ============================================================================
// 窗口类
// ============================================================================

bool OpenWithDialog::EnsureClassRegistered()
{
    static bool registered = false;

    if (registered)
    {
        return true;
    }

    // CS_DBLCLKS：列表/按钮要能收到双击
    if (!RegisterWindowClass(kClassName, ::GetModuleHandleW(nullptr), CS_DBLCLKS))
    {
        return false;
    }

    registered = true;
    return true;
}

// ============================================================================
// 显示（模态）
// ============================================================================

void OpenWithDialog::ShowModal(const std::wstring& extension,
                               bool firstTime,
                               const std::wstring& filePath,
                               bool preferSelf)
{
    m_extension   = extension;
    m_filePath    = filePath;
    m_firstTime   = firstTime;
    m_preferSelf  = preferSelf;
    m_action      = Action::Close;
    m_selectedIndex = -1;
    m_hoverRow    = -1;

    // 从配置里拷一份工作副本（改完落盘才写回，改一半放弃也不影响配置）
    const core::OpenWithEntry* saved = core::Settings::Instance().FindOpenWith(m_extension);
    if (saved != nullptr)
    {
        m_entry = *saved;
    }
    else
    {
        m_entry = core::OpenWithEntry();
    }
    m_entry.ext = m_extension;

    // 账本里这个扩展名一条记录都没有，才算首次：从系统拉一次候选快照进账本。
    // 之后开窗只显示账本，不再自动同步系统。
    const bool ledgerEmpty = (saved == nullptr || saved->items.empty());

    // ---- 压缩包（容器）专用：候选里加一条「Yexplorer（本程序）」 ----
    if (m_preferSelf || shell::IsContainerExtension(m_extension))
    {
        core::OpenWithItem selfItem;
        selfItem.kind = L"self";

        // path 只用来取图标（本程序的 exe），身份串由 OpenWithKey 固定成 "self:yexplorer"
        wchar_t modulePath[MAX_PATH] = {};
        ::GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
        selfItem.path = modulePath;
        selfItem.name = L"Yexplorer";
        selfItem.alive = true;

        bool selfExists = false;
        for (const core::OpenWithItem& item : m_entry.items)
        {
            if (item.kind == L"self")
            {
                selfExists = true;
                break;
            }
        }

        if (!selfExists)
        {
            m_entry.items.insert(m_entry.items.begin(), selfItem);
        }
    }

    if (ledgerEmpty)
    {
        // 首次：拉一次系统候选落进账本快照
        RefreshCandidatesFromSystem();
        ProbeAll();

        // 账本还没默认：把系统当前默认程序记为账本默认，并选中那一行。
        // 不单独存一份"系统默认"快照——账本默认就是它。
        if (m_entry.defaultKey.empty())
        {
            core::OpenWithItem sysDefault;
            if (shell::QuerySystemDefault(m_extension, sysDefault))
            {
                const std::wstring sysKey = core::OpenWithKey(sysDefault);

                for (size_t i = 0; i < m_entry.items.size(); ++i)
                {
                    const core::OpenWithItem& item = m_entry.items[i];
                    const bool sameKey = (core::OpenWithKey(item) == sysKey);
                    const bool sameProgId = (!sysDefault.progId.empty() &&
                                             item.progId == sysDefault.progId);

                    if (sameKey || sameProgId)
                    {
                        m_entry.defaultKey = core::OpenWithKey(item);
                        m_selectedIndex   = static_cast<int>(i);
                        break;
                    }
                }
            }
        }

        SaveNow();
    }
    else
    {
        // 非首次：只探测存活，不重新拉系统候选
        ProbeAll();
    }

    if (!CreateDialogWindow())
    {
        return;
    }

    // 控件建好之后再回填列表（早于创建时 m_hList 为空，ReloadList 会直接返回）
    ReloadList();

    // ---- 模态循环（显示后把焦点给列表，键盘可以直接上下选）----
    // 不禁用主窗：弹窗按浮层处理，点到主窗 / 窗外失焦即自动关闭
    RunModalLoop(m_hOwner, m_hList, false);

    Logger::Info(L"打开方式窗口关闭：扩展名=" + m_extension + L"，程序 " +
                 std::to_wstring(m_entry.items.size()) + L" 个，默认=" +
                 (m_entry.defaultKey.empty() ? std::wstring(L"（未设置）")
                                             : m_entry.defaultKey));
}

bool OpenWithDialog::SelectedProgram(core::OpenWithItem& out) const
{
    if (m_selectedIndex < 0 || m_selectedIndex >= static_cast<int>(m_entry.items.size()))
    {
        return false;
    }

    out = m_entry.items[m_selectedIndex];
    return true;
}

// ============================================================================
// 把当前工作副本立刻写进配置文件
//
// 添加 / 删除 / 恢复默认 / 始终等账本改动即时落盘；仅一次、关闭不调这里。
// ============================================================================
void OpenWithDialog::SaveNow()
{
    if (m_extension.empty())
    {
        return;
    }

    core::Settings::Instance().EnsureOpenWith(m_extension) = m_entry;
    core::Settings::Instance().Save();
}

// ============================================================================
// 建窗
// ============================================================================

bool OpenWithDialog::CreateDialogWindow()
{
    if (!EnsureClassRegistered())
    {
        return false;
    }

    if (m_font == nullptr)
    {
        NONCLIENTMETRICSW metrics = {};
        metrics.cbSize = sizeof(metrics);
        if (::SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0))
        {
            m_font = ::CreateFontIndirectW(&metrics.lfMessageFont);
        }
    }

    const int width  = Scale(kDialogWidth);
    const int height = Scale(kDialogHeight);

    // 居中于主窗口
    RECT ownerRect = {};
    if (m_hOwner != nullptr)
    {
        ::GetWindowRect(m_hOwner, &ownerRect);
    }
    const int x = ownerRect.left + ((ownerRect.right - ownerRect.left) - width) / 2;
    const int y = ownerRect.top  + ((ownerRect.bottom - ownerRect.top) - height) / 2;

    // 无标题栏、无边框、无系统菜单：外形全部靠面板自绘；
    // WS_CLIPCHILDREN：父窗重绘时不盖住子列表，减少闪烁
    m_hWnd = ::CreateWindowExW(WS_EX_CONTROLPARENT,
                               kClassName,
                               L"打开方式",
                               WS_POPUP | WS_CLIPCHILDREN,
                               x, y, width, height,
                               m_hOwner,
                               nullptr,
                               ::GetModuleHandleW(nullptr),
                               this);

    if (m_hWnd == nullptr)
    {
        Logger::Error(L"打开方式窗口创建失败");
        return false;
    }

    CreateControls();
    Layout();
    return true;
}

void OpenWithDialog::CreateControls()
{
    // LVS_OWNERDRAWFIXED：整行由我们自己画。
    m_hList = ::CreateWindowExW(
        0, WC_LISTVIEWW, L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | LVS_REPORT | LVS_SINGLESEL |
            LVS_SHOWSELALWAYS | LVS_NOCOLUMNHEADER | LVS_NOSORTHEADER | LVS_OWNERDRAWFIXED,
        0, 0, 0, 0,
        m_hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kControlIdList)),
        ::GetModuleHandleW(nullptr), nullptr);

    if (m_hList != nullptr)
    {
        ::SendMessageW(m_hList, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);

        // 列表底色与面板一致，避免未自绘的空白区域露出纯白块
        ::SendMessageW(m_hList, LVM_SETBKCOLOR, 0,
                       static_cast<LPARAM>(RGB(248, 248, 248)));
        ::SendMessageW(m_hList, LVM_SETTEXTBKCOLOR, 0,
                       static_cast<LPARAM>(RGB(248, 248, 248)));

        ::SendMessageW(m_hList, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                       LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);

        // 图标用系统 32px 那一档（程序图标比 16px 的小图标看得清）
        if (m_icons != nullptr)
        {
            m_iconList = m_icons->ImageList(shell::IconCache::IconSize::Medium);

            ::SendMessageW(m_hList, LVM_SETIMAGELIST, LVSIL_SMALL,
                           reinterpret_cast<LPARAM>(m_iconList));
        }

        LVCOLUMNW column = {};
        column.mask    = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        column.fmt     = LVCFMT_LEFT;
        column.pszText = const_cast<LPWSTR>(L"程序");
        column.cx      = Scale(320);
        ::SendMessageW(m_hList, LVM_INSERTCOLUMNW, 0, reinterpret_cast<LPARAM>(&column));

        // 子类化列表：鼠标在列表上移动 / 离开时，消息不会自动到父窗，
        // 这里接管这两条消息来刷新悬停行（否则行尾 X 和悬停底色出不来）
        m_oldListProc = reinterpret_cast<WNDPROC>(
            ::SetWindowLongPtrW(m_hList, GWLP_WNDPROC,
                                reinterpret_cast<LONG_PTR>(&OpenWithDialog::ListSubclassProc)));
    }
}

// ============================================================================
// 布局
// ============================================================================

void OpenWithDialog::Layout()
{
    if (m_hWnd == nullptr || m_hList == nullptr)
    {
        return;
    }

    RECT clientRect = {};
    ::GetClientRect(m_hWnd, &clientRect);

    const int padding = Scale(kPadding);
    const int clientWidth  = clientRect.right;
    const int clientHeight = clientRect.bottom;

    // ---- 框（列表住在框里）----
    const int frameTop    = padding + Scale(kHintHeight) + Scale(8);
    const int frameBottom = clientHeight - padding - Scale(kButtonHeight) - Scale(8);

    m_frameRect.left   = padding;
    m_frameRect.top    = frameTop;
    m_frameRect.right  = clientWidth - padding;
    m_frameRect.bottom = frameBottom;

    // ---- 列表：往里缩 1 像素，让框线露出来 ----
    const int inset = Scale(kFrameInset);

    m_listRect.left   = m_frameRect.left + inset;
    m_listRect.top    = m_frameRect.top + inset;
    m_listRect.right  = m_frameRect.right - inset;
    m_listRect.bottom = m_frameRect.bottom - inset;

    ::MoveWindow(m_hList,
                 m_listRect.left, m_listRect.top,
                 m_listRect.right - m_listRect.left,
                 m_listRect.bottom - m_listRect.top,
                 TRUE);

    // 程序名列吃满整个列表宽度（默认标记和 X 在行内自绘，不占 ListView 列，
    // 右侧不再留出一段高亮不到的空白）；仅竖向滚动条要让宽
    const int listWidth  = m_listRect.right - m_listRect.left;
    const int listHeight = m_listRect.bottom - m_listRect.top;

    const int rowCount = static_cast<int>(m_entry.items.size());
    const bool needScrollBar = (rowCount * Scale(kRowHeight)) > (listHeight - Scale(2));
    const int scrollWidth = needScrollBar ? ::GetSystemMetrics(SM_CXVSCROLL) : 0;

    const int nameWidth = listWidth - scrollWidth;
    ::SendMessageW(m_hList, LVM_SETCOLUMNWIDTH, 0, std::max(Scale(160), nameWidth));

    // ---- 按钮：左边一组（添加程序 / 恢复默认）靠左，右边一组（始终 / 仅一次）靠右 ----
    const int widthAdd    = Scale(110);
    const int widthRestore = Scale(96);
    const int widthAction  = Scale(80);
    const int gap          = Scale(8);
    const int buttonY      = clientHeight - padding - Scale(kButtonHeight);
    const int buttonHeight = Scale(kButtonHeight);

    int leftEdge = padding;

    m_buttonRects[ButtonAdd].left  = leftEdge;
    m_buttonRects[ButtonAdd].right = leftEdge + widthAdd;
    leftEdge = m_buttonRects[ButtonAdd].right + gap;

    m_buttonRects[ButtonRestoreDefault].left  = leftEdge;
    m_buttonRects[ButtonRestoreDefault].right = leftEdge + widthRestore;

    // 右边：从右往左 始终、仅一次
    int rightEdge = clientWidth - padding;

    m_buttonRects[ButtonAlways].right = rightEdge;
    m_buttonRects[ButtonAlways].left  = rightEdge - widthAction;
    rightEdge = m_buttonRects[ButtonAlways].left - gap;

    m_buttonRects[ButtonOnce].right = rightEdge;
    m_buttonRects[ButtonOnce].left  = rightEdge - widthAction;

    for (int index = 0; index < ButtonCount; ++index)
    {
        m_buttonRects[index].top    = buttonY;
        m_buttonRects[index].bottom = buttonY + buttonHeight;
    }
}

// ============================================================================
// 自绘行尾 X 的命中区
// ============================================================================

RECT OpenWithDialog::XRectForRow(const RECT& rowRect) const
{
    RECT rect = rowRect;
    rect.left = rect.right - Scale(kXColumnWidth);
    return rect;
}

// ============================================================================
// 列表控件子类：把鼠标移动 / 离开转发回对话框刷新悬停行
// ============================================================================

LRESULT CALLBACK OpenWithDialog::ListSubclassProc(HWND hWnd, UINT msg,
                                                   WPARAM wParam, LPARAM lParam)
{
    HWND parent = ::GetParent(hWnd);
    auto* self = reinterpret_cast<OpenWithDialog*>(
        ::GetWindowLongPtrW(parent, GWLP_USERDATA));

    if (self != nullptr)
    {
        if (msg == WM_MOUSEMOVE)
        {
            self->UpdateHoverRow(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));

            // 跟踪离开：鼠标移出列表时清掉悬停行
            TRACKMOUSEEVENT tme = {};
            tme.cbSize    = sizeof(tme);
            tme.dwFlags   = TME_LEAVE;
            tme.hwndTrack = hWnd;
            ::TrackMouseEvent(&tme);
        }
        else if (msg == WM_MOUSELEAVE)
        {
            self->ClearHoverRow();
        }
    }

    if (self != nullptr && self->m_oldListProc != nullptr)
    {
        return ::CallWindowProcW(self->m_oldListProc, hWnd, msg, wParam, lParam);
    }

    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}

void OpenWithDialog::UpdateHoverRow(int clientX, int clientY)
{
    int hover = -1;
    int hoverX = -1;

    if (clientY >= 0)
    {
        const int row = clientY / Scale(kRowHeight);
        if (row >= 0 && row < static_cast<int>(m_entry.items.size()))
        {
            hover = row;

            // 取这一行的客户区矩形，判断鼠标是否落在行尾 X 命中区
            RECT rowRect = {};
            ::SendMessageW(m_hList, LVM_GETITEMRECT, static_cast<WPARAM>(row),
                           reinterpret_cast<LPARAM>(&rowRect));
            const POINT pt = { clientX, clientY };
            const RECT xRect = XRectForRow(rowRect);
            if (::PtInRect(&xRect, pt))
            {
                hoverX = row;
            }
        }
    }

    if (hover != m_hoverRow || hoverX != m_hoverX)
    {
        m_hoverRow = hover;
        m_hoverX   = hoverX;
        ::InvalidateRect(m_hList, nullptr, FALSE);
    }
}

void OpenWithDialog::ClearHoverRow()
{
    if (m_hoverRow != -1 || m_hoverX != -1)
    {
        m_hoverRow = -1;
        m_hoverX   = -1;
        ::InvalidateRect(m_hList, nullptr, FALSE);
    }
}

// ============================================================================
// 绘制
// ============================================================================

void OpenWithDialog::Draw(HDC dc)
{
    RECT clientRect = {};
    ::GetClientRect(m_hWnd, &clientRect);

    // 背景：和主界面一致的浅灰
    HBRUSH background = ::CreateSolidBrush(RGB(248, 248, 248));
    ::FillRect(dc, &clientRect, background);
    ::DeleteObject(background);

    if (m_font != nullptr)
    {
        ::SelectObject(dc, m_font);
    }
    ::SetBkMode(dc, TRANSPARENT);

    const int padding = Scale(kPadding);

    // ---- 列表上方那一行说明字 ----
    std::wstring extText = m_extension;
    if (!extText.empty() && extText.front() == L'.')
    {
        extText.erase(extText.begin());
    }
    std::transform(extText.begin(), extText.end(), extText.begin(),
                   [](wchar_t ch) { return static_cast<wchar_t>(::towupper(ch)); });

    std::wstring hint = L"选择用哪个程序打开";
    if (!extText.empty())
    {
        hint += L" ." + extText;
    }

    ::SetTextColor(dc, kHintTextColor);
    RECT hintRect = { padding, padding, clientRect.right - padding,
                      padding + Scale(kHintHeight) };
    ::DrawTextW(dc, hint.c_str(), -1, &hintRect,
                DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);

    // ---- 按钮 ----
    for (int index = 0; index < ButtonCount; ++index)
    {
        DrawFlatButton(dc, index);
    }
}

// ============================================================================
// 自绘一整行（LVS_OWNERDRAWFIXED 下 WM_DRAWITEM 调到这里）
//
// 一行从左到右是：图标 | 程序名 | 「默认」标记 | 行尾 X
// ============================================================================
void OpenWithDialog::DrawRow(HDC dc, const RECT& rowRect, int index, bool selected)
{
    if (index < 0 || index >= static_cast<int>(m_entry.items.size()))
    {
        return;
    }

    const core::OpenWithItem& item = m_entry.items[index];
    const bool dimmed = (item.alive == 0);   // 已卸载的行整体标灰
    const bool isDefault = (index == DefaultIndex());

    // ---- 底色：选中浅蓝；悬停未选中行浅灰；普通行与面板同色。
    //      默认行不再单独铺底，只靠蓝色「默认」二字标识。 ----
    const bool hovered = (m_hoverRow == index);
    COLORREF face = RGB(248, 248, 248);
    if (selected)
    {
        face = kRowSelectedColor;
    }
    else if (hovered)
    {
        face = kRowHoverColor;
    }

    HBRUSH background = ::CreateSolidBrush(face);
    ::FillRect(dc, &rowRect, background);
    ::DeleteObject(background);

    // ---- 行底下那条线（两端各离表格边框 3 像素，别顶着边框）----
    RECT listClient = {};
    ::GetClientRect(m_hList, &listClient);

    const int lineInset = Scale(kRowLineInset);

    HPEN linePen = ::CreatePen(PS_SOLID, 1, selected ? kRowSelectedLine : kRowLineColor);
    HGDIOBJ oldPen = ::SelectObject(dc, linePen);
    ::MoveToEx(dc, listClient.left + lineInset, rowRect.bottom - 1, nullptr);
    ::LineTo(dc, listClient.right - lineInset, rowRect.bottom - 1);
    ::SelectObject(dc, oldPen);
    ::DeleteObject(linePen);

    const int rowHeight = rowRect.bottom - rowRect.top;

    // ---- 图标（24px，垂直居中）----
    const int iconLeft = Scale(10);
    const int iconSize = Scale(24);
    const HICON icon = (index < static_cast<int>(m_rowIcons.size())) ? m_rowIcons[index] : nullptr;

    if (icon != nullptr)
    {
        ::DrawIconEx(dc, iconLeft, rowRect.top + (rowHeight - iconSize) / 2, icon,
                     iconSize, iconSize, 0, nullptr, DI_NORMAL);
    }

    ::SetBkMode(dc, TRANSPARENT);

    // ---- 程序名 ----
    const int nameLeft = iconLeft + iconSize + Scale(8);

    RECT nameRect = { nameLeft, rowRect.top, rowRect.right - Scale(kXColumnWidth) - Scale(kDefaultTagWidth),
                      rowRect.bottom - 1 };
    ::SetTextColor(dc, dimmed ? kRowDimmedText : kRowTextColor);
    ::DrawTextW(dc, item.name.c_str(), -1, &nameRect,
                DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);

    // ---- 「默认」标记：默认行才画，右对齐到 X 区左边 ----
    if (isDefault)
    {
        RECT tagRect = { rowRect.right - Scale(kXColumnWidth) - Scale(kDefaultTagWidth),
                         rowRect.top, rowRect.right - Scale(kXColumnWidth), rowRect.bottom - 1 };
        ::SetTextColor(dc, kDefaultTagColor);
        ::DrawTextW(dc, L"默认", -1, &tagRect,
                    DT_RIGHT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    }

    // ---- 行尾 X：悬停该行才显示；落在 X 上时给一块高亮底、叉变深色 ----
    if (m_hoverRow == index)
    {
        RECT xRect = XRectForRow(rowRect);
        const int cx = (xRect.left + xRect.right) / 2;
        const int cy = (xRect.top + xRect.bottom) / 2;
        const bool onX = (m_hoverX == index);

        if (onX)
        {
            // 内缩出一块圆角高亮底，提示鼠标正停在关闭按钮上
            RECT hotRect = xRect;
            hotRect.left   += Scale(6);
            hotRect.right  -= Scale(6);
            hotRect.top     += Scale(6);
            hotRect.bottom -= Scale(6);
            HRGN hotRgn = ::CreateRoundRectRgn(hotRect.left, hotRect.top,
                                                hotRect.right + 1, hotRect.bottom + 1,
                                                Scale(6), Scale(6));
            HBRUSH hotBrush = ::CreateSolidBrush(kXHotBg);
            ::FillRgn(dc, hotRgn, hotBrush);
            ::DeleteObject(hotBrush);
            ::DeleteObject(hotRgn);
        }

        // 9px 见方的叉：从中心点分四条臂画到四角（不用两条贯穿对角线）。
        // LineTo 不含终点像素，贯穿线两端会各缺一格、交叉处覆盖不一致，看着歪；
        // 分臂画每段都从中心出发，四条臂端点一致，斜线也更短、阶梯更小。
        const int half = Scale(9) / 2;
        const HPEN xPen = ::CreatePen(PS_SOLID, 1, onX ? kXHotColor : kXColor);
        const HGDIOBJ oldPenX = ::SelectObject(dc, xPen);
        ::MoveToEx(dc, cx, cy, nullptr);
        ::LineTo(dc, cx - half, cy - half);
        ::MoveToEx(dc, cx, cy, nullptr);
        ::LineTo(dc, cx + half, cy - half);
        ::MoveToEx(dc, cx, cy, nullptr);
        ::LineTo(dc, cx - half, cy + half);
        ::MoveToEx(dc, cx, cy, nullptr);
        ::LineTo(dc, cx + half, cy + half);
        ::SelectObject(dc, oldPenX);
        ::DeleteObject(xPen);
    }
}

void OpenWithDialog::DrawFlatButton(HDC dc, int index)
{
    const RECT& rect = m_buttonRects[index];
    if (rect.right <= rect.left)
    {
        return;
    }

    // 始终 / 仅一次：没有选中行时置灰不可点。所有入口同一套，没有"管理模式"特例。
    const bool hasSelection = (m_selectedIndex >= 0 &&
                               m_selectedIndex < static_cast<int>(m_entry.items.size()));
    const bool actionButton = (index == ButtonAlways || index == ButtonOnce);
    const bool enabled = (!actionButton || hasSelection);

    const wchar_t* texts[ButtonCount] = {
        L"添加程序…", L"恢复默认", L"始终", L"仅一次",
    };

    ui::FlatButtonVisual visual;
    visual.hot      = (m_hotButton == index);
    visual.pressed  = (m_pressedButton == index);
    visual.primary  = (index == ButtonAlways);   // 「始终」用蓝色主按钮
    visual.enabled  = enabled;
    visual.ellipsis = true;

    ui::DrawFlatButton(dc, rect, texts[index], m_font, visual);
}

// ============================================================================
// 消息
// ============================================================================

LRESULT OpenWithDialog::HandleMessage(HWND, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_CREATE:
        return 0;

    case WM_SIZE:
        Layout();
        return 0;

    case WM_MEASUREITEM:
    {
        MEASUREITEMSTRUCT* measure = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);

        if (measure != nullptr && measure->CtlID == static_cast<UINT>(kControlIdList))
        {
            measure->itemHeight = static_cast<UINT>(Scale(kRowHeight));
            return TRUE;
        }
        break;
    }

    case WM_DRAWITEM:
    {
        const DRAWITEMSTRUCT* draw = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);

        if (draw != nullptr && draw->CtlID == static_cast<UINT>(kControlIdList) &&
            draw->itemID != static_cast<UINT>(-1))
        {
            DrawRow(draw->hDC, draw->rcItem, static_cast<int>(draw->itemID),
                    (draw->itemState & ODS_SELECTED) != 0);
            return TRUE;
        }
        break;
    }

    case WM_PAINT:
    {
        PAINTSTRUCT paint = {};
        HDC dc = ::BeginPaint(m_hWnd, &paint);
        Draw(dc);
        ::EndPaint(m_hWnd, &paint);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;   // 背景在 WM_PAINT 里画，这里返回真避免闪烁

    case WM_ACTIVATE:
        // 失焦兜底：切到别的程序就关闭（等同点关闭，不打开、不改默认）。
        // 例外：正在弹自己的子对话框（系统"选择程序"文件框等）期间不关——
        // 子框成为激活窗会让本窗失焦，此时若销毁 owner，子框返回后访问已销毁
        // 的窗口句柄/列表会崩（见 m_showingChild）。
        if (LOWORD(wParam) == WA_INACTIVE && !m_showingChild)
        {
            ::PostMessageW(m_hWnd, WM_CLOSE, 0, 0);
        }
        return 0;

    case WM_MOUSEMOVE:
    {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);

        int hot = -1;
        for (int index = 0; index < ButtonCount; ++index)
        {
            const RECT& rect = m_buttonRects[index];
            if (rect.right > rect.left && ::PtInRect(&rect, POINT{x, y}))
            {
                hot = index;
                break;
            }
        }

        // 悬停行（决定行尾 X 是否显示）。X 命中区由列表子类精确判定，这里不置 X 高亮。
        int hoverRow = -1;
        if (m_hList != nullptr && ::PtInRect(&m_listRect, POINT{x, y}))
        {
            RECT listClient = {};
            ::GetClientRect(m_hList, &listClient);
            POINT listPt = { x - m_listRect.left, y - m_listRect.top };
            if (listPt.y >= 0)
            {
                const int row = listPt.y / Scale(kRowHeight);
                if (row >= 0 && row < static_cast<int>(m_entry.items.size()))
                {
                    hoverRow = row;
                }
            }
        }

        bool changed = (hot != m_hotButton) || (hoverRow != m_hoverRow) || (-1 != m_hoverX);
        if (changed)
        {
            m_hotButton = hot;
            m_hoverRow  = hoverRow;
            m_hoverX    = -1;
            ::InvalidateRect(m_hWnd, nullptr, FALSE);
        }

        // 鼠标离开窗口时清掉悬停状态
        TRACKMOUSEEVENT track = {};
        track.cbSize    = sizeof(track);
        track.dwFlags   = TME_LEAVE;
        track.hwndTrack = m_hWnd;
        ::TrackMouseEvent(&track);
        return 0;
    }

    case WM_MOUSELEAVE:
        m_hotButton = -1;
        m_hoverRow = -1;
        m_hoverX    = -1;
        ::InvalidateRect(m_hWnd, nullptr, FALSE);
        return 0;

    case WM_LBUTTONDOWN:
    {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);

        for (int index = 0; index < ButtonCount; ++index)
        {
            const RECT& rect = m_buttonRects[index];
            if (rect.right > rect.left && ::PtInRect(&rect, POINT{x, y}))
            {
                m_pressedButton = index;
                // 只在按钮上按下才捕获，保证拖到窗外松开能回本窗判定；
                // 列表区域的鼠标消息归列表自己，不能在这里全局抢捕获
                ::SetCapture(m_hWnd);
                ::InvalidateRect(m_hWnd, nullptr, FALSE);
                return 0;
            }
        }

        // 点在窗内空白处：不记按钮、不捕获
        m_pressedButton = -1;
        return 0;
    }

    case WM_LBUTTONUP:
    {
        // 只有按钮按下时才捕获了本窗；此时松开点换算成屏幕坐标，
        // 在窗口外松开即关闭（按下不关，松开才判定）。没捕获时（点列表）
        // 不在这里处理，列表自己管选中。
        if (::GetCapture() == m_hWnd)
        {
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ::ClientToScreen(m_hWnd, &pt);
            RECT windowRect = {};
            ::GetWindowRect(m_hWnd, &windowRect);

            ::ReleaseCapture();

            if (!::PtInRect(&windowRect, pt))
            {
                ::SendMessageW(m_hWnd, WM_CLOSE, 0, 0);
                return 0;
            }
        }

        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);

        const int pressed = m_pressedButton;
        m_pressedButton = -1;
        ::InvalidateRect(m_hWnd, nullptr, FALSE);

        if (pressed < 0)
        {
            return 0;
        }

        const RECT& rect = m_buttonRects[pressed];
        if (rect.right > rect.left && ::PtInRect(&rect, POINT{x, y}))
        {
            OnButtonClick(pressed);
        }
        return 0;
    }

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE)
        {
            ::SendMessageW(m_hWnd, WM_CLOSE, 0, 0);
            return 0;
        }
        break;

    case WM_CLOSE:
        if (::GetCapture() == m_hWnd)
        {
            ::ReleaseCapture();
        }
        ::ShowWindow(m_hWnd, SW_HIDE);
        ::DestroyWindow(m_hWnd);
        return 0;

    case WM_DESTROY:
        if (::GetCapture() == m_hWnd)
        {
            ::ReleaseCapture();
        }
        m_hWnd = nullptr;
        return 0;

    case WM_NOTIFY:
    {
        const NMHDR* header = reinterpret_cast<const NMHDR*>(lParam);

        if (header->hwndFrom != m_hList)
        {
            break;
        }

        switch (header->code)
        {
        case NM_CLICK:
        {
            const NMITEMACTIVATE* activate = reinterpret_cast<const NMITEMACTIVATE*>(lParam);
            const int index = activate->iItem;

            if (index < 0 || index >= static_cast<int>(m_entry.items.size()))
            {
                return 0;
            }

            // 点行尾 X → 删除这一行；其余位置只选中
            RECT rowRect = {};
            ::SendMessageW(m_hList, LVM_GETITEMRECT, static_cast<WPARAM>(index),
                           reinterpret_cast<LPARAM>(&rowRect));

            const RECT xRect = XRectForRow(rowRect);
            if (::PtInRect(&xRect, activate->ptAction))
            {
                OnRemoveAt(index);
            }
            else
            {
                m_selectedIndex = index;
                ListView_SetItemState(m_hList, index, LVIS_SELECTED | LVIS_FOCUSED,
                                      LVIS_SELECTED | LVIS_FOCUSED);
                ::InvalidateRect(m_hWnd, nullptr, FALSE);
            }
            return 0;
        }

        case NM_DBLCLK:
        {
            const NMITEMACTIVATE* activate = reinterpret_cast<const NMITEMACTIVATE*>(lParam);

            // 双击一行 = 仅一次：用这个程序打开本次文件，不记默认；所有入口同一套
            if (activate->iItem >= 0 &&
                activate->iItem < static_cast<int>(m_entry.items.size()))
            {
                m_selectedIndex = activate->iItem;
                m_action = Action::Once;
                ::SendMessageW(m_hWnd, WM_CLOSE, 0, 0);
            }
            return 0;
        }

        default:
            break;
        }

        return 0;
    }

    default:
        break;
    }

    return ::DefWindowProcW(m_hWnd, msg, wParam, lParam);
}

// ============================================================================
// 读系统候选 / 列表刷新
// ============================================================================

void OpenWithDialog::RefreshCandidatesFromSystem()
{
    std::vector<core::OpenWithItem> candidates = shell::EnumerateCandidates(m_extension);

    for (const core::OpenWithItem& candidate : candidates)
    {
        const std::wstring key = core::OpenWithKey(candidate);

        bool found = false;

        // --- 先按身份串匹配（exe 全路径 / AUMID），路径 / 名字 / 参数跟系统刷新 ---
        for (size_t i = 0; i < m_entry.items.size(); ++i)
        {
            if (core::OpenWithKey(m_entry.items[i]) == key)
            {
                m_entry.items[i].path    = candidate.path;
                m_entry.items[i].args     = candidate.args;
                m_entry.items[i].name     = candidate.name;
                m_entry.items[i].appId    = candidate.appId;
                m_entry.items[i].progId    = candidate.progId;
                found = true;
                break;
            }
        }

        if (found)
        {
            continue;
        }

        // --- 身份串没匹配上，但名字一样、旧的那条已经找不到：当作同一条（路径变了）---
        for (size_t i = 0; i < m_entry.items.size(); ++i)
        {
            if (m_entry.items[i].alive == 0 &&
                ::_wcsicmp(m_entry.items[i].name.c_str(), candidate.name.c_str()) == 0)
            {
                m_entry.items[i].path    = candidate.path;
                m_entry.items[i].args    = candidate.args;
                m_entry.items[i].alive   = -1;
                m_entry.items[i].appId   = candidate.appId;
                if (!candidate.progId.empty())
                {
                    m_entry.items[i].progId = candidate.progId;
                }
                found = true;
                break;
            }
        }

        if (found)
        {
            continue;
        }

        // --- 系统有、账本没有：补进来（被删掉的系统条目恢复默认时也会回到这里）---
        m_entry.items.push_back(candidate);
    }

    ReloadList();

    Logger::Info(L"打开方式窗口刷新：扩展名=" + m_extension + L"，系统候选 " +
                 std::to_wstring(candidates.size()) + L" 个，登记 " +
                 std::to_wstring(m_entry.items.size()) + L" 个");
}

void OpenWithDialog::ProbeAll()
{
    // 打开设置窗口时把每条都在不在查一遍；结果写进 alive，右键菜单直接读，不再探测。
    for (core::OpenWithItem& item : m_entry.items)
    {
        bool diskMissing = false;
        const bool available = shell::IsAvailable(item, diskMissing);
        item.alive = available ? 1 : 0;
    }
}

void OpenWithDialog::ReloadList()
{
    if (m_hList == nullptr)
    {
        return;
    }

    ::SendMessageW(m_hList, WM_SETREDRAW, FALSE, 0);

    // 列表重建后旧悬停下标作废，复位，避免高亮 / X 挂到错位的新行上
    m_hoverRow = -1;
    m_hoverX   = -1;

    ListView_DeleteAllItems(m_hList);

    ReleaseRowIcons();
    m_rowIcons.reserve(m_entry.items.size());

    for (size_t i = 0; i < m_entry.items.size(); ++i)
    {
        const core::OpenWithItem& item = m_entry.items[i];

        // 图标先拿系统 32px 那一档，再缩成 24px
        const int iconIndex = (m_icons != nullptr)
                                  ? shell::IconIndexFor(item, *m_icons,
                                                        shell::IconCache::IconSize::Medium)
                                  : -1;

        HICON icon = nullptr;

        if (m_iconList != nullptr && iconIndex >= 0)
        {
            HICON source = ::ImageList_GetIcon(m_iconList, iconIndex, ILD_TRANSPARENT);

            if (source != nullptr)
            {
                icon = reinterpret_cast<HICON>(
                    ::CopyImage(source, IMAGE_ICON, Scale(24), Scale(24), 0));
                ::DestroyIcon(source);
            }
        }

        m_rowIcons.push_back(icon);

        // 整行都是自绘的：ListView 里只挂一个"行存在"的记号（lParam 就是下标）
        LVITEMW row = {};
        row.mask     = LVIF_PARAM;
        row.iItem    = static_cast<int>(i);
        row.lParam   = static_cast<LPARAM>(i);

        const int inserted = static_cast<int>(
            ::SendMessageW(m_hList, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&row)));

        if (inserted < 0)
        {
            continue;
        }
    }

    // 选中行下标越界就复位
    if (m_selectedIndex >= static_cast<int>(m_entry.items.size()))
    {
        m_selectedIndex = -1;
    }

    // 把当前选中行同步到列表控件（首次默认行、添加程序后都靠这里反映蓝底）
    if (m_selectedIndex >= 0)
    {
        ListView_SetItemState(m_hList, m_selectedIndex,
                              LVIS_SELECTED | LVIS_FOCUSED,
                              LVIS_SELECTED | LVIS_FOCUSED);
    }

    ::SendMessageW(m_hList, WM_SETREDRAW, TRUE, 0);
    // 不擦背景：自绘行会自己铺底色，避免先擦成底色再画造成一闪
    ::InvalidateRect(m_hList, nullptr, FALSE);
}

void OpenWithDialog::ReleaseRowIcons()
{
    for (HICON icon : m_rowIcons)
    {
        if (icon != nullptr)
        {
            ::DestroyIcon(icon);
        }
    }

    m_rowIcons.clear();
}

int OpenWithDialog::DefaultIndex() const
{
    if (m_entry.defaultKey.empty())
    {
        return -1;
    }

    for (size_t i = 0; i < m_entry.items.size(); ++i)
    {
        if (core::OpenWithKey(m_entry.items[i]) == m_entry.defaultKey)
        {
            return static_cast<int>(i);
        }
    }

    return -1;
}

int OpenWithDialog::SelectedIndex() const
{
    return m_selectedIndex;
}

void OpenWithDialog::OnAddProgram()
{
    // 直接弹系统的 exe 选择框（不必为"挑一个程序"单独做一个窗口）
    wchar_t fileName[MAX_PATH] = {};

    OPENFILENAMEW dialog = {};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner   = m_hWnd;
    dialog.lpstrFilter = L"程序 (*.exe)\0*.exe\0所有文件 (*.*)\0*.*\0";
    dialog.lpstrFile   = fileName;
    dialog.nMaxFile    = MAX_PATH;
    dialog.lpstrTitle  = L"选择要用哪个程序打开";
    dialog.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR |
                         OFN_HIDEREADONLY;

    // 弹系统文件框期间抑制失焦自动关闭：子框成为激活窗口会让本窗收到失焦消息，
    // 标志置真期间不发 WM_CLOSE；无论选中、取消还是失败，返回后都先复位再走分支。
    m_showingChild = true;
    const BOOL opened = ::GetOpenFileNameW(&dialog);
    m_showingChild = false;

    if (opened == FALSE)
    {
        return;
    }

    core::OpenWithItem item;
    item.kind = L"exe";
    item.path = fileName;

    // 名字用 exe 的文件描述（"记事本"），没有就退文件名
    {
        SHFILEINFOW info = {};
        if (::SHGetFileInfoW(fileName, 0, &info, sizeof(info),
                             SHGFI_DISPLAYNAME | SHGFI_USEFILEATTRIBUTES) &&
            info.szDisplayName[0] != L'\0')
        {
            item.name = info.szDisplayName;
        }
        else
        {
            const wchar_t* shortName = ::PathFindFileNameW(fileName);
            item.name = (shortName != nullptr) ? shortName : std::wstring(L"程序");
        }
    }

    const std::wstring key = core::OpenWithKey(item);

    // 已经有了就不重复加
    for (size_t i = 0; i < m_entry.items.size(); ++i)
    {
        if (core::OpenWithKey(m_entry.items[i]) == key)
        {
            m_selectedIndex = static_cast<int>(i);
            if (m_hList != nullptr)
            {
                ListView_SetItemState(m_hList, static_cast<int>(i),
                                      LVIS_SELECTED | LVIS_FOCUSED,
                                      LVIS_SELECTED | LVIS_FOCUSED);
                ListView_EnsureVisible(m_hList, static_cast<int>(i), FALSE);
            }

            ::MessageBoxW(m_hWnd, L"这个程序已经在列表里了。", L"打开方式",
                          MB_OK | MB_ICONINFORMATION);
            return;
        }
    }

    m_entry.items.push_back(item);

    ProbeAll();
    SaveNow();
    ReloadList();
}

void OpenWithDialog::OnRestoreDefault()
{
    // 重新从系统拉一次候选：被删的系统条目、本程序条目回来；账本有系统没有的保留。
    // 当前默认保持不变。
    RefreshCandidatesFromSystem();

    // 压缩包确保「本程序」这一项在恢复后仍存在
    if (m_preferSelf || shell::IsContainerExtension(m_extension))
    {
        bool selfExists = false;
        for (const core::OpenWithItem& item : m_entry.items)
        {
            if (item.kind == L"self")
            {
                selfExists = true;
                break;
            }
        }

        if (!selfExists)
        {
            core::OpenWithItem selfItem;
            selfItem.kind  = L"self";
            wchar_t modulePath[MAX_PATH] = {};
            ::GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
            selfItem.path  = modulePath;
            selfItem.name  = L"Yexplorer";
            selfItem.alive = true;
            m_entry.items.insert(m_entry.items.begin(), selfItem);
        }
    }

    ProbeAll();
    SaveNow();
    ReloadList();
}

void OpenWithDialog::OnRemoveAt(int index)
{
    if (index < 0 || index >= static_cast<int>(m_entry.items.size()))
    {
        return;
    }

    const std::wstring removedKey = core::OpenWithKey(m_entry.items[index]);

    m_entry.items.erase(m_entry.items.begin() + index);

    // 删掉的正好是默认程序 → 默认也一起清掉（变成"还没设过"）
    if (m_entry.defaultKey == removedKey)
    {
        m_entry.defaultKey.clear();
    }

    if (m_selectedIndex == index)
    {
        m_selectedIndex = -1;
    }
    else if (m_selectedIndex > index)
    {
        --m_selectedIndex;
    }

    SaveNow();
    ReloadList();
}

void OpenWithDialog::OnButtonClick(int buttonIndex)
{
    switch (buttonIndex)
    {
    case ButtonAdd:
        OnAddProgram();
        return;

    case ButtonRestoreDefault:
        OnRestoreDefault();
        return;

    case ButtonAlways:
    {
        if (m_selectedIndex < 0 ||
            m_selectedIndex >= static_cast<int>(m_entry.items.size()))
        {
            return;
        }

        // 「始终」：把选中项记为默认，落盘后打开本次文件
        m_entry.defaultKey = core::OpenWithKey(m_entry.items[m_selectedIndex]);
        m_action = Action::Always;
        SaveNow();
        ::SendMessageW(m_hWnd, WM_CLOSE, 0, 0);
        return;
    }

    case ButtonOnce:
    {
        if (m_selectedIndex < 0 ||
            m_selectedIndex >= static_cast<int>(m_entry.items.size()))
        {
            return;
        }

        // 「仅一次」：不记默认、不写账本，只打开本次文件
        m_action = Action::Once;
        ::SendMessageW(m_hWnd, WM_CLOSE, 0, 0);
        return;
    }

    default:
        return;
    }
}

} // namespace ui
