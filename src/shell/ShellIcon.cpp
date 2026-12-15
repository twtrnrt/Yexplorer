// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/shell/ShellIcon.cpp
//
// 图标缓存实现。
// ============================================================================

#include "ShellIcon.h"
#include "core/Logger.h"

#include <cstring>
#include <chrono>
#include <cwctype>
#include <vector>
#include <algorithm>
#include <shlobj.h>      // SHParseDisplayName（虚拟项取图标要靠它换成 PIDL）
#include <shlwapi.h>
#include <shobjidl.h>     // IShellItemImageFactory（缩略图按边长取位图）
#include <wincodec.h>     // WIC（工厂提取失败时的自解码兜底）

#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace
{

// ----------------------------------------------------------------------------
// 2.4 第一轮可出缩略图的位图格式（小写、含点号）。
// 后续加 PDF / 视频首帧 / PSD 这类，只扩这张表和后台提取分支，主流程不动。
// ----------------------------------------------------------------------------
bool IsThumbnailableExtension(const std::wstring& extension)
{
    static const wchar_t* const kThumbExtensions[] = {
        L".jpg", L".jpeg", L".png", L".bmp",
        L".gif", L".webp", L".tiff", L".tif"
    };
    for (const wchar_t* ext : kThumbExtensions)
    {
        if (extension == ext)
        {
            return true;
        }
    }
    return false;
}

// ----------------------------------------------------------------------------
// 用「假文件名」按扩展名取系统图标索引
//
// 关键：带 SHGFI_USEFILEATTRIBUTES 标志时，系统不会真的去访问这个文件，
//       只按传入的文件名（扩展名）和属性去图标表里匹配。
//       这是最快的方式，一次几微秒。
// ----------------------------------------------------------------------------
int QueryIconIndexByExtension(const std::wstring& extension, bool large)
{
    // 构造一个假文件名，例如 ".dll" → "file.dll"
    std::wstring fakeName = L"file";
    fakeName += extension;

    SHFILEINFOW fileInfo = {};
    DWORD_PTR result = ::SHGetFileInfoW(
        fakeName.c_str(),
        FILE_ATTRIBUTE_NORMAL,
        &fileInfo,
        sizeof(fileInfo),
        SHGFI_SYSICONINDEX | (large ? SHGFI_LARGEICON : SHGFI_SMALLICON) | SHGFI_USEFILEATTRIBUTES);

    if (result == 0)
    {
        return 0;   // 取不到就用 0 号图标（系统默认文件图标）
    }
    return fileInfo.iIcon;
}

// ----------------------------------------------------------------------------
// 取文件夹图标
//
// 【注意这里踩过坑】
//   一开始用 "C:\\" 当样本，结果系统把它识别成「驱动器」，返回的是硬盘图标，
//   导致列表里所有文件夹都显示成硬盘。
//   正确做法是传一个普通名字（如 "folder"）：配合 SHGFI_USEFILEATTRIBUTES，
//   系统不会去访问它，只按「这是一个目录」来给图标 —— 得到的就是标准黄色文件夹。
// ----------------------------------------------------------------------------
int QueryFolderIconIndex(bool large)
{
    SHFILEINFOW fileInfo = {};
    DWORD_PTR result = ::SHGetFileInfoW(
        L"folder",
        FILE_ATTRIBUTE_DIRECTORY,
        &fileInfo,
        sizeof(fileInfo),
        SHGFI_SYSICONINDEX | (large ? SHGFI_LARGEICON : SHGFI_SMALLICON) | SHGFI_USEFILEATTRIBUTES);

    if (result == 0)
    {
        return 0;
    }
    return fileInfo.iIcon;
}

// ----------------------------------------------------------------------------
// 把 HICON 拆成 32 位 BGRA 像素（落盘用）
//
// 图标里真正决定外观的是颜色位图，透明靠 alpha 通道。
// 有些老图标只有 24 位色（没有 alpha），这时用它的 1 位掩码反推 alpha，
// 免得存下来的图变成"整块不透明"。
// ----------------------------------------------------------------------------
bool ExtractIconBits(HICON icon, std::vector<BYTE>& pixels, int& width, int& height)
{
    if (icon == nullptr)
    {
        return false;
    }

    ICONINFO info = {};
    if (!::GetIconInfo(icon, &info))
    {
        return false;
    }

    const auto cleanup = [&info]()
    {
        if (info.hbmColor != nullptr) { ::DeleteObject(info.hbmColor); }
        if (info.hbmMask  != nullptr) { ::DeleteObject(info.hbmMask);  }
    };

    if (info.hbmColor == nullptr)
    {
        cleanup();
        return false;
    }

    BITMAP bitmap = {};
    if (::GetObjectW(info.hbmColor, sizeof(bitmap), &bitmap) == 0)
    {
        cleanup();
        return false;
    }

    width  = bitmap.bmWidth;
    height = bitmap.bmHeight;

    // 图标最大就到 256；超过这个范围的当作异常数据，不存
    if (width <= 0 || height <= 0 || width > 256 || height > 256)
    {
        cleanup();
        return false;
    }

    // 负高度 = 自上而下存，和屏幕显示顺序一致，省得后面又要翻
    BITMAPINFO bitmapInfo = {};
    bitmapInfo.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bitmapInfo.bmiHeader.biWidth       = width;
    bitmapInfo.bmiHeader.biHeight      = -height;
    bitmapInfo.bmiHeader.biPlanes      = 1;
    bitmapInfo.bmiHeader.biBitCount    = 32;
    bitmapInfo.bmiHeader.biCompression = BI_RGB;

    pixels.assign(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u, 0);

    HDC screenDc = ::GetDC(nullptr);
    const int lines = ::GetDIBits(screenDc, info.hbmColor, 0, height,
                                  pixels.data(), &bitmapInfo, DIB_RGB_COLORS);
    ::ReleaseDC(nullptr, screenDc);

    if (lines == 0)
    {
        cleanup();
        pixels.clear();
        return false;
    }

    // 先看有没有 alpha
    bool hasAlpha = false;
    for (size_t index = 3; index < pixels.size(); index += 4)
    {
        if (pixels[index] != 0)
        {
            hasAlpha = true;
            break;
        }
    }

    if (!hasAlpha && info.hbmMask != nullptr)
    {
        // 掩码是 1 位：1 = 透明，0 = 不透明
        const int maskStride = ((width + 31) / 32) * 4;
        std::vector<BYTE> mask(static_cast<size_t>(maskStride) * static_cast<size_t>(height), 0);

        BITMAPINFO maskInfo = {};
        maskInfo.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        maskInfo.bmiHeader.biWidth       = width;
        maskInfo.bmiHeader.biHeight      = -height;
        maskInfo.bmiHeader.biPlanes      = 1;
        maskInfo.bmiHeader.biBitCount    = 1;
        maskInfo.bmiHeader.biCompression = BI_RGB;
        maskInfo.bmiColors[0].rgbBlue = 0;
        maskInfo.bmiColors[0].rgbGreen = 0;
        maskInfo.bmiColors[0].rgbRed = 0;
        maskInfo.bmiColors[0].rgbReserved = 0;
        maskInfo.bmiColors[1].rgbBlue = 255;
        maskInfo.bmiColors[1].rgbGreen = 255;
        maskInfo.bmiColors[1].rgbRed = 255;
        maskInfo.bmiColors[1].rgbReserved = 0;

        HDC maskDc = ::GetDC(nullptr);
        ::GetDIBits(maskDc, info.hbmMask, 0, height, mask.data(), &maskInfo, DIB_RGB_COLORS);
        ::ReleaseDC(nullptr, maskDc);

        for (int y = 0; y < height; ++y)
        {
            const BYTE* row = mask.data() + static_cast<size_t>(maskStride) * y;
            for (int x = 0; x < width; ++x)
            {
                const bool transparent = ((row[x / 8] >> (7 - (x % 8))) & 1) != 0;
                pixels[(static_cast<size_t>(y) * width + x) * 4 + 3] = transparent ? 0 : 255;
            }
        }
    }
    else if (!hasAlpha)
    {
        // 连掩码都没有：当作不透明
        for (size_t index = 3; index < pixels.size(); index += 4)
        {
            pixels[index] = 255;
        }
    }

    cleanup();
    return true;
}

// ----------------------------------------------------------------------------
// 把存盘的像素还原成 HICON（透明度靠 alpha，掩码给全 0）
// ----------------------------------------------------------------------------
HICON CreateIconFromBits(int width, int height, const std::vector<BYTE>& pixels)
{    if (width <= 0 || height <= 0 ||
        pixels.size() != static_cast<size_t>(width) * static_cast<size_t>(height) * 4u)
    {
        return nullptr;
    }

    BITMAPINFO colorInfo = {};
    colorInfo.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    colorInfo.bmiHeader.biWidth       = width;
    colorInfo.bmiHeader.biHeight      = -height;
    colorInfo.bmiHeader.biPlanes      = 1;
    colorInfo.bmiHeader.biBitCount    = 32;
    colorInfo.bmiHeader.biCompression = BI_RGB;

    void*   colorBits = nullptr;
    HBITMAP colorBitmap = ::CreateDIBSection(nullptr, &colorInfo, DIB_RGB_COLORS,
                                             &colorBits, nullptr, 0);
    if (colorBitmap == nullptr || colorBits == nullptr)
    {
        if (colorBitmap != nullptr) { ::DeleteObject(colorBitmap); }
        return nullptr;
    }
    std::memcpy(colorBits, pixels.data(), pixels.size());

    // 掩码给全 0（不透明）：透明像素靠 alpha = 0 藏起来，ImageList 走 ILC_COLOR32 认 alpha
    const int maskStride = ((width + 15) / 16) * 2;   // CreateBitmap 的 1 位位图按 2 字节对齐
    std::vector<BYTE> maskBits(static_cast<size_t>(maskStride) * static_cast<size_t>(height), 0);
    HBITMAP maskBitmap = ::CreateBitmap(width, height, 1, 1, maskBits.data());

    ICONINFO info = {};
    info.fIcon    = TRUE;
    info.hbmColor = colorBitmap;
    info.hbmMask  = maskBitmap;

    HICON icon = ::CreateIconIndirect(&info);

    ::DeleteObject(colorBitmap);
    if (maskBitmap != nullptr) { ::DeleteObject(maskBitmap); }

    return icon;
}

// ----------------------------------------------------------------------------
// 全透明图标：后台还没取到图标时，用它先占住格子
//
// 不用"通用文件图标"是因为那会显示一个错图案；全透明就是"留空"，
// 但图标位仍然占着，文字不会因为没图标而左移。
// ----------------------------------------------------------------------------
HICON CreateTransparentIcon(int side)
{
    if (side <= 0)
    {
        return nullptr;
    }

    // 彩色位图：32 位全 0（BGRA 全 0）
    BITMAPINFO colorInfo = {};
    colorInfo.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    colorInfo.bmiHeader.biWidth       = side;
    colorInfo.bmiHeader.biHeight      = -side;
    colorInfo.bmiHeader.biPlanes      = 1;
    colorInfo.bmiHeader.biBitCount    = 32;
    colorInfo.bmiHeader.biCompression = BI_RGB;

    void*   colorBits   = nullptr;
    HBITMAP colorBitmap = ::CreateDIBSection(nullptr, &colorInfo, DIB_RGB_COLORS,
                                             &colorBits, nullptr, 0);
    if (colorBitmap == nullptr)
    {
        return nullptr;
    }
    if (colorBits != nullptr)
    {
        std::memset(colorBits, 0, static_cast<size_t>(side) * side * 4u);
    }

    // 掩码全 1：1 位掩码里 1 = 全透明。占位要的就是什么都不显示；
    // 若掩码给全 0（不透明），彩色位的黑色会被实打实画出来，形成黑色色块。
    const int maskStride = ((side + 15) / 16) * 2;   // CreateBitmap 的 1 位位图按 2 字节对齐
    std::vector<BYTE> maskBits(static_cast<size_t>(maskStride) * side, 0xFF);
    HBITMAP maskBitmap = ::CreateBitmap(side, side, 1, 1, maskBits.data());

    ICONINFO info = {};
    info.fIcon    = TRUE;
    info.hbmColor = colorBitmap;
    info.hbmMask  = maskBitmap;

    HICON icon = ::CreateIconIndirect(&info);

    ::DeleteObject(colorBitmap);
    if (maskBitmap != nullptr) { ::DeleteObject(maskBitmap); }

    return icon;
}

} // namespace

