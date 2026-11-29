// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/ui/AddressBar.cpp
//
// 面包屑式地址栏实现。
// ============================================================================

#include "AddressBar.h"

#include <windows.h>
#include <commctrl.h>    // SetWindowSubclass / DefSubclassProc
#include <windowsx.h>    // GET_X_LPARAM

#include <algorithm>
#include <cmath>

// 分隔符箭头要贴一张带透明度的位图，AlphaBlend 在这个库里
#pragma comment(lib, "msimg32.lib")

namespace
{

const wchar_t* kAddressBarClassName = L"FileExplorerAddressBar";

// 视觉参数（100% DPI 下的像素，实际用 Scale 放大）
const int kPaddingX       = 8;    // 左侧起始留白
const int kSegmentPadX    = 7;    // 每段文字左右内边距
const int kSeparatorWidth = 16;   // 段与段之间留给箭头的宽度
const int kCornerRadius   = 6;

const COLORREF kHotColor      = RGB(240, 240, 240);
// 拖动落点的高亮：用浅蓝，跟悬停的浅灰区分开，一眼能看出"松手会落到这一段"
const COLORREF kDropHighlightColor = RGB(204, 232, 255);const COLORREF kSeparatorColor = RGB(120, 120, 120);
// 路径打不开（枚举失败）时编辑框文字用的红色
const COLORREF kErrorColor    = RGB(196, 30, 30);

// 点到线段的距离（画抗锯齿箭头时，用它算出每个像素被线覆盖了多少）
double DistanceToSegment(double px, double py,
                         double ax, double ay,
                         double bx, double by)
{
    const double dx = bx - ax;
    const double dy = by - ay;
    const double lengthSquared = dx * dx + dy * dy;

    double t = 0.0;

    if (lengthSquared > 0.0)
    {
        t = ((px - ax) * dx + (py - ay) * dy) / lengthSquared;

        if (t < 0.0) { t = 0.0; }
        if (t > 1.0) { t = 1.0; }
    }

    const double nearestX = ax + dx * t;
    const double nearestY = ay + dy * t;
    const double ex = px - nearestX;
    const double ey = py - nearestY;

    return std::sqrt(ex * ex + ey * ey);
}

} // namespace

// ============================================================================
// 生命周期
// ============================================================================

AddressBar::~AddressBar()
{
    if (m_hOwnFont != nullptr)
    {
        ::DeleteObject(m_hOwnFont);
        m_hOwnFont = nullptr;
    }

    if (m_separatorBitmap != nullptr)
    {
        ::DeleteObject(m_separatorBitmap);
        m_separatorBitmap = nullptr;
    }
}