namespace shell
{

IconCache::IconCache() = default;

IconCache::~IconCache()
{
    // 先停后台线程：它可能还在写磁盘缓存，不能让它踩着正在析构的对象跑
    StopWorker();

    // 退出时打一条统计：验证"第二次打开走磁盘、不再读源文件"靠它
    if (m_diskCache != nullptr)
    {
        Logger::Info(L"图标磁盘缓存统计：命中 " + std::to_wstring(m_diskCache->HitCount()) +
                     L" 次，未命中 " + std::to_wstring(m_diskCache->MissCount()) +
                     L" 次，本次新增约 " + std::to_wstring(m_diskCache->CurrentBytes() / 1024) + L" KB");

        // 真去系统挖图标的次数和总耗时：第一次打开目录的"卡"花在哪，看这条
        const long long extractCount = m_extractCount.load();
        const long long extractTotalMs = m_extractTotalMs.load();
        const long long averageMs = (extractCount > 0) ? (extractTotalMs / extractCount) : 0;
        Logger::Info(L"图标提取：去系统挖 " + std::to_wstring(extractCount) +
                     L" 次，合计 " + std::to_wstring(extractTotalMs) +
                     L" ms（平均 " + std::to_wstring(averageMs) + L" ms/次）");
    }

    // m_systemImageList / m_mediumSystemImageList / m_largeSystemImageList
    // 由 wil::com_ptr 自动释放
    m_hImageList       = nullptr;
    m_hMediumImageList = nullptr;
    m_hLargeImageList  = nullptr;

    // 96 / 128 / 256 自建列表是我们自己创建的，需要显式销毁
    if (m_hList96   != nullptr) { ::ImageList_Destroy(m_hList96);   m_hList96   = nullptr; }
    if (m_hList128 != nullptr) { ::ImageList_Destroy(m_hList128); m_hList128 = nullptr; }
    if (m_hJumboList != nullptr) { ::ImageList_Destroy(m_hJumboList); m_hJumboList = nullptr; }

    // 快捷方式箭头是我们自己从系统列表 GetIcon 取出来的，需要自己销毁
    if (m_arrowSmall  != nullptr) { ::DestroyIcon(m_arrowSmall);  m_arrowSmall  = nullptr; }
    if (m_arrowLarge  != nullptr) { ::DestroyIcon(m_arrowLarge);  m_arrowLarge  = nullptr; }
}

bool IconCache::Initialize()
{
    if (m_initialized)
    {
        return true;
    }

    // SHIL_SMALL     ：系统小图标列表（16px，列表/详细信息视图用这个）
    // SHIL_LARGE     ：系统中图标列表（32px，「打开方式」那两个窗口的列表用）
    // SHIL_EXTRALARGE：系统大图标列表（48px，「大图标」视图用这个）
    // 直接把 IImageList 当 HIMAGELIST 用是官方支持的用法
    HRESULT hr = ::SHGetImageList(SHIL_SMALL, IID_PPV_ARGS(m_systemImageList.put()));
    if (FAILED(hr))
    {
        return false;
    }

    m_hImageList = reinterpret_cast<HIMAGELIST>(m_systemImageList.get());

    // 中图标列表拿不到不算失败：那两个窗口退化成没图标，别的功能不受影响
    if (SUCCEEDED(::SHGetImageList(SHIL_LARGE, IID_PPV_ARGS(m_mediumSystemImageList.put())))
        && m_mediumSystemImageList != nullptr)
    {
        m_hMediumImageList = reinterpret_cast<HIMAGELIST>(m_mediumSystemImageList.get());
    }

    // 大图标列表拿不到不算失败：界面照样能用，只是「大图标」视图会没有图标
    if (SUCCEEDED(::SHGetImageList(SHIL_EXTRALARGE, IID_PPV_ARGS(m_largeSystemImageList.put())))
        && m_largeSystemImageList != nullptr)
    {
        m_hLargeImageList = reinterpret_cast<HIMAGELIST>(m_largeSystemImageList.get());
    }

    // 256px 档：自建 256 列表。系统 Jumbo 是共享列表，不允许往里追加自定义图标，
    // 硬塞会追加失败 → 空白格，所以这里和 96/128 一样自己建。
    m_hJumboList = ::ImageList_Create(256, 256, ILC_COLOR32 | ILC_MASK, 32, 16);

    // 96 / 128px 档：系统没有现成列表，自建对应边长的 32 位列表。
    // 后台提取的大图标的像素转成 HICON 后追加进这里，槽位尺寸随档位走，不会被压回 48。
    m_hList96  = ::ImageList_Create(96,  96,  ILC_COLOR32 | ILC_MASK, 32, 16);
    m_hList128 = ::ImageList_Create(128, 128, ILC_COLOR32 | ILC_MASK, 32, 16);

    // 文件夹图标只查一次，之后所有文件夹共用
    m_folderIconIndex      = QueryFolderIconIndex(false);
    m_largeFolderIconIndex = QueryFolderIconIndex(true);

    // 全透明占位图标：后台还没取到图标时先占住格子（屏幕上什么都不显示）
    if (HICON placeholder = CreateTransparentIcon(16))
    {
        m_placeholderSmall = ::ImageList_ReplaceIcon(m_hImageList, -1, placeholder);
        ::DestroyIcon(placeholder);
    }
    if (m_hLargeImageList != nullptr)
    {
        if (HICON largePlaceholder = CreateTransparentIcon(48))
        {
            m_placeholderLarge = ::ImageList_ReplaceIcon(m_hLargeImageList, -1, largePlaceholder);
            ::DestroyIcon(largePlaceholder);
        }
    }
    if (m_hList96 != nullptr)
    {
        if (HICON p = CreateTransparentIcon(96))
        {
            m_placeholder96 = ::ImageList_ReplaceIcon(m_hList96, -1, p);
            ::DestroyIcon(p);
        }
    }
    if (m_hList128 != nullptr)
    {
        if (HICON p = CreateTransparentIcon(128))
        {
            m_placeholder128 = ::ImageList_ReplaceIcon(m_hList128, -1, p);
            ::DestroyIcon(p);
        }
    }
    if (m_hJumboList != nullptr)
    {
        if (HICON p = CreateTransparentIcon(256))
        {
            m_placeholder256 = ::ImageList_ReplaceIcon(m_hJumboList, -1, p);
            ::DestroyIcon(p);
        }
    }

    // 三张自建大列表各预填一份默认信封文件图 / 默认文件夹图，作为后台取不到图时的兜底槽。
    // 槽位是自建体系内编号，后续兜底直接引用，不再回头借系统列表槽位号（避免两套编号串图）。
    AddFallbackIcons(m_hList96,   IconSize::Extra96);
    AddFallbackIcons(m_hList128,  IconSize::Extra128);
    AddFallbackIcons(m_hJumboList, IconSize::Extra256);

    // 磁盘成品缓存：exe/lnk 这类"必须读文件"的图标，第一次挖出来后存成小图，
    // 以后直接读小图，不再碰源文件（资源管理器不卡就是靠这一层）
    //
    // 预算 256MB：96/128/256 档改成逐文件后，一张 256 图标约 263KB、128 约 66KB，
    // 32MB 根本放不下一个正常目录。（超预算时按"最后使用"从旧到新清）
    m_diskCache = std::make_unique<IconDiskCache>();
    if (!m_diskCache->Initialize(L"icons", 256LL * 1024 * 1024))
    {
        m_diskCache.reset();    // 建不出目录就退回"不缓存"，功能不受影响
    }

    // 缩略图磁盘成品缓存：单独 thumbs 目录（按扩展名分一级子目录），
    // 预算 512MB —— 缩略图比图标大，且现在各档都按文件存。
    m_thumbDiskCache = std::make_unique<IconDiskCache>();
    if (!m_thumbDiskCache->Initialize(L"thumbs", 512LL * 1024 * 1024))
    {
        m_thumbDiskCache.reset();
    }

    m_initialized = true;

    return true;
}

std::wstring IconCache::ExtractExtension(const std::wstring& name)
{
    size_t dotPos = name.find_last_of(L'.');
    if (dotPos == std::wstring::npos || dotPos == 0 || dotPos + 1 >= name.size())
    {
        return L"";
    }

    std::wstring extension = name.substr(dotPos);
    for (auto& ch : extension)
    {
        ch = static_cast<wchar_t>(::towlower(ch));
    }
    return extension;
}

bool IconCache::IsThumbnailable(const std::wstring& name)
{
    return IsThumbnailableExtension(ExtractExtension(name));
}

bool IconCache::IsEmbeddedIconExtension(const std::wstring& name)
{
    // 图标内嵌在文件自身（或来自快捷方式目标），不随默认打开方式变化
    static const wchar_t* const kEmbeddedIconExtensions[] = {
        L".exe",       // 可执行程序：图标内嵌在 exe 里
        L".lnk",       // 快捷方式：图标来自指向的目标
        L".ico",       // 图标文件：本身就是一个图标
        L".scr",       // 屏幕保护程序
        L".cpl",       // 控制面板小程序
        L".url",       // 网址快捷方式
        L".msi",       // 安装包
        L".appref-ms", // ClickOnce 快捷方式
    };

    const std::wstring extension = ExtractExtension(name);
    if (extension.empty())
    {
        return false;
    }
    for (auto candidate : kEmbeddedIconExtensions)
    {
        if (extension == candidate)
        {
            return true;
        }
    }
    return false;
}

// ============================================================================
// 扩展名分组：这个后缀的图该「逐文件」还是「按扩展名共享一张」
//
// 判据只有「实际取到的图」，不看注册表声明：
//   ① 该后缀有文件成功出过缩略图        → 逐文件（最硬证据）
//   ② 该后缀的逐文件图标出现两种不同像素 → 逐文件（图标随内容变，cdr 就是这种）
//   ③ 连取 3 个样本像素完全一样          → 共享一张（pdf/txt 就是这种）
// Unknown 期间先按逐文件试；本次运行该后缀缩略图连失败 3 次就改按共享（失败账只存内存）。
// 结论落在 %LOCALAPPDATA%\FileExplorer\iconclass.txt，纯文本，人能读也能手改。
// ============================================================================

std::wstring IconCache::ClassFilePath()
{
    PWSTR base = nullptr;
    std::wstring dir;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base)) && base != nullptr)
    {
        dir = base;
        ::CoTaskMemFree(base);
    }
    if (dir.empty())
    {
        return L"";
    }
    dir += L"\\FileExplorer";
    ::CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\iconclass.txt";
}

unsigned long long IconCache::HashPixels(const std::vector<BYTE>& pixels)
{
    // FNV-1a 64：够快、够散，只用来比"两张图是不是同一张"，不参与路劲计算
    unsigned long long hash = 14695981039346656037ULL;
    for (BYTE value : pixels)
    {
        hash ^= static_cast<unsigned long long>(value);
        hash *= 1099511628211ULL;
    }
    return hash;
}

void IconCache::LoadClassesIfNeeded()
{
    // 调用方必须已持 m_extClassMutex
    if (m_extClassesLoaded)
    {
        return;
    }
    m_extClassesLoaded = true;   // 读失败也只读一次，避免每次进来都碰磁盘

    const std::wstring file = ClassFilePath();
    if (file.empty())
    {
        return;
    }

    HANDLE handle = ::CreateFileW(file.c_str(), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return;   // 首次运行还没有这个文件，正常
    }

    LARGE_INTEGER size = {};
    std::string bytes;
    if (::GetFileSizeEx(handle, &size) && size.QuadPart > 0 && size.QuadPart < (1LL << 20))
    {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        if (!::ReadFile(handle, &bytes[0], static_cast<DWORD>(bytes.size()), &read, nullptr))
        {
            bytes.clear();
        }
        else
        {
            bytes.resize(read);
        }
    }
    ::CloseHandle(handle);

    if (bytes.empty())
    {
        return;
    }

    // UTF-8（记事本手改后也是这个编码）；带不带 BOM 都认
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF)
    {
        bytes.erase(0, 3);
    }
    int wideLength = ::MultiByteToWideChar(CP_UTF8, 0, bytes.c_str(),
                                           static_cast<int>(bytes.size()), nullptr, 0);
    if (wideLength <= 0)
    {
        return;
    }
    std::wstring text(static_cast<size_t>(wideLength), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, bytes.c_str(), static_cast<int>(bytes.size()),
                          &text[0], wideLength);

    size_t start = 0;
    while (start < text.size())
    {
        size_t end = text.find(L'\n', start);
        if (end == std::wstring::npos)
        {
            end = text.size();
        }
        std::wstring line = text.substr(start, end - start);
        start = end + 1;
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ' || line.back() == L'\t'))
        {
            line.pop_back();
        }
        if (line.empty() || line[0] == L'#')
        {
            continue;
        }

        // 扩展名|组|关联程序|样本数|不同数|时间
        std::vector<std::wstring> fields;
        size_t pos = 0;
        while (true)
        {
            size_t bar = line.find(L'|', pos);
            fields.push_back(line.substr(pos, (bar == std::wstring::npos) ? std::wstring::npos
                                                                          : bar - pos));
            if (bar == std::wstring::npos)
            {
                break;
            }
            pos = bar + 1;
        }
        if (fields.size() < 2)
        {
            continue;
        }

        std::wstring extension = fields[0];
        for (auto& ch : extension)
        {
            ch = static_cast<wchar_t>(::towlower(ch));
        }
        if (extension.empty() || extension[0] != L'.')
        {
            continue;
        }

        ExtClassEntry entry;
        if (fields[1] == L"A" || fields[1] == L"a")
        {
            entry.cls = ExtIconClass::PerFile;
        }
        else if (fields[1] == L"B" || fields[1] == L"b")
        {
            entry.cls = ExtIconClass::Shared;
        }
        else
        {
            continue;   // 组写错（比如手改漏了）就当没判定，交回自动
        }
        entry.progId = (fields.size() > 2) ? fields[2] : L"-";
        // 已经有人拍过板，样本数记满，不再自动翻案
        entry.samples  = 3;
        entry.distinct = (entry.cls == ExtIconClass::PerFile) ? 2 : 1;

        m_extClasses[extension] = entry;
    }
}

void IconCache::SaveClasses()
{
    // 调用方必须已持 m_extClassMutex
    const std::wstring file = ClassFilePath();
    if (file.empty())
    {
        return;
    }

    std::wstring text =
        L"# Yexplorer 扩展名分组判定（可以直接手改）\r\n"
        L"# 格式：扩展名|组|关联程序|样本数|不同数|更新时间\r\n"
        L"# 组：A=逐文件取图（能出内容图，或图标随文件内容变），B=按扩展名共享一张\r\n"
        L"# 改完保存，重启程序或按 F5 刷新即可生效；关联程序写 - 表示不管换什么程序都按这里判\r\n";

    SYSTEMTIME now = {};
    ::GetLocalTime(&now);
    wchar_t timeText[32] = {};
    ::swprintf_s(timeText, L"%04d-%02d-%02d %02d:%02d", now.wYear, now.wMonth, now.wDay,
                 now.wHour, now.wMinute);

    for (const auto& item : m_extClasses)
    {
        if (item.second.cls == ExtIconClass::Unknown)
        {
            continue;   // 还没定论的不写，留待下次继续自动判
        }
        text += item.first;
        text += (item.second.cls == ExtIconClass::PerFile) ? L"|A|" : L"|B|";
        text += item.second.progId.empty() ? L"-" : item.second.progId;
        text += L"|" + std::to_wstring(item.second.samples);
        text += L"|" + std::to_wstring(item.second.distinct);
        text += L"|";
        text += timeText;
        text += L"\r\n";
    }

    const int byteLength = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                                                 static_cast<int>(text.size()),
                                                 nullptr, 0, nullptr, nullptr);
    if (byteLength <= 0)
    {
        return;
    }
    std::string bytes(static_cast<size_t>(byteLength), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                          &bytes[0], byteLength, nullptr, nullptr);

    HANDLE handle = ::CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return;
    }
    DWORD written = 0;
    ::WriteFile(handle, bytes.c_str(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    ::CloseHandle(handle);
}

void IconCache::RecordIconSample(const std::wstring& extension, unsigned long long pixelHash)
{
    if (extension.empty())
    {
        return;
    }

    ExtIconClass before = ExtIconClass::Unknown;
    ExtIconClass after  = ExtIconClass::Unknown;
    int samples  = 0;
    int distinct = 0;
    {
        std::lock_guard<std::mutex> lock(m_extClassMutex);
        LoadClassesIfNeeded();

        // 图片永远逐文件，不用攒样本
        if (IsThumbnailableExtension(extension))
        {
            return;
        }
        ExtClassEntry& entry = m_extClasses[extension];
        if (entry.cls == ExtIconClass::PerFile)
        {
            return;   // 已经是逐文件，再攒样本没意义
        }

        before = entry.cls;
        if (entry.samples == 0)
        {
            entry.firstHash = pixelHash;
            entry.distinct  = 1;
        }
        else if (pixelHash != entry.firstHash)
        {
            entry.distinct++;   // 出现不一样的图 → 说明图标跟文件内容有关
        }
        entry.samples++;

        if (entry.distinct >= 2)
        {
            entry.cls = ExtIconClass::PerFile;
        }
        else if (entry.samples >= 3 && entry.cls == ExtIconClass::Unknown)
        {
            entry.cls = ExtIconClass::Shared;
        }
        after    = entry.cls;
        samples  = entry.samples;
        distinct = entry.distinct;

        if (after != before)
        {
            SaveClasses();
        }
    }

    if (after != before)
    {
        Logger::Info(L"[扩展名判定] " + extension + L" 图标样本=" + std::to_wstring(samples) +
                     L" 不同=" + std::to_wstring(distinct) +
                     (after == ExtIconClass::PerFile ? L" → A组（逐文件）" : L" → B组（统一图标）"));
    }
}

void IconCache::RecordIconFailure(const std::wstring& extension)
{
    if (extension.empty())
    {
        return;
    }

    bool flipped = false;
    int fails = 0;
    {
        std::lock_guard<std::mutex> lock(m_extClassMutex);
        LoadClassesIfNeeded();
        if (IsThumbnailableExtension(extension))
        {
            return;
        }
        ExtClassEntry& entry = m_extClasses[extension];
        if (entry.cls != ExtIconClass::Unknown)
        {
            return;   // 已经有结论，失败不再影响判定
        }
        entry.fails++;
        fails = entry.fails;
        // 一个样本都没成功、又连失败 3 次：这后缀就是取不到逐文件的图，收手走共享，
        // 免得整个目录毎个文件都白跑一次。
        if (entry.samples == 0 && entry.fails >= 3)
        {
            entry.cls = ExtIconClass::Shared;
            flipped   = true;
            SaveClasses();
        }
    }

    if (flipped)
    {
        Logger::Info(L"[扩展名判定] " + extension + L" 图标样本=0 失败=" + std::to_wstring(fails) +
                     L" → B组（统一图标）");
    }
}

void IconCache::RecordThumbnailSuccess(const std::wstring& extension)
{
    if (extension.empty())
    {
        return;
    }

    bool changed = false;
    int samples = 0, distinct = 0;
    {
        std::lock_guard<std::mutex> lock(m_extClassMutex);
        LoadClassesIfNeeded();
        if (IsThumbnailableExtension(extension))
        {
            return;
        }
        ExtClassEntry& entry = m_extClasses[extension];
        changed = (entry.cls != ExtIconClass::PerFile);
        entry.cls         = ExtIconClass::PerFile;   // 真出过内容图，最硬证据
        entry.thumbnailOk = true;
        entry.samples     = entry.samples > 3 ? entry.samples : 3;
        entry.distinct    = entry.distinct > 2 ? entry.distinct : 2;
        samples  = entry.samples;
        distinct = entry.distinct;
        // 出过图就把失败账清零：以后个别文件失败不该把它整批掐掉
        m_thumbFailCount.erase(extension);
        if (changed)
        {
            SaveClasses();
        }
    }

    if (changed)
    {
        Logger::Info(L"[扩展名判定] " + extension + L" 缩略图成功=1 图标样本=" +
                     std::to_wstring(samples) + L" 不同=" + std::to_wstring(distinct) +
                     L" → A组（逐文件）");
    }
}

void IconCache::RecordThumbnailFailure(const std::wstring& extension)
{
    if (extension.empty())
    {
        return;
    }

    bool stopNow = false;
    int fails = 0;
    {
        std::lock_guard<std::mutex> lock(m_extClassMutex);
        LoadClassesIfNeeded();
        if (IsThumbnailableExtension(extension))
        {
            return;   // 图片本来就能出缩略图，个别失败不算数
        }
        ExtClassEntry& entry = m_extClasses[extension];
        if (entry.cls == ExtIconClass::PerFile)
        {
            return;   // 已经证明能出图，个别文件失败不影响继续取
        }
        fails = ++m_thumbFailCount[extension];
        stopNow = (fails == 3);
    }

    if (stopNow)
    {
        // 只在第 3 次那一下打一条，后面不再刷屏
        Logger::Info(L"[扩展名判定] " + extension + L" 缩略图连续失败 " +
                     std::to_wstring(fails) + L" 次 → 本次运行改为统一图标（重启后重试）");
    }
}

bool IconCache::ThumbnailGivenUp(const std::wstring& extension)
{
    if (extension.empty())
    {
        return false;
    }
    // 只读 m_thumbFailCount，不碰判定表，不用去读盘
    std::lock_guard<std::mutex> lock(m_extClassMutex);
    auto it = m_thumbFailCount.find(extension);
    return it != m_thumbFailCount.end() && it->second >= 3;
}

IconCache::ExtIconClass IconCache::ClassOf(const std::wstring& name)
{
    const std::wstring extension = ExtractExtension(name);
    if (extension.empty())
    {
        return ExtIconClass::Shared;
    }
    if (IsThumbnailableExtension(extension))
    {
        return ExtIconClass::PerFile;
    }

    // ProgId 要在锁外取：AssociationProgId 自己有一张内存表，只在界面线程用
    const std::wstring progId = AssociationProgId(name);

    std::lock_guard<std::mutex> lock(m_extClassMutex);
    LoadClassesIfNeeded();

    ExtClassEntry& entry = m_extClasses[extension];
    // 关联程序写 - 表示"不管换什么程序都按这里的判定"；否则换了程序就重新攒证据
    if (entry.progId.empty())
    {
        entry.progId = progId;
    }
    else if (entry.progId != L"-" && entry.progId != progId)
    {
        entry = ExtClassEntry{};
        entry.progId = progId;
    }
    return entry.cls;
}

bool IconCache::WantsPerFileImage(const std::wstring& name)
{
    const std::wstring extension = ExtractExtension(name);
    if (extension.empty())
    {
        return false;
    }
    if (IsThumbnailableExtension(extension))
    {
        return true;   // 图片永远逐文件
    }

    const std::wstring progId = AssociationProgId(name);

    std::lock_guard<std::mutex> lock(m_extClassMutex);
    LoadClassesIfNeeded();

    ExtClassEntry& entry = m_extClasses[extension];
    if (entry.progId.empty())
    {
        entry.progId = progId;
    }
    else if (entry.progId != L"-" && entry.progId != progId)
    {
        entry = ExtClassEntry{};
        entry.progId = progId;
    }

    if (entry.cls == ExtIconClass::PerFile)
    {
        return true;
    }
    if (entry.cls == ExtIconClass::Shared)
    {
        return false;
    }
    // 还没定论（既没成功出过缩略图，也没有别的证据）：
    //   本次运行里这个后缀的缩略图已经连失败 3 次 → 别再白跑，按共享图标处理。
    //   只看"本次运行的失败次数"，不落盘，重启后重新给机会。
    auto fails = m_thumbFailCount.find(extension);
    if (fails != m_thumbFailCount.end() && fails->second >= 3)
    {
        return false;
    }
    return true;
}

// 各档位图标边长（像素）。新增档位时在这里补一行即可。
int IconCache::SideOf(IconSize size)
{
    switch (size)
    {
    case IconSize::Medium:  return 32;
    case IconSize::Large:   return 48;
    case IconSize::Extra96:  return 96;
    case IconSize::Extra128: return 128;
    case IconSize::Extra256: return 256;
    case IconSize::Small:
    default:                 return 16;
    }
}

int IconCache::GetIconIndex(const std::wstring& name, bool isFolder, IconSize size)
{
    if (!m_initialized)
    {
        return 0;
    }

    // Small 用 16px 那套；Medium(32) 和 Large(48) 共用大图标那套查询与索引
    const bool large = (size != IconSize::Small);

    // 文件夹：统一图标，零查询
    if (isFolder)
    {
        return large ? m_largeFolderIconIndex : m_folderIconIndex;
    }

    // 文件：按扩展名查缓存（大小图标各一套缓存，不能混用）。
    // 缓存键带上当前关联 ProgId：换默认打开方式后标识变化，旧条目不命中、重新问系统；
    // 内嵌图标类 / 读不到关联时标识记 -。
    std::wstring extension = ExtractExtension(name);
    auto&        cache     = large ? m_largeExtensionIconCache : m_extensionIconCache;
    const std::wstring assocProgId = AssociationProgId(name);
    const std::wstring cacheKey = extension + L"|" +
                                  (assocProgId.empty() ? L"-" : Lowercase(assocProgId));

    auto iterator = cache.find(cacheKey);
    if (iterator != cache.end())
    {
        return iterator->second;
    }

    int iconIndex = QueryIconIndexByExtension(extension, large);
    cache[cacheKey] = iconIndex;
    return iconIndex;
}

int IconCache::GetIconIndexByPath(const std::wstring& path, IconSize size)
{
    if (!m_initialized || path.empty())
    {
        return 0;
    }

    // Small 用 16px 那套；Medium(32) 和 Large(48) 共用大图标那套查询与索引
    const bool large = (size != IconSize::Small);

    SHFILEINFOW fileInfo = {};
    DWORD_PTR result = ::SHGetFileInfoW(
        path.c_str(),
        FILE_ATTRIBUTE_DIRECTORY,
        &fileInfo,
        sizeof(fileInfo),
        SHGFI_SYSICONINDEX | (large ? SHGFI_LARGEICON : SHGFI_SMALLICON));

    if (result == 0)
    {
        return large ? m_largeFolderIconIndex : m_folderIconIndex;
    }
    return fileInfo.iIcon;
}

// ============================================================================
// 按完整路径取图标（exe / lnk 这类"图标长在文件自己身上"的条目用）
//
// 和上面按扩展名取图标的区别只有两点：
//   1. 传给系统的不是假名字，而是真实路径；
//   2. 不带 SHGFI_USEFILEATTRIBUTES，系统会真的去读这个文件（读它内嵌的图标）。
// 结果按路径缓存，同一个文件只问一次。
// ============================================================================

int IconCache::GetIconIndexByFullPath(const std::wstring& path, IconSize size,
                                      unsigned long long fileSize, FILETIME modified)
{
    if (!m_initialized || path.empty())
    {
        return 0;
    }

    // 「C:」这种光秃秃的盘符要补成「C:\」：不补的话系统会把它当成"当前目录"，
    // 取回来的不是驱动器图标
    std::wstring normalized = path;
    if (normalized.size() == 2 && normalized[1] == L':')
    {
        normalized += L'\\';
    }

    // Small 走 16px；Medium(32) / Large(48) / 2.4 新增的大档位走大图标那套查询。
    // 磁盘缓存只服务 Small / Large：Medium 只有「打开方式」窗口用，量很小，
    // 而且它的 32px 索引和 48px 索引不一定同一套，单独缓存更稳。
    const bool  medium   = (size == IconSize::Medium);
    const bool  large    = (size == IconSize::Large || size == IconSize::Extra96 ||
                            size == IconSize::Extra128 || size == IconSize::Extra256);
    const DWORD sizeFlag = (medium || large) ? SHGFI_LARGEICON : SHGFI_SMALLICON;

    const bool isShellNamespace = (normalized.compare(0, 2, L"::") == 0) ||
                                  (normalized.compare(0, 6, L"shell:") == 0);

    // 只有"真实文件 + 带大小和修改时间"才走磁盘缓存。
    // 这两个值列表枚举时已经有了，直接传进来，省掉一次属性查询；
    // 文件被替换（大小或时间变了）时 key 跟着变，图标自动更新。
    const bool hasIdentity = (modified.dwLowDateTime != 0 || modified.dwHighDateTime != 0);
    const bool useDisk = (m_diskCache != nullptr) && hasIdentity && !medium && !isShellNamespace;

    if (useDisk)
    {
        const std::wstring assocProgId = AssociationProgId(normalized);
        const std::wstring key = BuildDiskKey(normalized, size, fileSize, modified, assocProgId);

        auto memory = m_diskIndexCache.find(key);
        if (memory != m_diskIndexCache.end())
        {
            return memory->second;      // 本次运行已经取过，连磁盘都不用读
        }

        if (m_diskNegativeKeys.find(key) != m_diskNegativeKeys.end())
        {
            return 0;                   // 确认取不到（例如 exe 里压根没有图标资源）
        }

        const int diskIndex = LoadIconFromDisk(key, size);
        if (diskIndex >= 0)
        {
            m_diskIndexCache[key] = diskIndex;
            return diskIndex;
        }
        if (diskIndex == -2)
        {
            m_diskNegativeKeys.insert(key);
            return 0;
        }

        // 磁盘没有 → 真正去问系统（这一步会读文件，是最贵的）
        const auto      extractStart = std::chrono::steady_clock::now();
        SHFILEINFOW     fileInfo = {};
        DWORD_PTR result = ::SHGetFileInfoW(normalized.c_str(),
                                            0,
                                            &fileInfo,
                                            sizeof(fileInfo),
                                            SHGFI_SYSICONINDEX | SHGFI_ICON | sizeFlag);
        const long long extractMs = static_cast<long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - extractStart).count());

        ++m_extractCount;
        m_extractTotalMs += extractMs;

        int iconIndex = 0;
        if (result != 0 && fileInfo.hIcon != nullptr)
        {
            iconIndex = fileInfo.iIcon;

            // 顺手把图标转成像素存盘：下次（包括重启程序以后）不再读这个文件
            SaveIconToDisk(key, fileInfo.hIcon);
            ::DestroyIcon(fileInfo.hIcon);
        }
        else
        {
            // 确定取不到：记负缓存，避免每次打开目录都重试
            IconDiskCache::Entry negativeEntry;
            negativeEntry.negative = true;
            m_diskCache->Save(IconDiskCache::Kind::Icon, key, negativeEntry);
            m_diskNegativeKeys.insert(key);
        }

        m_diskIndexCache[key] = iconIndex;
        return iconIndex;
    }

    // ---- 旧逻辑（中图标 / 没有大小时间 / Shell 命名空间虚拟项）----
    auto& cache = medium ? m_mediumPathIconCache
                         : (large ? m_largePathIconCache : m_pathIconCache);

    // 虚拟项按解析名缓存；真实路径项的键带上关联标识，换默认程序后旧条目不命中、重新取图。
    const std::wstring assoc    = isShellNamespace ? L"" : AssociationProgId(normalized);
    const std::wstring cacheKey = isShellNamespace
                                      ? normalized
                                      : normalized + L"|a=" +
                                        (assoc.empty() ? L"-" : Lowercase(assoc));

    auto cached = cache.find(cacheKey);
    if (cached != cache.end())
    {
        return cached->second;
    }

    int iconIndex = 0;

    // Shell 命名空间里的虚拟项（「::{GUID}…」「shell:…」这种解析名）
    // 千万不能直接把字符串丢给 SHGetFileInfo：实测它一律返回 0，
    // 结果就是主文件夹 / 控制面板 / 网络 / 回收站全都显示成普通黄色文件夹。
    // 正确做法是先 SHParseDisplayName 换成 PIDL，再用 SHGFI_PIDL 问图标。
    if (isShellNamespace)
    {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(::SHParseDisplayName(normalized.c_str(), nullptr, &pidl, 0, nullptr)) &&
            pidl != nullptr)
        {
            SHFILEINFOW fileInfo = {};
            DWORD_PTR result = ::SHGetFileInfoW(
                reinterpret_cast<LPCWSTR>(pidl),
                0,
                &fileInfo,
                sizeof(fileInfo),
                SHGFI_PIDL | SHGFI_SYSICONINDEX | sizeFlag);

            if (result != 0)
            {
                iconIndex = fileInfo.iIcon;
            }
            ::CoTaskMemFree(pidl);
        }
    }
    else
    {
        SHFILEINFOW fileInfo = {};
        DWORD_PTR result = ::SHGetFileInfoW(
            normalized.c_str(),
            0,                                   // 0：让系统自己去取真实属性
            &fileInfo,
            sizeof(fileInfo),
            SHGFI_SYSICONINDEX | sizeFlag);

        // 取不到就给 0（列表会显示系统默认文件图标），不要太在意
        if (result != 0)
        {
            iconIndex = fileInfo.iIcon;
        }
    }

    cache[cacheKey] = iconIndex;
    return iconIndex;
}