// ============================================================================
// 生成"分隔符小箭头"的位图
//
// 为什么不用 LineTo 直接画：
//   1) GDI 的直线没有抗锯齿，斜线会出一格一格的毛刺；
//   2) LineTo 不含终点像素，两条线拼出来的尖角会一边长一边短。
//
// 所以这里是"手工抗锯齿"：建一张 32 位带 alpha 的小位图，逐个像素算它到
// 两条线段的距离，按覆盖程度给 alpha —— 边缘自然变淡，两条线几何上完全对称。
// AlphaBlend 要的是"预乘 alpha"，所以颜色值也要乘上同样的覆盖率。
// ============================================================================
void AddressBar::EnsureSeparatorBitmap()
{
    // 箭头的目标尺寸（100% DPI 下的像素），实际按 DPI 放大。
    // 现在是 6 x 11（早期是 8*12，先缩到 7*11，再把宽度收到 6，看起来更瘦一些）。
    // 想再调形状只改这两个数就行。
    const int width  = (std::max)(5, Scale(6));
    const int height = (std::max)(7, Scale(11));

    if (m_separatorBitmap != nullptr &&
        m_separatorBmpWidth == width && m_separatorBmpHeight == height)
    {
        return;   // 已经生成过，尺寸也对
    }

    if (m_separatorBitmap != nullptr)
    {
        ::DeleteObject(m_separatorBitmap);
        m_separatorBitmap = nullptr;
    }

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = width;
    bmi.bmiHeader.biHeight      = -height;   // 负数 = 自上而下存，和像素下标顺序一致
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void*  bits   = nullptr;
    HBITMAP bitmap = ::CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);

    if (bitmap == nullptr || bits == nullptr)
    {
        if (bitmap != nullptr)
        {
            ::DeleteObject(bitmap);
        }
        return;
    }

    // 尖角在右侧正中，两条线对称地向左上方、左下方伸出
    const double tipX   = static_cast<double>(width - 1);
    const double tipY   = static_cast<double>(height - 1) / 2.0;
    const double backX  = 1.0;
    const double upperY = 1.0;
    const double lowerY  = static_cast<double>(height - 2);

    const double halfLineWidth = 0.5;   // 线宽约 1 像素

    // 直接按位取 COLORREF 的三通道（不用 GetXValue 宏：那些宏里有 (WORD) 强转，
    // 传常量颜色进去会触发"截断常量值"的编译警告）
    const double red   = static_cast<double>((kSeparatorColor >> 0)  & 0xFF);   // 红
    const double green = static_cast<double>((kSeparatorColor >> 8)  & 0xFF);   // 绿
    const double blue  = static_cast<double>((kSeparatorColor >> 16) & 0xFF);   // 蓝

    DWORD* pixels = static_cast<DWORD*>(bits);

    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            // 按像素中心算到两条线段的距离，取更近的那条
            const double px = x + 0.5;
            const double py = y + 0.5;

            double distance = DistanceToSegment(px, py, tipX, tipY, backX, upperY);

            const double lowerDistance =
                DistanceToSegment(px, py, tipX, tipY, backX, lowerY);

            if (lowerDistance < distance)
            {
                distance = lowerDistance;
            }

            // 覆盖率：线心附近完全不透明，往外一个像素线性淡出
            double coverage = halfLineWidth + 0.5 - distance;

            if (coverage <= 0.0)
            {
                pixels[y * width + x] = 0;
                continue;
            }

            if (coverage > 1.0)
            {
                coverage = 1.0;
            }

            const BYTE alpha = static_cast<BYTE>(coverage * 255.0 + 0.5);
            const BYTE r     = static_cast<BYTE>(red   * coverage + 0.5);
            const BYTE g     = static_cast<BYTE>(green * coverage + 0.5);
            const BYTE b     = static_cast<BYTE>(blue  * coverage + 0.5);

            // 预乘 alpha 的 BGRA
            pixels[y * width + x] = (static_cast<DWORD>(alpha) << 24) |
                                    (static_cast<DWORD>(r)     << 16) |
                                    (static_cast<DWORD>(g)     << 8)  |
                                     static_cast<DWORD>(b);
        }
    }

    m_separatorBitmap    = bitmap;
    m_separatorBmpWidth  = width;
    m_separatorBmpHeight = height;
}

bool AddressBar::EnsureClassRegistered(HINSTANCE hInstance)
{
    static bool registered = false;
    if (registered)
    {
        return true;
    }

    if (!RegisterWindowClass(kAddressBarClassName, hInstance, CS_HREDRAW | CS_VREDRAW))
    {
        return false;
    }

    registered = true;
    return true;
}

bool AddressBar::Create(HWND parent, UINT id, HINSTANCE hInstance)
{
    if (!EnsureClassRegistered(hInstance))
    {
        return false;
    }

    m_controlId = id;

    m_hWnd = ::CreateWindowExW(
        0,
        kAddressBarClassName,
        L"",
        WS_CHILD | WS_VISIBLE,
        0, 0, 0, 0,
        parent,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        hInstance,
        this);

    if (m_hWnd == nullptr)
    {
        return false;
    }

    // 外部没给字体时，自己拿系统的消息字体
    if (m_hFont == nullptr)
    {
        NONCLIENTMETRICSW metrics = {};
        metrics.cbSize = sizeof(metrics);
        if (::SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0))
        {
            m_hOwnFont = ::CreateFontIndirectW(&metrics.lfMessageFont);
            m_hFont    = m_hOwnFont;
        }
    }

    return true;
}