// ============================================================================
// 磁盘缓存：key 组装、读入、落盘
// ============================================================================

std::wstring IconCache::Lowercase(std::wstring text)
{
    for (auto& character : text)
    {
        character = static_cast<wchar_t>(::towlower(character));
    }
    return text;
}

std::wstring IconCache::BuildDiskKey(const std::wstring& path, IconSize size,
                                     unsigned long long fileSize, const FILETIME& modified,
                                     const std::wstring& assocProgId) const
{
    const unsigned long long stamp =
        (static_cast<unsigned long long>(modified.dwHighDateTime) << 32) |
        static_cast<unsigned long long>(modified.dwLowDateTime);

    const int side = SideOf(size);

    wchar_t stampText[17] = {};
    ::swprintf_s(stampText, L"%016llx", stamp);

    std::wstring key = L"file|";
    key += Lowercase(path);
    key += L"|" + std::to_wstring(fileSize);
    key += L"|" + std::wstring(stampText);
    key += L"|" + std::to_wstring(side) + L"x" + std::to_wstring(side);
    key += L"|v2";
    // 关联程序标识：换默认打开方式后 ProgId 变化，旧 key 不命中、图标重新提取；
    // 内嵌图标类 / 读不到关联时为空，记 a=-。ProgId 统一小写，避免大小写差异出两套缓存。
    key += L"|a=";
    key += assocProgId.empty() ? L"-" : Lowercase(assocProgId);
    return key;
}

// 大档按扩展名共享的图标 key：只带扩展名、边长、版本和关联标识，不带路径/大小/时间。
// 同后缀共用一条缓存；标识段既用于内存钥匙分组，也是磁盘路径 后缀\标识\档位 目录的一环，
// 不同关联程序各存各的目录、互不覆盖，切回旧程序时旧目录可直接复用。
std::wstring IconCache::BuildExtKey(const std::wstring& extension, IconSize size,
                                      const std::wstring& assocProgId) const
{
    const int side = SideOf(size);

    std::wstring key = L"ext|";
    key += Lowercase(extension);
    key += L"|" + std::to_wstring(side) + L"x" + std::to_wstring(side);
    // v4：共享键不再落"失败"记录（v3 那批把坏文件/大文件的失败固化成了整个后缀的白纸），
    // 版本号一升，旧目录自然不再命中。
    // v5：共享图标改成"按后缀取文件类型图标"（不再拿代表文件去问工厂，避免把某个文件的
    // 缩略图当成整批的图标），旧 v4 条目的内容口径不同，一并作废重取。
    key += L"|v5";
    key += L"|a=";
    key += assocProgId.empty() ? L"-" : Lowercase(assocProgId);
    return key;
}

// 虚拟命名空间项的图标 key：这类项没有大小/修改时间，不能套用 file| 的失效口径。
// 标识优先用解析名；解析名取不到（个别深嵌套对象）就对 PIDL 字节做 FNV-1a 64 哈希。
std::wstring IconCache::BuildNsKey(const std::wstring& parsingName,
                                   const std::vector<unsigned char>& pidl, IconSize size) const
{
    const int side = SideOf(size);

    // PIDL 末段哈希兜底：同一父容器下若有同名子项，绝对解析路径会相同，
    // 光靠解析名分不出来；用 PIDL 字节做 FNV-1a 64 哈希追加在后面区分。
    unsigned long long hash = 14695981039346656037ULL;   // FNV-1a 64 初始值
    for (unsigned char b : pidl)
    {
        hash ^= b;
        hash *= 1099511628211ULL;
    }
    wchar_t hex[32] = {};
    ::swprintf_s(hex, L"%016llx", hash);

    std::wstring ident;
    if (!parsingName.empty())
    {
        ident = L"p|" + Lowercase(parsingName) + L"#" + hex;
    }
    else
    {
        ident = L"i|" + std::wstring(hex);
    }

    std::wstring key = L"ns|";
    key += ident;
    key += L"|" + std::to_wstring(side) + L"x" + std::to_wstring(side);
    key += L"|v1";
    return key;
}

// 缩略图缓存 key：和图标 key 同口径，只换前缀和种类；文件被替换（大小/时间变）自动失效。
std::wstring IconCache::BuildThumbKey(const std::wstring& path, IconSize size,
                                     unsigned long long fileSize, const FILETIME& modified) const
{
    const unsigned long long stamp =
        (static_cast<unsigned long long>(modified.dwHighDateTime) << 32) |
        static_cast<unsigned long long>(modified.dwLowDateTime);

    const int side = SideOf(size);

    wchar_t stampText[17] = {};
    ::swprintf_s(stampText, L"%016llx", stamp);

    std::wstring key = L"thumb|";
    key += Lowercase(path);
    key += L"|" + std::to_wstring(fileSize);
    key += L"|" + std::wstring(stampText);
    key += L"|" + std::to_wstring(side) + L"x" + std::to_wstring(side);
    key += L"|v1";
    return key;
}

HIMAGELIST IconCache::TargetImageList(IconSize size) const
{
    switch (size)
    {
    case IconSize::Extra96:   return m_hList96;
    case IconSize::Extra128:  return m_hList128;
    case IconSize::Extra256:  return m_hJumboList != nullptr ? m_hJumboList : m_hLargeImageList;
    case IconSize::Medium:    return m_hMediumImageList;
    case IconSize::Large:     return m_hLargeImageList;
    case IconSize::Small:
    default:                  return m_hImageList;
    }
}

void IconCache::AddFallbackIcons(HIMAGELIST list, IconSize size)
{
    if (list == nullptr || m_largeSystemImageList == nullptr)
    {
        // 系统大列表拿不到：兜底槽留 -1，后续由 FallbackExtraIndex 回退透明占位
        return;
    }

    // 系统列表 0 号槽 = 默认（白纸/信封）文件图标；文件夹用查询到的统一文件夹索引。
    // 取到的是 48px 图标，追加进 96/128/256 列表时由图像列表按列表边长缩放，和后台通道同一口径。
    HICON fileIcon   = nullptr;
    HICON folderIcon = nullptr;
    m_largeSystemImageList->GetIcon(0, ILD_TRANSPARENT, &fileIcon);
    m_largeSystemImageList->GetIcon(m_largeFolderIconIndex, ILD_TRANSPARENT, &folderIcon);

    int fileSlot = -1, folderSlot = -1;
    if (fileIcon != nullptr)
    {
        fileSlot = ::ImageList_ReplaceIcon(list, -1, fileIcon);
        ::DestroyIcon(fileIcon);
    }
    if (folderIcon != nullptr)
    {
        folderSlot = ::ImageList_ReplaceIcon(list, -1, folderIcon);
        ::DestroyIcon(folderIcon);
    }

    switch (size)
    {
    case IconSize::Extra96:   m_defaultFile96   = fileSlot;  m_defaultFolder96   = folderSlot;  break;
    case IconSize::Extra128:  m_defaultFile128  = fileSlot;  m_defaultFolder128  = folderSlot;  break;
    case IconSize::Extra256:  m_defaultFile256  = fileSlot;  m_defaultFolder256  = folderSlot;  break;
    default: break;
    }
}

int IconCache::FallbackExtraIndex(bool isFolder, IconSize size) const
{
    int fileSlot = -1, folderSlot = -1;
    switch (size)
    {
    case IconSize::Extra96:   fileSlot = m_defaultFile96;   folderSlot = m_defaultFolder96;   break;
    case IconSize::Extra128:  fileSlot = m_defaultFile128;  folderSlot = m_defaultFolder128;  break;
    case IconSize::Extra256:  fileSlot = m_defaultFile256;  folderSlot = m_defaultFolder256;  break;
    default: break;
    }

    int slot = isFolder ? folderSlot : fileSlot;
    if (slot < 0)
    {
        // 预填失败：退回透明占位。这里绝不返回系统列表槽位号——两套编号互不相通，混进自建列表会串图。
        slot = PlaceholderIndex(size);
    }
    return slot;
}

std::wstring IconCache::AssociationProgId(const std::wstring& name)
{
    // 内嵌图标类：图标来自文件自身 / 快捷方式目标，不随默认打开方式变化，不带关联标识
    if (IsEmbeddedIconExtension(name))
    {
        return L"";
    }

    const std::wstring extension = ExtractExtension(name);
    if (extension.empty())
    {
        return L"";
    }

    // 本次运行内按扩展名记一份；空串也占位，避免同一个扩展名反复问系统
    auto cached = m_assocProgIdCache.find(extension);
    if (cached != m_assocProgIdCache.end())
    {
        return cached->second;
    }

    std::wstring progId;

    // 走系统关联接口沿完整关联链解析当前生效处理器的 ProgId（程序登记名）。
    // 不再自己翻 UserChoice / HKCR 默认值：UserChoice 缺失时，兜底注册表默认值
    // 可能落到早期安装残留的坏 ProgId，那串不随当前默认程序变化，会导致旧缓存
    // 换程序后仍命中。系统接口沿 UserChoice → HKCR → OpenWithProgids 兜底链走，
    // 能解析到当前真正生效的处理器。
    DWORD cch = 0;
    HRESULT hr = ::AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_PROGID,
                                      extension.c_str(), nullptr, nullptr, &cch);
    if (SUCCEEDED(hr) && cch > 0)
    {
        progId.resize(cch - 1);   // cch 含结尾空字符，预留一个位置
        hr = ::AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_PROGID,
                                  extension.c_str(), nullptr, &progId[0], &cch);
        if (FAILED(hr))
        {
            progId.clear();
        }
    }

    m_assocProgIdCache[extension] = progId;
    return progId;
}

void IconCache::ClearAssociationCache()
{
    m_assocProgIdCache.clear();
}

int IconCache::LoadIconFromDisk(const std::wstring& key, IconSize size)
{
    if (m_diskCache == nullptr)
    {
        return -1;
    }

    IconDiskCache::Entry entry;
    if (!m_diskCache->Load(IconDiskCache::Kind::Icon, key, entry))
    {
        return -1;
    }

    if (entry.negative)
    {
        return -2;
    }

    HICON icon = CreateIconFromBits(entry.width, entry.height, entry.pixels);
    if (icon == nullptr)
    {
        return -1;
    }

    HIMAGELIST target = TargetImageList(size);
    if (target == nullptr)
    {
        ::DestroyIcon(icon);
        return -1;
    }

    // 追加进图像列表拿索引（-1 表示"不替换，直接加一个"）
    const int index = ::ImageList_ReplaceIcon(target, -1, icon);
    ::DestroyIcon(icon);

    return (index >= 0) ? index : -1;
}

int IconCache::LoadThumbFromDisk(const std::wstring& key, IconSize size)
{
    if (m_thumbDiskCache == nullptr)
    {
        return -1;
    }

    IconDiskCache::Entry entry;
    if (!m_thumbDiskCache->Load(IconDiskCache::Kind::Thumbnail, key, entry))
    {
        return -1;
    }

    if (entry.negative)
    {
        return -2;
    }

    HICON icon = CreateIconFromBits(entry.width, entry.height, entry.pixels);
    if (icon == nullptr)
    {
        return -1;
    }

    HIMAGELIST target = TargetImageList(size);
    if (target == nullptr)
    {
        ::DestroyIcon(icon);
        return -1;
    }

    const int index = ::ImageList_ReplaceIcon(target, -1, icon);
    ::DestroyIcon(icon);

    return (index >= 0) ? index : -1;
}

void IconCache::SaveIconToDisk(const std::wstring& key, HICON icon)
{
    if (m_diskCache == nullptr || icon == nullptr)
    {
        return;
    }

    std::vector<BYTE> pixels;
    int width  = 0;
    int height = 0;
    if (!ExtractIconBits(icon, pixels, width, height))
    {
        return;
    }

    IconDiskCache::Entry entry;
    entry.width  = width;
    entry.height = height;
    entry.pixels = std::move(pixels);

    m_diskCache->Save(IconDiskCache::Kind::Icon, key, entry);
}

// ============================================================================
// 后台取图标
//
// 界面线程只查内存/磁盘；查不到就把任务丢给后台线程，先返回 -1。
// 后台取好 → 存盘 → 放进"待处理"队列 → 给界面窗口发一条消息。
// 界面线程收到消息后把像素塞进图像列表，再重画。
// ============================================================================

int IconCache::GetIconIndexAsync(const std::wstring& path, unsigned long long fileSize,
                                 FILETIME modified, IconSize size)
{
    if (!m_initialized || path.empty() || size == IconSize::Medium)
    {
        return -1;
    }

    // 不是真实文件系统路径（控制面板那类虚拟项）：不走这条路，交回按 PIDL 取。
    // 注意：文件夹/盘符常常拿不到修改时间，这里不要求 modified 非零；
    // 无时间时缓存 key 的时间戳记 0，代价是文件替换后不会自动失效（文件夹图标可接受）。
    if (path.compare(0, 2, L"::") == 0 || path.compare(0, 6, L"shell:") == 0)
    {
        return -1;
    }

    std::wstring normalized = path;
    if (normalized.size() == 2 && normalized[1] == L':')
    {
        normalized += L'\\';
    }

    const std::wstring assocProgId = AssociationProgId(normalized);
    const std::wstring key = BuildDiskKey(normalized, size, fileSize, modified, assocProgId);

    // 1. 本次运行取过
    auto memory = m_diskIndexCache.find(key);
    if (memory != m_diskIndexCache.end())
    {
        return memory->second;
    }

    // 2. 确认取不到（负缓存）→ 返回 0，让调用方退回按扩展名的通用图标
    if (m_diskNegativeKeys.find(key) != m_diskNegativeKeys.end())
    {
        return 0;
    }

    // 3. 磁盘缓存：读一个几 KB 的小文件，几十微秒，可以直接在界面线程做
    //
    // 关联程序解析不出来（键里 a=-）时不落盘：这种键不会随"换默认程序"失效，
    // 存下去就会"换了程序图标还是旧的"。内嵌图标类（exe/lnk）的图来自文件本身，
    // 与关联程序无关，照旧落盘。
    const bool stableKey = IsEmbeddedIconExtension(normalized) || !assocProgId.empty();
    if (stableKey)
    {
        const int diskIndex = LoadIconFromDisk(key, size);
        if (diskIndex >= 0)
        {
            m_diskIndexCache[key] = diskIndex;
            return diskIndex;
        }
        if (diskIndex == -2)
        {
            m_diskNegativeKeys.insert(key);
            return 0;
        }
    }

    // 4. 都没有 → 交给后台（同一个 key 不重复排队；队列上限 512，超了也不影响正确性）
    EnsureWorkerStarted();
    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        if (m_pendingKeys.find(key) == m_pendingKeys.end() && m_taskQueue.size() < 512)
        {
            m_pendingKeys.insert(key);

            IconTask task;
            task.key  = key;
            task.path = normalized;
            task.size = size;
            task.noDisk = !stableKey;
            m_taskQueue.push_back(std::move(task));
        }
    }
    m_workerSignal.notify_one();
    return -1;
}

int IconCache::GetExtraExtensionIconAsync(const std::wstring& name,
                                           const std::wstring& representativePath,
                                           IconSize size)
{
    if (!m_initialized)
    {
        return 0;
    }

    // 只服务 96/128/256 大档；其余档位调用方应走小档扩展名通道（GetIconIndex）。
    if (size != IconSize::Extra96 && size != IconSize::Extra128 && size != IconSize::Extra256)
    {
        return 0;
    }

    const std::wstring extension = ExtractExtension(name);
    if (extension.empty() || representativePath.empty())
    {
        return 0;
    }

    const std::wstring assocProgId = AssociationProgId(name);
    const std::wstring key = BuildExtKey(extension, size, assocProgId);

    // 1. 本次运行按扩展名取过（自建大列表槽位索引）
    auto memory = m_extraExtIndexCache.find(key);
    if (memory != m_extraExtIndexCache.end())
    {
        return memory->second;
    }

    // 2. 确认取不到：回退默认图标，避免同一个扩展名反复重试
    if (m_diskNegativeKeys.find(key) != m_diskNegativeKeys.end())
    {
        return 0;
    }

    // 3. 磁盘缓存：按扩展名落盘的那一份，读一个几 KB 小文件，界面线程直接做
    //
    // 关联程序解析不出来（键里 a=-）时不落盘：这种键不会随"换默认程序"失效，
    // 存下去就会出现"换了程序图标还是旧的"，只能本次运行内临时用。
    const bool stableKey = !assocProgId.empty();
    if (stableKey)
    {
        const int diskIndex = LoadIconFromDisk(key, size);
        if (diskIndex >= 0)
        {
            m_extraExtIndexCache[key] = diskIndex;
            return diskIndex;
        }
        if (diskIndex == -2)
        {
            m_diskNegativeKeys.insert(key);
            return 0;
        }
    }

    // 4. 都没有 → 入队后台。代表路径只用于取扩展名和"这个后缀能不能出图"，不进 key；
    //    typeIcon=true 表示后台按"文件类型图标"取（cdr 绿色图标那一张），
    //    不再拿代表文件本身去问工厂——否则 Corel 这类不认 ICONONLY 的处理器
    //    会把某个文件的缩略图当成整批 cdr 的图标顶上来。
    EnsureWorkerStarted();
    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        if (m_pendingKeys.find(key) == m_pendingKeys.end() && m_taskQueue.size() < 512)
        {
            m_pendingKeys.insert(key);

            IconTask task;
            task.key          = key;
            task.path         = representativePath;
            task.size         = size;
            task.extShared    = true;
            task.typeIcon     = true;
            task.noDisk       = !stableKey;
            m_taskQueue.push_back(std::move(task));
        }
    }
    m_workerSignal.notify_one();
    return -1;
}

int IconCache::GetIconIndexAsyncByPidl(const std::vector<unsigned char>& pidl,
                                       const std::wstring& parsingName, IconSize size)
{
    if (!m_initialized || pidl.empty())
    {
        return 0;
    }

    // 只服务 96/128/256 大档；16/48 仍走 GetIconIndexByPidl 的系统图像列表通道，
    // 那两套列表里系统槽位号是有效的，不需要自建列表转换。
    if (size != IconSize::Extra96 && size != IconSize::Extra128 && size != IconSize::Extra256)
    {
        return 0;
    }

    const std::wstring key = BuildNsKey(parsingName, pidl, size);

    // 1. 本次运行取过（自建大列表槽位索引）
    auto memory = m_diskIndexCache.find(key);
    if (memory != m_diskIndexCache.end())
    {
        return memory->second;
    }

    // 2. 确认取不到：回退默认图标，避免每次刷新都重试
    if (m_diskNegativeKeys.find(key) != m_diskNegativeKeys.end())
    {
        return 0;
    }

    // 虚拟项没有大小/修改时间，不读磁盘图标缓存，直接入队后台提取。
    EnsureWorkerStarted();
    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        if (m_pendingKeys.find(key) == m_pendingKeys.end() && m_taskQueue.size() < 512)
        {
            m_pendingKeys.insert(key);

            IconTask task;
            task.key    = key;
            task.path   = parsingName;
            task.size   = size;
            task.pidl   = pidl;
            task.noDisk = true;   // 只存内存，不写磁盘缓存
            m_taskQueue.push_back(std::move(task));
        }
    }
    m_workerSignal.notify_one();
    return -1;
}

int IconCache::GetThumbnailIndexAsync(const std::wstring& path, unsigned long long fileSize,
                                      FILETIME modified, IconSize size)
{
    if (!m_initialized || path.empty())
    {
        return 0;
    }

    // 没有大小/修改时间（虚拟项、驱动器）或 Shell 命名空间虚拟项：不走缩略图管线
    if (modified.dwLowDateTime == 0 && modified.dwHighDateTime == 0)
    {
        return 0;
    }
    if (path.compare(0, 2, L"::") == 0 || path.compare(0, 6, L"shell:") == 0)
    {
        return 0;
    }

    std::wstring normalized = path;
    if (normalized.size() == 2 && normalized[1] == L':')
    {
        normalized += L'\\';
    }

    const std::wstring key = BuildThumbKey(normalized, size, fileSize, modified);

    // 1. 本次运行取过
    auto memory = m_thumbIndexCache.find(key);
    if (memory != m_thumbIndexCache.end())
    {
        return memory->second;
    }

    // 2. 负缓存：确定取不到，直接回退普通图标
    if (m_thumbNegativeKeys.find(key) != m_thumbNegativeKeys.end())
    {
        return 0;
    }

    // 3. 磁盘缓存（读成品位图，几十微秒，界面线程做）
    const int diskIndex = LoadThumbFromDisk(key, size);
    if (diskIndex >= 0)
    {
        m_thumbIndexCache[key] = diskIndex;
        return diskIndex;
    }
    if (diskIndex == -2)
    {
        m_thumbNegativeKeys.insert(key);
        return 0;
    }

    // 4. 都没有 → 交给后台（同一个 key 不重复排队；队列上限 512）
    EnsureWorkerStarted();
    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        if (m_pendingKeys.find(key) == m_pendingKeys.end() && m_taskQueue.size() < 512)
        {
            m_pendingKeys.insert(key);

            IconTask task;
            task.key          = key;
            task.path         = normalized;
            task.size         = size;
            task.isThumbnail  = true;
            m_taskQueue.push_back(std::move(task));
        }
    }
    m_workerSignal.notify_one();
    return -1;
}

void IconCache::ClearThumbnailNegativeUnderPath(const std::wstring& dir)
{
    if (dir.empty())
    {
        return;
    }

    // 归一化：小写 + 末尾补分隔符。缓存 key 里的路径是小写存的；补尾分隔符避免
    // `X:\目录` 误匹配到 `X:\目录2` 这类同名相邻目录。
    std::wstring prefix = Lowercase(dir);
    if (prefix.empty())
    {
        return;
    }
    if (prefix.back() != L'\\')
    {
        prefix += L'\\';
    }

    // 1. 先在内存负缓存表里收集属于该目录的 key。
    //    内存一条都没有时直接返回，不递归扫磁盘缓存目录，省掉一次磁盘 IO；
    //    磁盘上若有本次进程还没读到的遗留负缓存，会在后续查询时由
    //    LoadThumbFromDisk 返回 -2 重新记回内存表，不影响正确性。
    std::vector<std::wstring> memKeys;
    for (const auto& key : m_thumbNegativeKeys)
    {
        bool belongs = false;

        const size_t firstPipe  = key.find(L'|');
        if (firstPipe != std::wstring::npos)
        {
            const size_t secondPipe = key.find(L'|', firstPipe + 1);
            if (secondPipe != std::wstring::npos)
            {
                const size_t pathStart = firstPipe + 1;
                const size_t pathLen   = secondPipe - firstPipe - 1;
                // 前缀匹配：只比较前 prefix.size() 个字符（与磁盘层写法一致）。
                // 不能拿整条路径段和前缀做整体相等，否则路径段带文件名永远更长、
                // 一条都匹配不上，内存负缓存就清不掉。
                belongs = pathLen >= prefix.size() &&
                          key.compare(pathStart, prefix.size(), prefix) == 0;
            }
        }

        if (belongs)
        {
            memKeys.push_back(key);
        }
    }

    // 内存没有该目录的负缓存：跳过磁盘扫描。
    if (memKeys.empty())
    {
        return;
    }

    // 2. 内存确有该目录的负缓存，才去清磁盘 negative 文件，并回传被删的 key。
    std::vector<std::wstring> removedKeys;
    if (m_thumbDiskCache != nullptr)
    {
        removedKeys = m_thumbDiskCache->ClearNegativeUnderPath(
            IconDiskCache::Kind::Thumbnail, prefix);
    }

    // 3. 删内存表条目；磁盘回传的 key 双保险：万一内存路径段比对有出入，也一并删掉。
    for (const auto& key : memKeys)
    {
        m_thumbNegativeKeys.erase(key);
    }
    for (const std::wstring& key : removedKeys)
    {
        m_thumbNegativeKeys.erase(key);
    }
}

int IconCache::PlaceholderIndex(IconSize size) const
{
    switch (size)
    {
    case IconSize::Extra96:   return m_placeholder96;
    case IconSize::Extra128:  return m_placeholder128;
    case IconSize::Extra256:  return m_placeholder256;
    case IconSize::Large:      return m_placeholderLarge;
    case IconSize::Medium:     return m_placeholderLarge;
    case IconSize::Small:
    default:                   return m_placeholderSmall;
    }
}

void IconCache::EnsureWorkerStarted()
{
    std::lock_guard<std::mutex> lock(m_workerMutex);
    if (m_worker.joinable())
    {
        return;
    }
    m_workerStop = false;
    m_worker = std::thread(&IconCache::WorkerMain, this);
}

void IconCache::StopWorker()
{
    if (!m_worker.joinable())
    {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        m_workerStop = true;
    }
    m_workerSignal.notify_all();
    m_worker.join();
}