void AddressBar::Resize(int x, int y, int width, int height)
{
    if (m_hWnd == nullptr)
    {
        return;
    }
    ::SetWindowPos(m_hWnd, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
}

void AddressBar::SetFont(HFONT font)
{
    m_hFont = font;
    if (m_hWnd != nullptr)
    {
        ::InvalidateRect(m_hWnd, nullptr, FALSE);
    }
}

void AddressBar::SetNavigateCallback(std::function<void(const std::wstring&)> callback)
{
    m_navigateCallback = std::move(callback);
}

// ============================================================================
// 拖放：命中哪一段
//
// 地址栏每一段都是「点它就能跳进去」的目录，所以拖动时压在某一整段上，
// 语义就是"放进这个目录"（跟资源管理器把文件拖到面包屑上一致）。
// 段与段之间的箭头、末尾空白都不算。
// ============================================================================

std::wstring AddressBar::HitTestPath(POINT ptClient) const
{
    if (m_editing)
    {
        return std::wstring();   // 正在手动输入路径时，整条都是输入框，不接拖放
    }

    for (size_t i = 0; i < m_segmentRects.size() && i < m_segments.size(); ++i)
    {
        const RECT& rect = m_segmentRects[i];

        // 被省略掉的段矩形是空的（right <= left）
        if (rect.right > rect.left && ::PtInRect(&rect, ptClient))
        {
            return m_segments[i].fullPath;
        }
    }

    return std::wstring();
}

void AddressBar::UpdateDropHighlight(POINT ptClient, bool acceptable)
{
    int index = -1;

    if (acceptable)
    {
        for (size_t i = 0; i < m_segmentRects.size(); ++i)
        {
            const RECT& rect = m_segmentRects[i];

            if (rect.right > rect.left && ::PtInRect(&rect, ptClient))
            {
                index = static_cast<int>(i);
                break;
            }
        }
    }

    if (index == m_dropIndex)
    {
        return;   // 没变就别重画（拖动时这个回调很频繁）
    }

    m_dropIndex = index;
    ::InvalidateRect(m_hWnd, nullptr, FALSE);
}

// ============================================================================
// 路径分段
// ============================================================================

void AddressBar::SetPath(const std::wstring& path)
{
    m_path = path;

    // 新导航到一个有效路径：先清掉上一次可能留下的"打不开"红字状态
    m_editError = false;

    // 普通磁盘路径：清掉虚拟文件夹的显示名，避免串味。
    // 例外是"整条显示 label"模式（从主文件夹点进文档这种）：
    // 那种情况本来就是「真实路径 + 一个给人看的名字」，名字不能清掉。
    if (!m_wholeLabel &&
        m_path.compare(0, 2, L"::") != 0 && m_path.compare(0, 6, L"shell:") != 0)
    {
        m_label.clear();
    }

    RebuildSegments();

    if (m_editing && m_hEdit != nullptr)
    {
        ::SetWindowTextW(m_hEdit, m_path.c_str());
    }

    if (m_hWnd != nullptr)
    {
        ::InvalidateRect(m_hWnd, nullptr, FALSE);
    }
}

void AddressBar::SetPathWithLabel(const std::wstring& path,
                                  const std::wstring& label,
                                  bool              wholeLabel)
{
    // 清掉上一次可能留下的折叠前缀，避免串味
    m_prefixPath.clear();
    m_prefixLabel.clear();

    m_label      = label;
    m_wholeLabel = wholeLabel;
    SetPath(path);
}

void AddressBar::SetPathWithPrefix(const std::wstring& path,
                                   const std::wstring& prefixPath,
                                   const std::wstring& prefixLabel)
{
    m_prefixPath  = prefixPath;
    m_prefixLabel = prefixLabel;

    // 折叠模式自己不整条显示，靠 RebuildSegments 里的前缀分支处理
    m_wholeLabel = false;
    m_label.clear();

    SetPath(path);
}

// ----------------------------------------------------------------------------
// 标记当前提交的路径打不开（枚举失败）。
// 只作用于编辑框：保持编辑框不收起，把输入框文字标红。m_path 仍是用户输入的
// 原始路径，用户改动文字（可打印字符）时在子类过程里清掉错误态、恢复黑色。
// ----------------------------------------------------------------------------
void AddressBar::SetEditError(bool error)
{
    m_editError = error;

    // 编辑框在下一次重绘时按新颜色画；这里强制刷新一遍，红字立刻出来
    if (m_hEdit != nullptr)
    {
        ::InvalidateRect(m_hEdit, nullptr, TRUE);
    }
}

void AddressBar::RebuildSegments()
{
    m_segments.clear();
    m_hotIndex = -1;

    std::wstring p = m_path;
    if (p.empty())
    {
        return;
    }

    // 虚拟文件夹（「此电脑」这类）：路径是 ::{GUID}，没法切段，
    // 整条显示系统给的名字，点它就是回它自己
    //
    // 另一种是"整条显示 label"模式（m_wholeLabel）：从「主文件夹」双击进去的
    // 系统目录（文档、图片、下载…），地址栏就显示「文档」，不切路径。
    if (!m_label.empty() &&
        (m_wholeLabel || p.compare(0, 2, L"::") == 0 || p.compare(0, 6, L"shell:") == 0))
    {
        Segment segment;
        segment.text     = m_label;
        segment.fullPath = p;
        m_segments.push_back(segment);
        return;
    }

    // 折叠前缀模式：当前路径在某个系统文件夹（下载/图片/文档…）之下。
    // 第一段显示那个文件夹的名字（点它回文件夹本身），后面照常一段段切。
    //   例：...\Downloads\2025\abc → 「下载 > 2025 > abc」
    if (!m_prefixPath.empty() && !m_prefixLabel.empty())
    {
        std::wstring prefix = m_prefixPath;

        while (prefix.size() > 3 && (prefix.back() == L'\\' || prefix.back() == L'/'))
        {
            prefix.pop_back();
        }

        const bool isSelf = (::_wcsicmp(prefix.c_str(), p.c_str()) == 0);

        const bool underIt = (prefix.size() < p.size() &&
                              ::_wcsnicmp(prefix.c_str(), p.c_str(), prefix.size()) == 0 &&
                              (p[prefix.size()] == L'\\' || p[prefix.size()] == L'/'));

        if (isSelf || underIt)
        {
            Segment first;
            first.text     = m_prefixLabel;
            first.fullPath = prefix;
            m_segments.push_back(first);

            // 前缀之后剩下来的部分
            std::wstring rest = isSelf ? std::wstring() : p.substr(prefix.size());

            while (!rest.empty() && (rest.front() == L'\\' || rest.front() == L'/'))
            {
                rest.erase(rest.begin());
            }

            // 按反斜杠再切一次
            std::vector<std::wstring> parts;
            {
                std::wstring current;

                for (wchar_t ch : rest)
                {
                    if (ch == L'\\' || ch == L'/')
                    {
                        if (!current.empty())
                        {
                            parts.push_back(current);
                            current.clear();
                        }
                    }
                    else
                    {
                        current.push_back(ch);
                    }
                }

                if (!current.empty())
                {
                    parts.push_back(current);
                }
            }

            std::wstring accumulate = prefix;

            for (const std::wstring& part : parts)
            {
                accumulate += L"\\" + part;

                Segment segment;
                segment.text     = part;
                segment.fullPath = accumulate;
                m_segments.push_back(segment);
            }

            return;
        }
    }

    // 去掉末尾多余的斜杠，但保留 "C:\" 这种盘符根
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/'))
    {
        p.pop_back();
    }

    // 先按反斜杠切成若干名字
    std::vector<std::wstring> parts;
    {
        std::wstring current;
        for (wchar_t ch : p)
        {
            if (ch == L'\\' || ch == L'/')
            {
                if (!current.empty())
                {
                    parts.push_back(current);
                    current.clear();
                }
            }
            else
            {
                current.push_back(ch);
            }
        }
        if (!current.empty())
        {
            parts.push_back(current);
        }
    }

    if (parts.empty())
    {
        return;
    }

    // 拼回每一段对应的完整路径
    // 例：C:\Windows\System32  →
    //   { "C:",      "C:\" }
    //   { "Windows", "C:\Windows" }
    //   { "System32","C:\Windows\System32" }
    std::wstring accumulate = parts[0] + L"\\";

    Segment first;
    first.text     = parts[0];
    first.fullPath = accumulate;

    // 只有一个名字（就是盘符根目录）时，显示成 "C:\" 更直观
    if (parts.size() == 1 && !parts[0].empty() && parts[0].back() == L':')
    {
        first.text = parts[0] + L"\\";
    }

    m_segments.push_back(first);

    for (size_t i = 1; i < parts.size(); ++i)
    {
        accumulate += parts[i];

        Segment segment;
        segment.text     = parts[i];
        segment.fullPath = accumulate;
        m_segments.push_back(segment);

        if (i + 1 < parts.size())
        {
            accumulate += L'\\';
        }
    }
}

// ============================================================================
// 布局：算出每段的矩形（含"放不下时从中间省略"的处理）
// ============================================================================

void AddressBar::LayoutSegments(HDC hdc)
{
    RECT clientRect = {};
    ::GetClientRect(m_hWnd, &clientRect);

    int count = static_cast<int>(m_segments.size());
    m_segmentRects.assign(count, RECT{ 0, 0, 0, 0 });
    m_ellipsisRect = RECT{ 0, 0, 0, 0 };

    if (count == 0)
    {
        return;
    }

    HGDIOBJ oldFont = ::SelectObject(hdc, m_hFont);

    int padX     = Scale(kSegmentPadX);
    int sepWidth = Scale(kSeparatorWidth);
    int availWidth = clientRect.right - Scale(kPaddingX) * 2;

    // 每段文字宽度 + 内边距
    std::vector<int> widths(count, 0);
    for (int i = 0; i < count; ++i)
    {
        SIZE size = {};
        ::GetTextExtentPoint32W(hdc, m_segments[i].text.c_str(),
                                static_cast<int>(m_segments[i].text.size()), &size);
        widths[i] = size.cx + padX * 2;
    }

    // 总宽度
    int totalWidth = 0;
    for (int i = 0; i < count; ++i)
    {
        totalWidth += widths[i];
        if (i > 0)
        {
            totalWidth += sepWidth;
        }
    }

    // 放不下时：保留第一段（盘符）和最后几段，中间用 "…" 代过
    std::vector<bool> visible(count, true);

    if (totalWidth > availWidth && count > 2)
    {
        SIZE ellipsisSize = {};
        ::GetTextExtentPoint32W(hdc, L"\x2026", 1, &ellipsisSize);
        int ellipsisWidth = ellipsisSize.cx + padX * 2;

        for (int i = 1; i < count; ++i)
        {
            visible[i] = false;
        }

        int used = widths[0] + sepWidth + ellipsisWidth;
        for (int i = count - 1; i >= 1; --i)
        {
            if (used + widths[i] + sepWidth <= availWidth)
            {
                visible[i] = true;
                used += widths[i] + sepWidth;
            }
            else
            {
                break;
            }
        }
    }

    // 记录可见段，并生成矩形
    std::vector<int> visibleIndexes;
    for (int i = 0; i < count; ++i)
    {
        if (visible[i])
        {
            visibleIndexes.push_back(i);
        }
    }

    int x = Scale(kPaddingX);
    int previousIndex = -1;
    SIZE ellipsisSize = {};
    ::GetTextExtentPoint32W(hdc, L"\x2026", 1, &ellipsisSize);
    int ellipsisWidth = ellipsisSize.cx + padX * 2;

    for (size_t k = 0; k < visibleIndexes.size(); ++k)
    {
        int index = visibleIndexes[k];

        // 与前一段不连续 → 中间有被省略的段，先画一个 "…"
        if (previousIndex >= 0 && index != previousIndex + 1)
        {
            m_ellipsisRect.left   = x;
            m_ellipsisRect.right  = x + ellipsisWidth;
            m_ellipsisRect.top    = 0;
            m_ellipsisRect.bottom = clientRect.bottom;
            x += ellipsisWidth + sepWidth;
        }

        RECT rect = { x, 0, x + widths[index], clientRect.bottom };
        m_segmentRects[index] = rect;
        x += widths[index];

        if (k + 1 < visibleIndexes.size())
        {
            x += sepWidth;
        }

        previousIndex = index;
    }

    ::SelectObject(hdc, oldFont);
}

// ============================================================================
// 绘制
// ============================================================================

void AddressBar::Draw(HDC hdc)
{
    RECT clientRect = {};
    ::GetClientRect(m_hWnd, &clientRect);

    // 背景
    ::FillRect(hdc, &clientRect, ::GetSysColorBrush(COLOR_WINDOW));

    // 编辑模式：输入框自己填白，这里给它描一圈边框
    // （输入框内缩了 1 像素，这圈线正好露在外面，不会被输入框盖住；
    //   之前靠输入框自己的 STATICEDGE，右边和下边会被父窗口边缘裁掉）
    if (m_editing)
    {
        RECT frame = clientRect;
        ::FrameRect(hdc, &frame, ::GetSysColorBrush(COLOR_3DLIGHT));
        return;
    }

    LayoutSegments(hdc);

    HGDIOBJ oldFont = ::SelectObject(hdc, m_hFont);
    ::SetBkMode(hdc, TRANSPARENT);
    ::SetTextColor(hdc, ::GetSysColor(COLOR_WINDOWTEXT));

    int count = static_cast<int>(m_segments.size());
    int sepWidth = Scale(kSeparatorWidth);

    // 省略号
    if (m_ellipsisRect.right > m_ellipsisRect.left)
    {
        ::SetTextColor(hdc, kSeparatorColor);
        ::DrawTextW(hdc, L"\x2026", -1, &m_ellipsisRect,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        ::SetTextColor(hdc, ::GetSysColor(COLOR_WINDOWTEXT));
    }

    for (int i = 0; i < count; ++i)
    {
        RECT rect = m_segmentRects[i];
        if (rect.right <= rect.left)
        {
            continue;   // 该段被省略
        }

        // 悬停 / 拖动落点背景
        if (i == m_hotIndex || i == m_dropIndex)
        {
            HBRUSH hotBrush = ::CreateSolidBrush((i == m_dropIndex) ? kDropHighlightColor : kHotColor);
            HPEN   noPen    = ::CreatePen(PS_NULL, 0, 0);
            HGDIOBJ oldBrush = ::SelectObject(hdc, hotBrush);
            HGDIOBJ oldPen   = ::SelectObject(hdc, noPen);

            ::RoundRect(hdc, rect.left, rect.top + Scale(2),
                        rect.right, rect.bottom - Scale(2),
                        kCornerRadius, kCornerRadius);

            ::SelectObject(hdc, oldPen);
            ::SelectObject(hdc, oldBrush);
            ::DeleteObject(noPen);
            ::DeleteObject(hotBrush);
        }

        // 段文字
        RECT textRect = rect;
        ::DrawTextW(hdc, m_segments[i].text.c_str(), -1, &textRect,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        // 段与段之间的 ">"
        // 下一段的左边就是本段右边 + sepWidth
        bool hasNext = false;
        for (int j = i + 1; j < count; ++j)
        {
            if (m_segmentRects[j].right > m_segmentRects[j].left)
            {
                hasNext = true;
                break;
            }
        }

        if (hasNext)
        {
            RECT sepRect = { rect.right, rect.top, rect.right + sepWidth, rect.bottom };

            // 段之间的箭头：贴预先画好的抗锯齿小位图（几何对称、边缘平滑）
            EnsureSeparatorBitmap();

            if (m_separatorBitmap != nullptr)
            {
                const int bitmapX = sepRect.left +
                                    ((sepRect.right - sepRect.left) - m_separatorBmpWidth) / 2;
                const int bitmapY = sepRect.top +
                                    ((sepRect.bottom - sepRect.top) - m_separatorBmpHeight) / 2;

                HDC     memoryDC  = ::CreateCompatibleDC(hdc);
                HGDIOBJ oldBitmap = ::SelectObject(memoryDC, m_separatorBitmap);

                BLENDFUNCTION blend = {};
                blend.BlendOp             = AC_SRC_OVER;
                blend.SourceConstantAlpha = 255;
                blend.AlphaFormat         = AC_SRC_ALPHA;

                ::AlphaBlend(hdc, bitmapX, bitmapY, m_separatorBmpWidth, m_separatorBmpHeight,
                             memoryDC, 0, 0, m_separatorBmpWidth, m_separatorBmpHeight, blend);

                ::SelectObject(memoryDC, oldBitmap);
                ::DeleteDC(memoryDC);
            }
        }
    }

    ::SelectObject(hdc, oldFont);
}

// ============================================================================
// 编辑模式
// ============================================================================

void AddressBar::BeginEditing()
{
    BeginEditingImpl();
}

// ----------------------------------------------------------------------------
// 算编辑框矩形：按字体一行行高定高，在父客户区里垂直居中。
//
// 单行 EDIT 控件的文字是贴顶排的、不会自己垂直居中；以前把编辑框铺满整个
// 地址栏高度，输入文字基线就比平时面包屑（DT_VCENTER 居中）高出一截。
// 这里高度只取一行字 + 上下内边距，再整体垂直居中，两边基线对齐。
// ----------------------------------------------------------------------------
void AddressBar::ComputeEditGeometry(RECT& rect) const
{
    RECT clientRect = {};
    ::GetClientRect(m_hWnd, &clientRect);

    const int inset = 1;
    int editWidth = clientRect.right - inset * 2;
    if (editWidth < 1) { editWidth = 1; }

    // 取当前字体一行文字的高度（兜底 13，取不到字体度量时用）
    int lineHeight = 13;
    HDC hdc = ::GetDC(m_hWnd);
    if (hdc != nullptr)
    {
        HGDIOBJ oldFont = ::SelectObject(hdc, m_hFont);
        TEXTMETRICW metrics = {};
        if (::GetTextMetricsW(hdc, &metrics))
        {
            lineHeight = metrics.tmHeight;
        }
        ::SelectObject(hdc, oldFont);
        ::ReleaseDC(m_hWnd, hdc);
    }

    const int clientHeight = clientRect.bottom - inset * 2;
    int editHeight = lineHeight + Scale(4);   // 上下各留 2px 内边距
    if (editHeight > clientHeight) { editHeight = clientHeight; }
    if (editHeight < 1)            { editHeight = 1; }

    // 垂直居中：剩余高度平分到上下
    const int editY = inset + (clientHeight - editHeight) / 2;

    rect.left   = inset;
    rect.top    = editY;
    rect.right  = inset + editWidth;
    rect.bottom = editY + editHeight;
}

void AddressBar::BeginEditingImpl()
{
    if (m_editing)
    {
        return;
    }

    // 重新进编辑框时清掉上一次的失败红字：现在看的是待编辑内容，不该继承旧错误态
    m_editError = false;

    if (m_hEdit == nullptr)
    {
        m_hEdit = ::CreateWindowExW(
            0,
            L"EDIT", L"",
            WS_CHILD | ES_AUTOHSCROLL | ES_LEFT,
            0, 0, 0, 0,
            m_hWnd,
            nullptr,
            reinterpret_cast<HINSTANCE>(::GetWindowLongPtrW(m_hWnd, GWLP_HINSTANCE)),
            nullptr);

        if (m_hEdit == nullptr)
        {
            return;
        }

        if (m_hFont != nullptr)
        {
            ::SendMessageW(m_hEdit, WM_SETFONT, reinterpret_cast<WPARAM>(m_hFont), TRUE);
        }

        ::SetWindowSubclass(m_hEdit, &AddressBar::EditSubclassProc, 1,
                            reinterpret_cast<DWORD_PTR>(this));
    }

    // 编辑框高度按一行文字算、垂直居中（见 ComputeEditGeometry 的说明），
    // 不再铺满整个地址栏高度。
    RECT editRect = {};
    ComputeEditGeometry(editRect);

    ::SetWindowPos(m_hEdit, HWND_TOP,
                   editRect.left, editRect.top,
                   editRect.right - editRect.left,
                   editRect.bottom - editRect.top,
                   SWP_SHOWWINDOW);

    m_editing = true;
    ::SetWindowTextW(m_hEdit, m_path.c_str());

    // 复用上次隐藏过的编辑框时，先把焦点让到父窗口、再切回编辑框：强制它走一遍
    // WM_SETFOCUS 重建插入符。隐藏时插入符已随窗口销毁，要是焦点没真正离开过，
    // 再次显示不会重发 WM_SETFOCUS，就会出现"框在、字在、竖线不显示"。
    ::SetFocus(m_hWnd);
    ::SetFocus(m_hEdit);
    ::ShowCaret(m_hEdit);

    ::SendMessageW(m_hEdit, EM_SETSEL, 0, -1);
}

void AddressBar::EndEditing()
{
    if (!m_editing)
    {
        return;
    }

    m_editing = false;

    if (m_hEdit != nullptr)
    {
        ::ShowWindow(m_hEdit, SW_HIDE);
    }

    ::InvalidateRect(m_hWnd, nullptr, FALSE);
}

void AddressBar::CommitEditing()
{
    if (m_hEdit == nullptr)
    {
        return;
    }

    wchar_t buffer[2048] = {};
    ::GetWindowTextW(m_hEdit, buffer, ARRAYSIZE(buffer));

    std::wstring path = buffer;

    // 去掉首尾空白（这里手写，避免引入额外依赖）
    while (!path.empty() && (path.front() == L' ' || path.front() == L'\t'))
    {
        path.erase(path.begin());
    }
    while (!path.empty() && (path.back() == L' ' || path.back() == L'\t'))
    {
        path.pop_back();
    }

    if (path.empty())
    {
        // 空输入等于放弃编辑，退回分段显示
        EndEditing();
        return;
    }

    // 只输入了 "C:" 这种盘符，补一个反斜杠
    if (path.size() == 2 && path[1] == L':')
    {
        path += L'\\';
    }

    // 注意：这里不先收起编辑框。提交给主窗口后，枚举成功由主窗口落地时收起；
    // 枚举失败则保留编辑框、把字染红，让用户直接改。
    if (m_navigateCallback)
    {
        m_navigateCallback(path);
    }
}

// ============================================================================
// 消息处理
// ============================================================================

LRESULT AddressBar::HandleMessage(HWND, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_PAINT:
    {
        PAINTSTRUCT paintStruct = {};
        HDC hdc = ::BeginPaint(m_hWnd, &paintStruct);
        Draw(hdc);
        ::EndPaint(m_hWnd, &paintStruct);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    // 编辑框绘制前父窗口先设文字颜色：失败态染红，正常黑色。
    // EDIT 自己 SetTextColor 不生效，必须由父窗口在这条消息里设。
    case WM_CTLCOLOREDIT:
    {
        HDC hdcEdit = reinterpret_cast<HDC>(wParam);
        ::SetBkMode(hdcEdit, TRANSPARENT);
        ::SetTextColor(hdcEdit, m_editError ? kErrorColor : ::GetSysColor(COLOR_WINDOWTEXT));
        return reinterpret_cast<LRESULT>(::GetSysColorBrush(COLOR_WINDOW));
    }

    case WM_SIZE:
        if (m_hEdit != nullptr && m_editing)
        {
            RECT editRect = {};
            ComputeEditGeometry(editRect);

            ::SetWindowPos(m_hEdit, HWND_TOP,
                           editRect.left, editRect.top,
                           editRect.right - editRect.left,
                           editRect.bottom - editRect.top,
                           SWP_NOACTIVATE);
        }
        ::InvalidateRect(m_hWnd, nullptr, FALSE);
        return 0;

    case WM_MOUSEMOVE:
    {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };

        int hot = -1;
        for (size_t i = 0; i < m_segmentRects.size(); ++i)
        {
            const RECT& rect = m_segmentRects[i];
            if (rect.right > rect.left && ::PtInRect(&rect, pt))
            {
                hot = static_cast<int>(i);
                break;
            }
        }

        if (hot != m_hotIndex)
        {
            m_hotIndex = hot;
            ::InvalidateRect(m_hWnd, nullptr, FALSE);
        }

        // 注册"鼠标离开"通知（只需一次）
        if (!m_trackingLeave)
        {
            TRACKMOUSEEVENT track = {};
            track.cbSize    = sizeof(track);
            track.dwFlags   = TME_LEAVE;
            track.hwndTrack = m_hWnd;
            ::TrackMouseEvent(&track);
            m_trackingLeave = true;
        }

        return 0;
    }

    case WM_MOUSELEAVE:
        m_trackingLeave = false;
        if (m_hotIndex != -1)
        {
            m_hotIndex = -1;
            ::InvalidateRect(m_hWnd, nullptr, FALSE);
        }
        return 0;

    case WM_LBUTTONUP:
    {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };

        // 点到某一段 → 跳过去
        for (size_t i = 0; i < m_segmentRects.size(); ++i)
        {
            const RECT& rect = m_segmentRects[i];
            if (rect.right > rect.left && ::PtInRect(&rect, pt))
            {
                if (m_navigateCallback)
                {
                    std::wstring target = m_segments[i].fullPath;
                    m_navigateCallback(target);
                }
                return 0;
            }
        }

        // 点到空白 → 进入手动输入
        BeginEditingImpl();
        return 0;
    }

    // 鼠标移进时注册"离开"通知
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT)
        {
            ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        break;

    default:
        break;
    }

    return ::DefWindowProcW(m_hWnd, msg, wParam, lParam);
}

// ============================================================================
// 输入框的子类过程
// ============================================================================

LRESULT CALLBACK AddressBar::EditSubclassProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                              UINT_PTR idSubclass, DWORD_PTR refData)
{
    AddressBar* self = reinterpret_cast<AddressBar*>(refData);

    if (msg == WM_KEYDOWN)
    {
        if (wParam == VK_RETURN && self != nullptr)
        {
            self->CommitEditing();
            return 0;
        }
        if (wParam == VK_ESCAPE && self != nullptr)
        {
            self->EndEditing();
            return 0;
        }
    }

    // 屏蔽回车字符，避免系统"叮"一声；其余字符（含退格、删除、普通打字）
    // 只要改了文字就清掉失败红字，恢复黑色——用户已经在改路径了。
    if (msg == WM_CHAR)
    {
        if (wParam == L'\r')
        {
            return 0;
        }

        if (self != nullptr && self->m_editError)
        {
            self->m_editError = false;
            if (self->m_hEdit != nullptr)
            {
                ::InvalidateRect(self->m_hEdit, nullptr, TRUE);
            }
        }
    }

    // 失去焦点就退出编辑（点别处时自动回到分段显示）
    if (msg == WM_KILLFOCUS && self != nullptr)
    {
        self->EndEditing();
        return 0;
    }

    if (msg == WM_NCDESTROY)
    {
        ::RemoveWindowSubclass(hWnd, &AddressBar::EditSubclassProc, idSubclass);
    }

    return ::DefSubclassProc(hWnd, msg, wParam, lParam);
}