// ----------------------------------------------------------------------------
// 把源图（BGRA）等比缩放到 side×side 透明画布并居中。
//
// 为什么要自己算插值、不直接 StretchBlt：
//   GDI 的位置传输不保证处理 alpha 通道（本文件前面就因此踩过"黑底"坑）。
//   这里先把颜色按 alpha 预乘，插值完再还原，透明边缘不会发黑也不会出现彩边。
// ----------------------------------------------------------------------------
namespace
{
    void ScaleBgraIntoCanvas(const std::vector<BYTE>& src, int srcW, int srcH, int side,
                             std::vector<BYTE>& canvas)
    {
        canvas.assign(static_cast<size_t>(side) * static_cast<size_t>(side) * 4u, 0);
        if (srcW <= 0 || srcH <= 0 ||
            src.size() < static_cast<size_t>(srcW) * static_cast<size_t>(srcH) * 4u)
        {
            return;
        }

        // 等比缩放（只缩不放过头：放大也允许，48 的图标在 256 档本来就只能放大）
        const double scale = std::min(static_cast<double>(side) / srcW,
                                      static_cast<double>(side) / srcH);
        const int dstW = std::max(1, static_cast<int>(srcW * scale + 0.5));
        const int dstH = std::max(1, static_cast<int>(srcH * scale + 0.5));
        const int offX = (side - dstW) / 2;
        const int offY = (side - dstH) / 2;

        for (int y = 0; y < dstH; ++y)
        {
            // 目标像素中心映射回源图坐标（-0.5 是像素中心对齐）
            double sy = (y + 0.5) * srcH / dstH - 0.5;
            if (sy < 0) { sy = 0; }
            int y0 = static_cast<int>(sy);
            if (y0 > srcH - 1) { y0 = srcH - 1; }
            int y1 = (y0 + 1 < srcH) ? y0 + 1 : y0;
            const double fy = sy - y0;

            for (int x = 0; x < dstW; ++x)
            {
                double sx = (x + 0.5) * srcW / dstW - 0.5;
                if (sx < 0) { sx = 0; }
                int x0 = static_cast<int>(sx);
                if (x0 > srcW - 1) { x0 = srcW - 1; }
                int x1 = (x0 + 1 < srcW) ? x0 + 1 : x0;
                const double fx = sx - x0;

                double acc[4] = { 0, 0, 0, 0 };
                const int xs[2] = { x0, x1 };
                const int ys[2] = { y0, y1 };
                const double wx[2] = { 1.0 - fx, fx };
                const double wy[2] = { 1.0 - fy, fy };

                for (int iy = 0; iy < 2; ++iy)
                {
                    for (int ix = 0; ix < 2; ++ix)
                    {
                        const size_t off =
                            (static_cast<size_t>(ys[iy]) * srcW + xs[ix]) * 4u;
                        const double a = src[off + 3] / 255.0;
                        const double w = wx[ix] * wy[iy];
                        // 预乘 alpha 后加权
                        acc[0] += src[off + 0] * a * w;
                        acc[1] += src[off + 1] * a * w;
                        acc[2] += src[off + 2] * a * w;
                        acc[3] += src[off + 3] * w;
                    }
                }

                const size_t dst = (static_cast<size_t>(offY + y) * side + (offX + x)) * 4u;
                const double outA = acc[3];
                if (outA <= 0.5)
                {
                    continue;   // 全透明：保持画布上的 0
                }
                // 还原成直通 alpha
                const double k = 255.0 / outA;
                canvas[dst + 0] = static_cast<BYTE>(std::min(255.0, acc[0] * k + 0.5));
                canvas[dst + 1] = static_cast<BYTE>(std::min(255.0, acc[1] * k + 0.5));
                canvas[dst + 2] = static_cast<BYTE>(std::min(255.0, acc[2] * k + 0.5));
                canvas[dst + 3] = static_cast<BYTE>(std::min(255.0, outA + 0.5));
            }
        }
    }
}

// ----------------------------------------------------------------------------
// 「文件类型图标」：只按扩展名问系统，绝不打开代表文件。
//
// 为什么要单独一条路：
//   大档（96/128/256）缩略图到货前得先用一张图顶住格子。以前是拿"代表文件"去问
//   IShellItemImageFactory 要 ICONONLY，可有的处理器（Corel 就是）不认 ICONONLY，
//   直接把那个文件的内容缩略图返回来——于是整个目录的 cdr 先统一显示成"某一个
//   cdr 文件的缩略图"，再逐个变成自己的，观感很差。
//   这里改成纯按扩展名取类型图标（cdr 绿色图标、pdf 的 PDF 图标），
//   和 48 档"没缩略图时显示的图标"完全一致。
// ----------------------------------------------------------------------------
bool IconCache::ExtractTypeIcon(const IconTask& task, std::vector<BYTE>& pixels,
                                int& width, int& height)
{
    if (task.path.empty())
    {
        return false;
    }
    const std::wstring extension = ExtractExtension(task.path);
    if (extension.empty())
    {
        return false;
    }

    // 假文件名 + USEFILEATTRIBUTES：系统不会去访问这个文件，只按后缀查图标表
    std::wstring fakeName = L"file";
    fakeName += extension;

    SHFILEINFOW fileInfo = {};
    const DWORD_PTR result = ::SHGetFileInfoW(fakeName.c_str(), FILE_ATTRIBUTE_NORMAL, &fileInfo,
                                              sizeof(fileInfo),
                                              SHGFI_SYSICONINDEX | SHGFI_LARGEICON |
                                              SHGFI_USEFILEATTRIBUTES);
    if (result == 0)
    {
        return false;
    }

    // 系统各尺寸列表共用同一套图标编号，优先从 Jumbo（256）取原图，取不到退回 48
    HICON icon = nullptr;
    if (m_workerJumboList != nullptr)
    {
        if (FAILED(m_workerJumboList->GetIcon(fileInfo.iIcon, ILD_TRANSPARENT, &icon)))
        {
            icon = nullptr;
        }
    }
    if (icon == nullptr && m_workerLargeList != nullptr)
    {
        if (FAILED(m_workerLargeList->GetIcon(fileInfo.iIcon, ILD_TRANSPARENT, &icon)))
        {
            icon = nullptr;
        }
    }
    if (icon == nullptr)
    {
        return false;
    }

    std::vector<BYTE> srcPixels;
    int srcW = 0, srcH = 0;
    const bool ok = ExtractIconBits(icon, srcPixels, srcW, srcH);
    ::DestroyIcon(icon);
    if (!ok)
    {
        return false;
    }

    const int side = SideOf(task.size);
    ScaleBgraIntoCanvas(srcPixels, srcW, srcH, side, pixels);
    width  = side;
    height = side;
    return true;
}

bool IconCache::ExtractTaskIcon(const IconTask& task, std::vector<BYTE>& pixels,
                                int& width, int& height)
{
    if (task.path.empty())
    {
        return false;
    }

    // 96 / 128 / 256 大档：系统没有现成大图标列表，走图像工厂按请求边长取普通图标，
    // 不从 48 拉大（避免发糊）。
    if (task.size == IconSize::Extra96 || task.size == IconSize::Extra128 ||
        task.size == IconSize::Extra256)
    {
        return ExtractTaskImage(task, false, pixels, width, height);
    }

    const bool large = (task.size == IconSize::Large);
    const DWORD sizeFlag = large ? SHGFI_LARGEICON : SHGFI_SMALLICON;

    SHFILEINFOW fileInfo = {};
    const DWORD_PTR result = ::SHGetFileInfoW(task.path.c_str(), 0, &fileInfo, sizeof(fileInfo),
                                              SHGFI_SYSICONINDEX | sizeFlag);
    if (result == 0)
    {
        return false;
    }

    // 用后台线程自己那份系统图像列表取图标（COM 对象不能跨线程用）
    IImageList* list = large ? m_workerLargeList : m_workerSmallList;
    if (list == nullptr)
    {
        return false;
    }

    HICON icon = nullptr;
    if (FAILED(list->GetIcon(fileInfo.iIcon, ILD_TRANSPARENT, &icon)) || icon == nullptr)
    {
        return false;
    }

    const bool ok = ExtractIconBits(icon, pixels, width, height);
    ::DestroyIcon(icon);
    return ok;
}

// ----------------------------------------------------------------------------
// 后台线程：经 IShellItemImageFactory 取图，转成 side×side 的 32 位 BGRA 像素。
//   thumbnail=true  取内容缩略图（THUMBNAILONLY）；
//   thumbnail=false 取普通文件/程序图标（ICONONLY）。
// 接口按请求边长返回保留宽高比的位图；这里再等比贴进方形透明画布居中。
// ----------------------------------------------------------------------------
bool IconCache::ExtractTaskImage(const IconTask& task, bool thumbnail,
                                 std::vector<BYTE>& pixels, int& width, int& height)
{
    if (task.path.empty() && task.pidl.empty())
    {
        return false;
    }

    wil::com_ptr<IShellItem> item;
    HRESULT hr;
    if (!task.pidl.empty())
    {
        // 虚拟项：解析名回不去 Shell，优先用绝对 PIDL 建对象（PIDL 字节在任务里已拷贝）
        auto abs = reinterpret_cast<PCIDLIST_ABSOLUTE>(const_cast<unsigned char*>(task.pidl.data()));
        hr = ::SHCreateItemFromIDList(abs, IID_PPV_ARGS(&item));
        // PIDL 失效时再退一步：解析名若还能用，按名字建对象救一把
        if (FAILED(hr) && !task.path.empty())
        {
            hr = ::SHCreateItemFromParsingName(task.path.c_str(), nullptr, IID_PPV_ARGS(&item));
        }
    }
    else
    {
        hr = ::SHCreateItemFromParsingName(task.path.c_str(), nullptr, IID_PPV_ARGS(&item));
    }
    if (FAILED(hr) || item == nullptr)
    {
        return false;
    }

    wil::com_ptr<IShellItemImageFactory> factory;
    hr = item->QueryInterface(IID_PPV_ARGS(&factory));
    if (FAILED(hr) || factory == nullptr)
    {
        return false;
    }

    const int side = SideOf(task.size);
    SIZE request = { side, side };
    HBITMAP hbmp = nullptr;
    // THUMBNAILONLY：只要内容缩略图；ICONONLY：只要文件图标；RESIZETOFIT：保持宽高比缩进修方形框
    const DWORD flags = thumbnail
        ? (SIIGBF_THUMBNAILONLY | SIIGBF_RESIZETOFIT)
        : (SIIGBF_ICONONLY | SIIGBF_RESIZETOFIT);
    hr = factory->GetImage(request, flags, &hbmp);
    if (FAILED(hr) || hbmp == nullptr)
    {
        return false;
    }

    BITMAP srcBm = {};
    ::GetObjectW(hbmp, sizeof(srcBm), &srcBm);
    if (srcBm.bmWidth <= 0 || srcBm.bmHeight <= 0)
    {
        ::DeleteObject(hbmp);
        return false;
    }

    const int srcW = srcBm.bmWidth;
    const int srcH = srcBm.bmHeight;

    // 方案 A：直接用 GetDIBits 读源位图（和 48 档 ExtractIconBits 同一取法），
    // 不再经自建 DIBSection + StretchBlt——GDI 位块传输不保证带 alpha，是黑底根因。
    BITMAPINFO srcInfo = {};
    srcInfo.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    srcInfo.bmiHeader.biWidth       = srcW;
    srcInfo.bmiHeader.biHeight      = -srcH;   // 负高度 = 自上而下
    srcInfo.bmiHeader.biPlanes      = 1;
    srcInfo.bmiHeader.biBitCount    = 32;
    srcInfo.bmiHeader.biCompression = BI_RGB;

    std::vector<BYTE> srcPixels(static_cast<size_t>(srcW) * srcH * 4u, 0);

    HDC screenDc = ::GetDC(nullptr);
    const int lines = ::GetDIBits(screenDc, hbmp, 0, srcH,
                                  srcPixels.data(), &srcInfo, DIB_RGB_COLORS);
    ::ReleaseDC(nullptr, screenDc);

    if (lines == 0)
    {
        ::DeleteObject(hbmp);
        return false;
    }

    // 整图 alpha 全 0（源是 24 位 / 无透明通道）时按不透明补齐；
    // 带 alpha 的源（图标半透明边缘）原样保留。
    bool hasAlpha = false;
    for (size_t index = 3; index < srcPixels.size(); index += 4)
    {
        if (srcPixels[index] != 0)
        {
            hasAlpha = true;
            break;
        }
    }
    if (!hasAlpha)
    {
        for (size_t index = 3; index < srcPixels.size(); index += 4)
        {
            srcPixels[index] = 255;
        }
    }

    // 纯内存把源图等比贴进 side×side 透明画布居中（不走 StretchBlt），
    // 四周留透明；源接口已按 RESIZETOFIT 保留宽高比，这里只做居中放置。
    std::vector<BYTE> canvasPixels(static_cast<size_t>(side) * side * 4u, 0);
    const int dw = std::min(srcW, side);
    const int dh = std::min(srcH, side);
    const int dx = (side - dw) / 2;
    const int dy = (side - dh) / 2;
    for (int y = 0; y < dh; ++y)
    {
        const BYTE* srcRow = srcPixels.data() + static_cast<size_t>(y) * srcW * 4;
        BYTE*       dstRow = canvasPixels.data() +
                             (static_cast<size_t>(dy + y) * side + dx) * 4;
        std::memcpy(dstRow, srcRow, static_cast<size_t>(dw) * 4);
    }

    ::DeleteObject(hbmp);

    width  = side;
    height = side;
    pixels = std::move(canvasPixels);
    return true;
}

// ----------------------------------------------------------------------------
// WIC 自解码兜底：绕开 Shell 缩略图处理器，直接用 WIC 打开文件流解码。
// 云占位重解析替身走不通处理器链路、但图片字节本身可解时，靠这一级出图。
// 输出口径与工厂分支一致：side×side 透明画布，BGRA，内容等比居中。
// ----------------------------------------------------------------------------
bool IconCache::ExtractTaskImageWic(const IconTask& task, std::vector<BYTE>& pixels,
                                     int& width, int& height)
{
    if (task.path.empty())
    {
        return false;
    }

    const int side = SideOf(task.size);

    wil::com_ptr<IWICImagingFactory> wicFactory;
    HRESULT hr = ::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&wicFactory));
    if (FAILED(hr) || !wicFactory)
    {
        return false;
    }

    wil::com_ptr<IWICBitmapDecoder> decoder;
    hr = wicFactory->CreateDecoderFromFilename(task.path.c_str(), nullptr, GENERIC_READ,
                                               WICDecodeMetadataCacheOnLoad, &decoder);
    if (FAILED(hr) || !decoder)
    {
        return false;
    }

    wil::com_ptr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame)
    {
        return false;
    }

    // 原始像素宽高：等比缩放要按它算，不能像菜单图标那样硬压成正方形。
    UINT origW = 0;
    UINT origH = 0;
    frame->GetSize(&origW, &origH);
    if (origW == 0 || origH == 0)
    {
        return false;
    }

    wil::com_ptr<IWICFormatConverter> converter;
    hr = wicFactory->CreateFormatConverter(&converter);
    if (FAILED(hr) || !converter)
    {
        return false;
    }
    hr = converter->Initialize(frame.get(), GUID_WICPixelFormat32bppBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0,
                                WICBitmapPaletteTypeCustom);
    if (FAILED(hr))
    {
        return false;
    }

    // 等比缩放进 side×side 方框；图比方框小则不放大，保持原尺寸。
    double scale = 1.0;
    if (origW > static_cast<UINT>(side) || origH > static_cast<UINT>(side))
    {
        scale = std::min(static_cast<double>(side) / origW,
                         static_cast<double>(side) / origH);
    }
    const int newW = std::max(1, std::min(side, static_cast<int>(origW * scale + 0.5)));
    const int newH = std::max(1, std::min(side, static_cast<int>(origH * scale + 0.5)));

    wil::com_ptr<IWICBitmapScaler> scaler;
    hr = wicFactory->CreateBitmapScaler(&scaler);
    if (FAILED(hr) || !scaler)
    {
        return false;
    }
    hr = scaler->Initialize(converter.get(), static_cast<UINT>(newW),
                            static_cast<UINT>(newH), WICBitmapInterpolationModeHighQualityCubic);
    if (FAILED(hr))
    {
        return false;
    }

    const UINT stride = static_cast<UINT>(newW) * 4;
    std::vector<BYTE> srcPixels(static_cast<size_t>(newW) * newH * 4u, 0);
    hr = scaler->CopyPixels(nullptr, stride, static_cast<UINT>(srcPixels.size()),
                            srcPixels.data());
    if (FAILED(hr))
    {
        return false;
    }

    // 整图 alpha 全 0（24 位 / 无透明通道）按不透明补齐；带 alpha 的源原样保留。
    bool hasAlpha = false;
    for (size_t index = 3; index < srcPixels.size(); index += 4)
    {
        if (srcPixels[index] != 0)
        {
            hasAlpha = true;
            break;
        }
    }
    if (!hasAlpha)
    {
        for (size_t index = 3; index < srcPixels.size(); index += 4)
        {
            srcPixels[index] = 255;
        }
    }

    // 贴进 side×side 透明画布居中，摆位口径与工厂分支一致。
    std::vector<BYTE> canvasPixels(static_cast<size_t>(side) * side * 4u, 0);
    const int dx = (side - newW) / 2;
    const int dy = (side - newH) / 2;
    for (int y = 0; y < newH; ++y)
    {
        const BYTE* srcRow = srcPixels.data() + static_cast<size_t>(y) * newW * 4;
        BYTE*       dstRow = canvasPixels.data() +
                             (static_cast<size_t>(dy + y) * side + dx) * 4;
        std::memcpy(dstRow, srcRow, static_cast<size_t>(newW) * 4);
    }

    width  = side;
    height = side;
    pixels = std::move(canvasPixels);
    return true;
}

bool IconCache::ExtractTaskThumbnail(const IconTask& task, std::vector<BYTE>& pixels,
                                     int& width, int& height)
{
    // 第一级：先走 Shell 工厂（能复用系统已沉淀的缩略图缓存）。
    if (ExtractTaskImage(task, true, pixels, width, height))
    {
        return true;
    }

    // 第二级：工厂取不到（云占位重解析替身这类处理器链路不通的情况），
    // 再用 WIC 直接读文件流自解码；仍失败才回退负缓存。
    return ExtractTaskImageWic(task, pixels, width, height);
}

void IconCache::WorkerMain()
{
    // 后台线程里调 Shell 接口，先把 COM 初始化好（单线程套间，和资源管理器一致）
    ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // 系统图像列表按线程各拿一份
    ::SHGetImageList(SHIL_SMALL, IID_IImageList, reinterpret_cast<void**>(&m_workerSmallList));
    ::SHGetImageList(SHIL_EXTRALARGE, IID_IImageList, reinterpret_cast<void**>(&m_workerLargeList));
    // Jumbo（256）用来取"文件类型图标"的原图，拿不到不影响功能（会退回 48）
    ::SHGetImageList(SHIL_JUMBO, IID_IImageList, reinterpret_cast<void**>(&m_workerJumboList));

    for (;;)
    {
        IconTask task;
        {
            std::unique_lock<std::mutex> lock(m_workerMutex);
            m_workerSignal.wait(lock, [this]() { return m_workerStop || !m_taskQueue.empty(); });
            if (m_workerStop && m_taskQueue.empty())
            {
                break;
            }

            // 图标任务优先，缩略图往后排。
            //
            // 为什么：缩略图是最贵的一类（要真去渲染文件内容，实测平均 50ms 上下），
            // 一个目录几十个文件就是好几秒。文件夹 / exe / 快捷方式 / 扩展名类型图标
            // 都是"便宜且用户第一眼就看"的，如果按先来后到排，它们会被一堆缩略图
            // 堵在后面，表现就是"文件夹图标半天不出来"。
            // 队列上限 512，线性找一遍的代价可以忽略。
            auto iconTask = std::find_if(m_taskQueue.begin(), m_taskQueue.end(),
                                         [](const IconTask& item) { return !item.isThumbnail; });
            if (iconTask != m_taskQueue.end())
            {
                task = std::move(*iconTask);
                m_taskQueue.erase(iconTask);
            }
            else
            {
                task = std::move(m_taskQueue.front());
                m_taskQueue.pop_front();
            }
        }

        std::vector<BYTE> pixels;
        int width  = 0;
        int height = 0;

        // 出队之后再校一道：这个后缀在本次运行里已经放弃了，就别真去调工厂。
        // 首次进目录时几十条缩略图任务是同一瞬间排的队，那时失败账还是 0，
        // 若等它们一个个排到队头才发现"没处理器"，就会白跑几十次（实测 24 个 cdr
        // 每个 50ms 上下，合计一秒多），文件夹 / 类型图标全被堵在后面。
        if (task.isThumbnail && !task.path.empty() &&
            ThumbnailGivenUp(ExtractExtension(task.path)))
        {
            {
                std::lock_guard<std::mutex> lock(m_readyMutex);
                IconReady ready;
                ready.key         = task.key;
                ready.size        = task.size;
                ready.negative    = true;
                ready.isThumbnail = true;
                ready.extShared   = task.extShared;
                m_readyIcons.push_back(std::move(ready));
            }
            {
                std::lock_guard<std::mutex> lock(m_workerMutex);
                m_pendingKeys.erase(task.key);
            }
            if (m_notifyWindow != nullptr)
            {
                ::PostMessageW(m_notifyWindow, kMessageIconReady, 0, 0);
            }
            continue;
        }

        const auto extractStart = std::chrono::steady_clock::now();
        // 按任务类型分流：缩略图走位图接口，类型图标走"按后缀问系统"，其余走系统图标列表
        const bool extracted = task.typeIcon
            ? ExtractTypeIcon(task, pixels, width, height)
            : (task.isThumbnail
                   ? ExtractTaskThumbnail(task, pixels, width, height)
                   : ExtractTaskIcon(task, pixels, width, height));
        const long long elapsedMs = static_cast<long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - extractStart).count());

        m_extractCount.fetch_add(1);
        m_extractTotalMs.fetch_add(elapsedMs);

        // 扩展名能力取样：这一张图是"真内容图"还是"统一图标"，靠实际结果判断，
        // 不靠注册表声明。
        //
        // 【采样只认 48 档，别的档位一概不采】
        //   同一张图在不同档位边长不同（48×48 / 96×96 / 128×128 / 256×256），
        //   像素哈希必然不一样。如果各档位混着采，同一后缀只要用户在两个档位间切一次，
        //   就会被判成"图不同"→ 误判成 A 组（逐文件），实测就是这么全线误判的。
        //   现在只拿 48 档采样：48 是"图标真身"的最小公共档位，同一后缀同一档位的图
        //   经实测字节级完全相同，判据才可靠。
        if (extracted && !task.path.empty())
        {
            const std::wstring sampleExt = ExtractExtension(task.path);
            if (!sampleExt.empty() && sampleExt[0] == L'.')
            {
                if (task.isThumbnail)
                {
                    // 真出过缩略图 → 这个后缀就是"能出内容图"的铁证（任何档位都算）
                    RecordThumbnailSuccess(sampleExt);
                }
                else if (task.size == IconSize::Large)
                {
                    if (!IsEmbeddedIconExtension(task.path))
                    {
                        RecordIconSample(sampleExt, HashPixels(pixels));
                    }
                }
            }
        }
        else if (!extracted && !task.isThumbnail && !task.path.empty())
        {
            // 取图失败也要记一笔：整个后缀一个样本都没成功、连失败几次就该收手，
            // 不能让它把每个文件都拖去白跑一遍。失败同样只认 48 档，理由同上。
            if (task.size == IconSize::Large)
            {
                const std::wstring failExt = ExtractExtension(task.path);
                if (!failExt.empty() && failExt[0] == L'.' && !IsEmbeddedIconExtension(task.path))
                {
                    RecordIconFailure(failExt);
                }
            }
        }
        else if (!extracted && task.isThumbnail && !task.path.empty())
        {
            // 缩略图失败：给这个后缀记一笔（本次运行够 3 次就不再为它排队，
            // 免得没装处理器的机器上每次进目录都白跑一遍）
            const std::wstring failExt = ExtractExtension(task.path);
            if (!failExt.empty() && failExt[0] == L'.')
            {
                RecordThumbnailFailure(failExt);
            }
        }

        // 顺手落盘（后台线程写，不占界面）：图标存 icons 缓存，缩略图存 thumbs 缓存。
        // noDisk（虚拟命名空间项）没有大小/修改时间身份，只存内存，不写磁盘。
        IconDiskCache*       cache = task.isThumbnail ? m_thumbDiskCache.get() : m_diskCache.get();
        IconDiskCache::Kind  kind  = task.isThumbnail
                                         ? IconDiskCache::Kind::Thumbnail
                                         : IconDiskCache::Kind::Icon;
        if (cache != nullptr && !task.noDisk)
        {
            IconDiskCache::Entry entry;
            bool save = true;
            if (extracted)
            {
                entry.width  = width;
                entry.height = height;
                entry.pixels = pixels;
            }
            else
            {
                // 扩展名共享键绝不落"失败"：一个坏文件就能把整个后缀永久拖成白纸。
                // 失败只允许记在文件级（file| / thumb| 键，各自带路径）。
                entry.negative = true;
                save = !task.extShared;
            }
            if (save)
            {
                cache->Save(kind, task.key, entry);
            }
        }

        // 交给界面线程去塞图像列表（GDI/图像列表只在界面线程碰）
        {
            std::lock_guard<std::mutex> lock(m_readyMutex);
            IconReady ready;
            ready.key          = task.key;
            ready.size         = task.size;
            ready.negative     = !extracted;
            ready.isThumbnail  = task.isThumbnail;
            ready.extShared    = task.extShared;
            ready.width        = width;
            ready.height       = height;
            ready.pixels       = std::move(pixels);
            m_readyIcons.push_back(std::move(ready));
        }

        {
            std::lock_guard<std::mutex> lock(m_workerMutex);
            m_pendingKeys.erase(task.key);
        }

        if (m_notifyWindow != nullptr)
        {
            ::PostMessageW(m_notifyWindow, kMessageIconReady, 0, 0);
        }
    }

    if (m_workerSmallList != nullptr)
    {
        m_workerSmallList->Release();
        m_workerSmallList = nullptr;
    }
    if (m_workerLargeList != nullptr)
    {
        m_workerLargeList->Release();
        m_workerLargeList = nullptr;
    }
    if (m_workerJumboList != nullptr)
    {
        m_workerJumboList->Release();
        m_workerJumboList = nullptr;
    }

    ::CoUninitialize();
}

bool IconCache::ConsumeReadyIcons()
{
    std::vector<IconReady> ready;
    {
        std::lock_guard<std::mutex> lock(m_readyMutex);
        ready.swap(m_readyIcons);
    }

    if (ready.empty())
    {
        return false;
    }

    for (auto& item : ready)
    {
        if (item.negative)
        {
            // 负缓存也分两套：图标 key 和缩略图 key 前缀不同，不会串
            if (item.isThumbnail)
            {
                m_thumbNegativeKeys.insert(item.key);
            }
            else if (item.extShared)
            {
                // 扩展名共享键的失败：只在本进程里计次数，试够 3 次才停，
                // 而且永远不落盘——不能让一个坏文件把整个后缀拖成白纸。
                const int misses = ++m_extKeyFailCount[item.key];
                if (misses >= 3)
                {
                    m_diskNegativeKeys.insert(item.key);
                }
            }
            else
            {
                m_diskNegativeKeys.insert(item.key);
            }
            continue;
        }

        HICON icon = CreateIconFromBits(item.width, item.height, item.pixels);
        if (icon == nullptr)
        {
            continue;
        }

        HIMAGELIST target = TargetImageList(item.size);
        if (target == nullptr)
        {
            ::DestroyIcon(icon);
            continue;
        }

        const int index = ::ImageList_ReplaceIcon(target, -1, icon);
        ::DestroyIcon(icon);
        if (index >= 0)
        {
            if (item.isThumbnail)
            {
                m_thumbIndexCache[item.key] = index;
                // 成功出图后摘掉同 key 的旧失败标记，避免旧负缓存把成品挡在后面
                m_thumbNegativeKeys.erase(item.key);
            }
            else
            {
                // 按扩展名共享的关联图标进扩展名表；其余（exe/lnk/文件夹/虚拟项）进路径表
                if (item.extShared)
                {
                    m_extraExtIndexCache[item.key] = index;
                    m_extKeyFailCount.erase(item.key);   // 成功后清零，失败计数不再累计
                }
                else
                {
                    m_diskIndexCache[item.key] = index;
                }
            }
        }
    }

    return true;
}

// ============================================================================
// 按绝对 PIDL 取图标（控制面板那类「字符串解析不回来」的项专用）
// ============================================================================

int IconCache::GetIconIndexByPidl(const std::vector<unsigned char>& pidl, IconSize size)
{
    if (!m_initialized || pidl.empty())
    {
        return 0;
    }

    const bool  large    = (size == IconSize::Large);
    const DWORD sizeFlag = large ? SHGFI_LARGEICON : SHGFI_SMALLICON;

    SHFILEINFOW fileInfo = {};

    // pidl 的字节就是绝对 PIDL 本身，SHGetFileInfo 收的就是这根指针
    DWORD_PTR result = ::SHGetFileInfoW(
        reinterpret_cast<LPCWSTR>(pidl.data()),
        0,
        &fileInfo,
        sizeof(fileInfo),
        SHGFI_PIDL | SHGFI_SYSICONINDEX | sizeFlag);

    return (result != 0) ? fileInfo.iIcon : 0;
}

// ============================================================================
// 半透明图标（被剪切的条目用）
// ============================================================================

HICON IconCache::CreateDimmedIcon(HICON source, int size)
{
    if (source == nullptr || size <= 0)
    {
        return nullptr;
    }

    // 32 位带 alpha 的位图，图标才能保住透明边缘
    BITMAPINFO bitmapInfo = {};
    bitmapInfo.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bitmapInfo.bmiHeader.biWidth       = size;
    bitmapInfo.bmiHeader.biHeight      = -size;   // 负数 = 从上往下，省得上下颠倒
    bitmapInfo.bmiHeader.biPlanes      = 1;
    bitmapInfo.bmiHeader.biBitCount    = 32;
    bitmapInfo.bmiHeader.biCompression = BI_RGB;

    void*    pixels   = nullptr;
    HDC      screenDc = ::GetDC(nullptr);
    HBITMAP  bitmap   = ::CreateDIBSection(screenDc, &bitmapInfo, DIB_RGB_COLORS, &pixels, nullptr, 0);

    if (bitmap == nullptr || pixels == nullptr)
    {
        if (bitmap != nullptr)
        {
            ::DeleteObject(bitmap);
        }
        ::ReleaseDC(nullptr, screenDc);
        return nullptr;
    }

    HDC     memoryDc = ::CreateCompatibleDC(screenDc);
    HBITMAP oldBitmap = static_cast<HBITMAP>(::SelectObject(memoryDc, bitmap));

    // 先把原图标画进去（含 alpha 通道）
    ::DrawIconEx(memoryDc, 0, 0, source, size, size, 0, nullptr, DI_NORMAL);

    ::SelectObject(memoryDc, oldBitmap);
    ::DeleteDC(memoryDc);
    ::ReleaseDC(nullptr, screenDc);

    // 把每个像素的 alpha 减半，就得到"淡了一半"的效果
    uint32_t* pixelData = static_cast<uint32_t*>(pixels);
    int       total     = size * size;

    bool hasAlpha = false;
    for (int i = 0; i < total; ++i)
    {
        uint32_t alpha = (pixelData[i] >> 24) & 0xFF;
        if (alpha != 0)
        {
            hasAlpha = true;
            pixelData[i] = (pixelData[i] & 0x00FFFFFF) |
                           (static_cast<uint32_t>(alpha / 2) << 24);
        }
    }

    // 图标根本没有 alpha 通道（老式图标），淡化没有意义，直接放弃
    if (!hasAlpha)
    {
        ::DeleteObject(bitmap);
        return nullptr;
    }

    // 位图转回 HICON
    ICONINFO iconInfo = {};
    iconInfo.fIcon    = TRUE;
    iconInfo.hbmColor = bitmap;
    iconInfo.hbmMask  = ::CreateBitmap(size, size, 1, 1, nullptr);

    HICON result = ::CreateIconIndirect(&iconInfo);

    if (iconInfo.hbmMask != nullptr)
    {
        ::DeleteObject(iconInfo.hbmMask);
    }
    ::DeleteObject(bitmap);

    return result;
}

int IconCache::GetDimmedIconIndex(int originalIndex, IconSize size)
{
    if (!m_initialized || originalIndex < 0)
    {
        return originalIndex;
    }

    // 目标列表：淡化副本要追加回的那本清单
    HIMAGELIST targetList = TargetImageList(size);
    if (targetList == nullptr)
    {
        return originalIndex;
    }

    // 96/128/256 是程序自建列表；16/32/48 用的是系统图像列表。
    // 两类清单的槽位编号互不相通：取原图的来源清单、淡化缓存都必须按档分开。
    const bool isExtra = (size == IconSize::Extra96 ||
                          size == IconSize::Extra128 ||
                          size == IconSize::Extra256);

    // 选本档对应的淡化缓存（原索引 → 淡副本索引）
    std::unordered_map<int, int>* dimmedCache = nullptr;
    if (size == IconSize::Small)
    {
        dimmedCache = &m_dimmedIconCache;
    }
    else if (isExtra)
    {
        if (size == IconSize::Extra96)        dimmedCache = &m_dimmed96;
        else if (size == IconSize::Extra128)  dimmedCache = &m_dimmed128;
        else                                  dimmedCache = &m_dimmed256;
    }
    else
    {
        dimmedCache = &m_largeDimmedIconCache;
    }

    auto cached = dimmedCache->find(originalIndex);
    if (cached != dimmedCache->end())
    {
        return cached->second;
    }

    int sizeX = 16, sizeY = 16;
    ::ImageList_GetIconSize(targetList, &sizeX, &sizeY);

    HICON original = nullptr;
    if (isExtra)
    {
        // 自建列表：原图就从目标清单取。槽位是自建编号，若跑去系统列表取，
        // 会按错清单翻出别人的图标——这就是大档隐藏/剪切项串位的根因。
        original = ::ImageList_GetIcon(targetList, originalIndex, ILD_TRANSPARENT);
    }
    else
    {
        // 系统列表：16 取小列表，32/48 取大列表（沿用旧口径）
        IImageList* sourceList = (size == IconSize::Small)
                                     ? m_systemImageList.get()
                                     : m_largeSystemImageList.get();
        if (sourceList == nullptr)
        {
            return originalIndex;
        }
        sourceList->GetIcon(originalIndex, ILD_TRANSPARENT, &original);
    }

    if (original == nullptr)
    {
        return originalIndex;
    }

    HICON dimmed = CreateDimmedIcon(original, sizeX);
    ::DestroyIcon(original);

    if (dimmed == nullptr)
    {
        return originalIndex;
    }

    // 追加进同一个图像列表，列表控件的图标索引就能直接用了
    // ImageList_ReplaceIcon 传 -1 表示"不替换，直接加一个"，
    // 返回新图标的索引；失败返回 -1。
    // （IImageList::Add 只收位图不收图标，所以这里用 comctl32 的 C 接口）
    int newIndex = ::ImageList_ReplaceIcon(targetList, -1, dimmed);
    ::DestroyIcon(dimmed);

    if (newIndex < 0)
    {
        return originalIndex;
    }

    (*dimmedCache)[originalIndex] = newIndex;
    return newIndex;
}

// ============================================================================
// 快捷方式箭头（系统自带 overlay）
// ============================================================================

int IconCache::QueryShortcutOverlayIndex(bool large)
{
    SHFILEINFOW fi = {};
    // 假文件名 + USEFILEATTRIBUTES：系统不真的访问磁盘，只按扩展名问图标
    const DWORD flags = SHGFI_ICON | SHGFI_OVERLAYINDEX |
                        (large ? SHGFI_LARGEICON : SHGFI_SMALLICON) |
                        SHGFI_USEFILEATTRIBUTES;
    const DWORD_PTR ret = ::SHGetFileInfoW(L"shortcut.lnk", FILE_ATTRIBUTE_NORMAL,
                                            &fi, sizeof(fi), flags);
    if (ret == 0)
    {
        return -1;
    }
    // SHGFI_OVERLAYINDEX：overlay 槽位号放在 iIcon 高 8 位
    return (fi.iIcon >> 24) & 0xFF;
}

HICON IconCache::ArrowOverlay(IconSize size)
{
    const bool  large       = (size != IconSize::Small);
    HICON&      cachedIcon = large ? m_arrowLarge : m_arrowSmall;
    int&        cachedSlot = large ? m_arrowIndexLarge : m_arrowIndexSmall;
    IImageList* list       = large ? m_largeSystemImageList.get()
                                   : m_systemImageList.get();

    // 已取到就直接复用（两档各缓存一份）
    if (cachedIcon != nullptr)
    {
        return cachedIcon;
    }
    if (!m_initialized || list == nullptr)
    {
        return nullptr;
    }

    if (cachedSlot < 0)
    {
        cachedSlot = QueryShortcutOverlayIndex(large);
    }
    // overlay 槽位是 1-based 的掩码位，0 视为无效
    if (cachedSlot <= 0)
    {
        return nullptr;
    }

    // 关键：掩码槽位不能直接当图像列表索引取图。先要经 GetOverlayImage
    // 把 1-based overlay 槽位换算成基础图像列表里的 0-based 图像索引，
    // 再用这个索引 GetIcon 才能拿到真正的箭头图标（否则会取到空白/错图）。
    int baseImageIndex = -1;
    const HRESULT hrOverlay = list->GetOverlayImage(cachedSlot, &baseImageIndex);
    if (FAILED(hrOverlay) || baseImageIndex < 0)
    {
        Logger::Warn(L"快捷方式箭头：GetOverlayImage 失败 slot=" +
                     std::to_wstring(cachedSlot) + L"，hr=" +
                     Logger::FormatHresult(hrOverlay));
        return nullptr;
    }

    HICON icon = nullptr;
    const HRESULT hrIcon = list->GetIcon(baseImageIndex, ILD_TRANSPARENT, &icon);
    if (FAILED(hrIcon) || icon == nullptr)
    {
        Logger::Warn(L"快捷方式箭头：GetIcon 失败 img=" +
                     std::to_wstring(baseImageIndex) + L"，hr=" +
                     Logger::FormatHresult(hrIcon));
        return nullptr;
    }

    cachedIcon = icon;
    return cachedIcon;
}

// ============================================================================
// 主图标 + overlay 角标合成
// ============================================================================

HICON IconCache::CreateCompositeIcon(HICON base, HICON overlay, int size)
{
    if (base == nullptr || overlay == nullptr || size <= 0)
    {
        return nullptr;
    }

    // 32 位带 alpha 的位图，保住主图标与角标的透明边缘
    BITMAPINFO bitmapInfo = {};
    bitmapInfo.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bitmapInfo.bmiHeader.biWidth       = size;
    bitmapInfo.bmiHeader.biHeight      = -size;
    bitmapInfo.bmiHeader.biPlanes      = 1;
    bitmapInfo.bmiHeader.biBitCount    = 32;
    bitmapInfo.bmiHeader.biCompression = BI_RGB;

    void*    pixels   = nullptr;
    HDC      screenDc = ::GetDC(nullptr);
    HBITMAP  bitmap   = ::CreateDIBSection(screenDc, &bitmapInfo, DIB_RGB_COLORS, &pixels, nullptr, 0);

    if (bitmap == nullptr || pixels == nullptr)
    {
        if (bitmap != nullptr)
        {
            ::DeleteObject(bitmap);
        }
        ::ReleaseDC(nullptr, screenDc);
        return nullptr;
    }

    HDC     memoryDc  = ::CreateCompatibleDC(screenDc);
    HBITMAP oldBitmap = static_cast<HBITMAP>(::SelectObject(memoryDc, bitmap));

    // 先画主图标（满幅）
    ::DrawIconEx(memoryDc, 0, 0, base, size, size, 0, nullptr, DI_NORMAL);

    // overlay 角标贴左下角（横坐标贴左、纵坐标贴下）。
    // 边长按主图标档位取：小图标/列表/详细信息(16) 16px，大图标/平铺(48) 32px；
    // 贴着角标资源原生尺寸（约 16/32）以内，避免放大拉伸模糊。
    int overlaySize = (size <= 16) ? 16 : 32;
    if (overlaySize > size)
    {
        overlaySize = size;
    }
    const int overlayX = 0;
    const int overlayY = size - overlaySize;
    ::DrawIconEx(memoryDc, overlayX, overlayY, overlay, overlaySize, overlaySize,
                 0, nullptr, DI_NORMAL);

    ::SelectObject(memoryDc, oldBitmap);
    ::DeleteDC(memoryDc);
    ::ReleaseDC(nullptr, screenDc);

    ICONINFO iconInfo = {};
    iconInfo.fIcon    = TRUE;
    iconInfo.hbmColor = bitmap;
    iconInfo.hbmMask  = ::CreateBitmap(size, size, 1, 1, nullptr);

    HICON result = ::CreateIconIndirect(&iconInfo);

    if (iconInfo.hbmMask != nullptr)
    {
        ::DeleteObject(iconInfo.hbmMask);
    }
    ::DeleteObject(bitmap);

    return result;
}

int IconCache::GetCompositeIconIndex(int baseIndex, HICON overlay, IconSize size)
{
    if (overlay == nullptr || baseIndex < 0)
    {
        return baseIndex;
    }

    HIMAGELIST targetList = TargetImageList(size);

    // 合成结果按档分册：16 小册、32/48 系统大册、96/128/256 自建各一册。
    // 各列表槽位编号互不相通，若共用一本会跨档同号撞键、复用别档的合成结果——
    // 这就是该 lnk 在 128 档串成别图、箭头错位的根因。
    std::map<std::pair<int, const void*>, int>* compCache = nullptr;
    if (size == IconSize::Small)
    {
        compCache = &m_overlayCompositeCache;
    }
    else if (size == IconSize::Extra96)
    {
        compCache = &m_comp96;
    }
    else if (size == IconSize::Extra128)
    {
        compCache = &m_comp128;
    }
    else if (size == IconSize::Extra256)
    {
        compCache = &m_comp256;
    }
    else
    {
        compCache = &m_largeOverlayCompositeCache;   // 32/48 系统列表
    }

    if (!m_initialized || targetList == nullptr)
    {
        return baseIndex;
    }

    const auto key = std::make_pair(baseIndex, static_cast<const void*>(overlay));
    auto cached = compCache->find(key);
    if (cached != compCache->end())
    {
        return cached->second;
    }

    int sizeX = SideOf(size);
    int sizeY = sizeX;
    ::ImageList_GetIconSize(targetList, &sizeX, &sizeY);

    // baseIndex 可能是系统原始索引，也可能是已追加进列表的淡化索引，
    // 统一从目标列表取图标。
    HICON baseIcon = ::ImageList_GetIcon(targetList, baseIndex, ILD_TRANSPARENT);

    if (baseIcon == nullptr)
    {
        return baseIndex;
    }

    HICON composite = CreateCompositeIcon(baseIcon, overlay, sizeX);
    ::DestroyIcon(baseIcon);

    if (composite == nullptr)
    {
        return baseIndex;
    }

    int newIndex = ::ImageList_ReplaceIcon(targetList, -1, composite);
    ::DestroyIcon(composite);

    if (newIndex < 0)
    {
        return baseIndex;
    }

    (*compCache)[key] = newIndex;
    return newIndex;
}

} // namespace shell
