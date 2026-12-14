// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/shell/IconDiskCache.cpp
//
// 「磁盘成品缓存」的实现：一个资产一个文件，读的时候逐字比对 key。
// 这里只做文件读写和清理，不碰界面、不碰图像列表。
// ============================================================================

#include "IconDiskCache.h"
#include "core/Logger.h"

#include <algorithm>
#include <cwctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

namespace shell
{

// 全局停写开关的定义（声明在头文件里）
std::atomic<bool> IconDiskCache::s_writesDisabled{false};

namespace
{

// 文件头固定 16 字节，格式见头文件注释
constexpr size_t kHeaderSize = 16;

// 边长上限：图标最大 256、缩略图最大 256，留出余量到 1024 防止坏文件把内存撑爆
constexpr int kMaxDimension = 1024;

// 像素数据上限（1024*1024*4 正好 4 MB，这里给 8 MB 余量）
constexpr size_t kMaxPixelBytes = 8u * 1024u * 1024u;

// 简易的文件句柄管家：出了作用域自动关，避免每条分支都手写 CloseHandle
struct ScopedHandle
{
    HANDLE value = INVALID_HANDLE_VALUE;

    ~ScopedHandle()
    {
        if (value != INVALID_HANDLE_VALUE)
        {
            ::CloseHandle(value);
        }
    }

    bool Valid() const { return value != INVALID_HANDLE_VALUE; }
};

// 老老实实读满指定字节（ReadFile 可能只读到一部分）
bool ReadAll(HANDLE file, void* buffer, size_t bytes)
{
    BYTE* cursor = static_cast<BYTE*>(buffer);
    size_t remain = bytes;

    while (remain > 0)
    {
        DWORD chunk = 0;
        if (!::ReadFile(file, cursor, static_cast<DWORD>(remain), &chunk, nullptr) || chunk == 0)
        {
            return false;
        }
        cursor += chunk;
        remain -= chunk;
    }
    return true;
}

// 老老实实写满指定字节
bool WriteAll(HANDLE file, const void* buffer, size_t bytes)
{
    const BYTE* cursor = static_cast<const BYTE*>(buffer);
    size_t remain = bytes;

    while (remain > 0)
    {
        DWORD chunk = 0;
        if (!::WriteFile(file, cursor, static_cast<DWORD>(remain), &chunk, nullptr) || chunk == 0)
        {
            return false;
        }
        cursor += chunk;
        remain -= chunk;
    }
    return true;
}

// 往字节数组里塞一个小端序的 16 位 / 32 位整数
void PutU16(std::vector<BYTE>& buffer, size_t offset, unsigned short value)
{
    buffer[offset]     = static_cast<BYTE>(value & 0xFF);
    buffer[offset + 1] = static_cast<BYTE>((value >> 8) & 0xFF);
}

void PutU32(std::vector<BYTE>& buffer, size_t offset, unsigned int value)
{
    buffer[offset]     = static_cast<BYTE>(value & 0xFF);
    buffer[offset + 1] = static_cast<BYTE>((value >> 8) & 0xFF);
    buffer[offset + 2] = static_cast<BYTE>((value >> 16) & 0xFF);
    buffer[offset + 3] = static_cast<BYTE>((value >> 24) & 0xFF);
}

unsigned short GetU16(const BYTE* data)
{
    return static_cast<unsigned short>(data[0] | (data[1] << 8));
}

unsigned int GetU32(const BYTE* data)
{
    return static_cast<unsigned int>(data[0]) |
           (static_cast<unsigned int>(data[1]) << 8) |
           (static_cast<unsigned int>(data[2]) << 16) |
           (static_cast<unsigned int>(data[3]) << 24);
}

// 把一段钥匙文本洗成合法的单段目录名 / 文件名：
// 小写、替换目录非法字符、去掉首尾点和空格、空值兜底 "-"、超长截断。
// 清洗后若两段文本撞名，仍由文件头完整钥匙逐字比对兜底，不会串图。
std::wstring SanitizeSegment(const std::wstring& input)
{
    std::wstring out;
    out.reserve(input.size());

    for (wchar_t ch : input)
    {
        const wchar_t lower = static_cast<wchar_t>(::towlower(ch));
        const bool illegal =
            lower == L'\\' || lower == L'/' || lower == L':' || lower == L'*' ||
            lower == L'?' || lower == L'"' || lower == L'<' || lower == L'>' ||
            lower == L'|' || static_cast<unsigned char>(lower) < 32;
        out.push_back(illegal ? L'_' : lower);
    }

    // Windows 会吞掉目录名结尾的点和空格，这里先去掉首尾，避免定位时对不上
    size_t start = 0;
    size_t end   = out.size();
    while (start < end && (out[start] == L'.' || out[start] == L' '))
    {
        ++start;
    }
    while (end > start && (out[end - 1] == L'.' || out[end - 1] == L' '))
    {
        --end;
    }
    out = out.substr(start, end - start);

    if (out.empty())
    {
        out = L"-";
    }
    if (out.size() > 100)
    {
        out.resize(100);
    }
    return out;
}

// 解析 ext| 共享钥匙，拆出 后缀(去点)、关联标识、档位数字；解析失败返回 false。
// 钥匙形如 ext|.pdf|96x96|v3|a=kwps.pdf.9
bool ParseExtKey(const std::wstring& key, std::wstring& ext,
                 std::wstring& tag, std::wstring& side)
{
    std::vector<std::wstring> parts;
    size_t start = 0;
    for (size_t i = 0; i <= key.size(); ++i)
    {
        if (i == key.size() || key[i] == L'|')
        {
            parts.push_back(key.substr(start, i - start));
            start = i + 1;
        }
    }

    if (parts.size() < 5 || parts[0] != L"ext")
    {
        return false;
    }

    // 后缀段：.pdf → pdf
    ext = parts[1];
    if (!ext.empty() && ext[0] == L'.')
    {
        ext.erase(0, 1);
    }
    if (ext.empty())
    {
        return false;
    }

    // 档位段：96x96 → 96
    const size_t xPos = parts[2].find(L'x');
    side = (xPos == std::wstring::npos) ? parts[2] : parts[2].substr(0, xPos);
    if (side.empty())
    {
        return false;
    }

    // 标识段：a=kwps.pdf.9 → kwps.pdf.9；读不到关联时钥匙里记的就是 "-"
    tag = parts[4];
    const std::wstring tagPrefix = L"a=";
    if (tag.compare(0, tagPrefix.size(), tagPrefix) == 0)
    {
        tag.erase(0, tagPrefix.size());
    }
    if (tag.empty())
    {
        tag = L"-";
    }
    return true;
}

// 回收删文件后留下的空壳目录：自底向上，只删真正为空的目录；非空目录
// RemoveDirectory 会失败，自然跳过。根目录本身不在枚举范围内，保留不动。
void RemoveEmptyDirectories(const std::wstring& root)
{
    std::error_code error;
    std::vector<std::filesystem::path> dirs;

    std::filesystem::recursive_directory_iterator iterator(
        root, std::filesystem::directory_options::skip_permission_denied, error);
    for (; !error && iterator != std::filesystem::recursive_directory_iterator(); iterator.increment(error))
    {
        if (error)
        {
            error.clear();
            continue;
        }
        std::error_code itemError;
        if (iterator->is_directory(itemError))
        {
            dirs.push_back(iterator->path());
        }
        itemError.clear();
    }

    // 路径深的先删：先清叶子层，再清它的父层
    std::sort(dirs.begin(), dirs.end(), [](const std::filesystem::path& left,
                                           const std::filesystem::path& right)
    {
        return left.wstring().size() > right.wstring().size();
    });

    for (const auto& dir : dirs)
    {
        std::error_code removeError;
        if (std::filesystem::is_empty(dir, removeError))
        {
            std::filesystem::remove(dir, removeError);
        }
    }
}

} // namespace

// ============================================================================
// 生命周期
// ============================================================================

IconDiskCache::~IconDiskCache()
{
    if (m_lockReady)
    {
        ::DeleteCriticalSection(&m_lock);
        m_lockReady = false;
    }
}

bool IconDiskCache::Initialize(const std::wstring& subDirName, long long budgetBytes)
{
    if (subDirName.empty())
    {
        return false;
    }

    // 用环境变量拿 LOCALAPPDATA：不需要 COM，也不会被漫游配置带偏
    wchar_t localAppData[MAX_PATH] = {};
    if (::GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) == 0)
    {
        Logger::Warn(L"图标磁盘缓存：取不到 LOCALAPPDATA，缓存层关闭");
        return false;
    }

    m_root = std::wstring(localAppData) + L"\\FileExplorer\\" + subDirName;

    // 目录不存在就建（含父级）
    std::error_code error;
    std::filesystem::create_directories(m_root, error);
    if (error)
    {
        Logger::Warn(L"图标磁盘缓存：建目录失败（" + m_root + L"），缓存层关闭");
        m_root.clear();
        return false;
    }

    m_budgetBytes = budgetBytes;

    ::InitializeCriticalSection(&m_lock);
    m_lockReady = true;

    Logger::Info(L"图标磁盘缓存已启用：" + m_root);
    return true;
}

// ============================================================================
// 路径与哈希
// ============================================================================

unsigned long long IconDiskCache::HashKey(const std::wstring& key)
{
    // FNV-1a 64：实现短、分布够用；只用来决定文件名，撞车由 key 全文比对兜底
    unsigned long long hash = 1469598103934665603ULL;
    const unsigned char* bytes = reinterpret_cast<const unsigned char*>(key.data());
    const size_t         count = key.size() * sizeof(wchar_t);

    for (size_t index = 0; index < count; ++index)
    {
        hash ^= bytes[index];
        hash *= 1099511628211ULL;
    }
    return hash;
}

unsigned int IconDiskCache::MaskStride(int width)
{
    return static_cast<unsigned int>(((width + 31) / 32) * 4);
}

std::wstring IconDiskCache::FilePath(Kind kind, const std::wstring& key) const
{
    // kind 已经由 m_root 的目录名区分（icons / thumbs），这里不用再进文件名
    (void)kind;

    // 扩展名共享类：按 后缀\程序标识\档位 直达目录，不做哈希；
    // 维度都在路径里，定位某套图标时不用开文件读钥匙。
    std::wstring ext;
    std::wstring tag;
    std::wstring side;
    if (key.compare(0, 4, L"ext|") == 0 && ParseExtKey(key, ext, tag, side))
    {
        return m_root + L"\\ext\\" + SanitizeSegment(ext) + L"\\" +
               SanitizeSegment(tag) + L"\\" + SanitizeSegment(side) + L".icn";
    }

    // 其余钥匙：先按类型收进各自一级目录，再对 key 做 64 位哈希两级分桶。
    //   file| → icons\file\<两位>\<哈希>.icn
    //   ns|   → icons\ns\<两位>\<哈希>.icn
    //   thumb| → thumbs\<扩展名>\<两位>\<哈希>.icn
    //     缩略图按扩展名分一级目录：同一后缀的图集中在一个文件夹里，
    //     要清某个后缀（比如 cdr）的缩略图，直接删 thumbs\cdr 整个目录就行。
    std::wstring group;
    if (key.compare(0, 5, L"file|") == 0)
    {
        group = L"file";
    }
    else if (key.compare(0, 3, L"ns|") == 0)
    {
        group = L"ns";
    }

    const unsigned long long hash = HashKey(key);
    wchar_t hex[17] = {};
    ::swprintf_s(hex, L"%016llx", hash);

    std::wstring name(hex);

    // 缩略图：从钥匙里把路径抠出来，取它的扩展名当目录名（不带点号）。
    // 路径里不会有 '|'（Windows 文件名禁用该字符），所以按第一个 '|' 截断即可。
    if (key.compare(0, 6, L"thumb|") == 0)
    {
        const size_t bar = key.find(L'|', 6);
        const std::wstring pathPart = key.substr(6, (bar == std::wstring::npos) ? std::wstring::npos
                                                                               : bar - 6);
        std::wstring thumbExt;
        const size_t dot   = pathPart.find_last_of(L'.');
        const size_t slash = pathPart.find_last_of(L"\\/");
        if (dot != std::wstring::npos && dot + 1 < pathPart.size() &&
            (slash == std::wstring::npos || dot > slash))
        {
            thumbExt = SanitizeSegment(pathPart.substr(dot + 1));
        }
        if (thumbExt.empty())
        {
            thumbExt = L"_noext";   // 没有扩展名的文件单独归一类，别散在根目录
        }
        return m_root + L"\\" + thumbExt + L"\\" + name.substr(0, 2) + L"\\" + name + L".icn";
    }

    const std::wstring base = group.empty() ? m_root : m_root + L"\\" + group;
    return base + L"\\" + name.substr(0, 2) + L"\\" + name + L".icn";
}

// ============================================================================
// 读
// ============================================================================

bool IconDiskCache::Load(Kind kind, const std::wstring& key, Entry& entry)
{
    entry = Entry{};

    if (m_root.empty() || key.empty())
    {
        return false;
    }

    const std::wstring path = FilePath(kind, key);

    // 同一个句柄同时申请"读"和"写属性"：读完顺手就能刷最后使用时间，省一次开文件
    ScopedHandle file;
    file.value = ::CreateFileW(path.c_str(),
                               GENERIC_READ | FILE_WRITE_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr,
                               OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                               nullptr);

    if (!file.Valid())
    {
        CountMiss();
        return false;
    }

    BYTE header[kHeaderSize] = {};
    if (!ReadAll(file.value, header, kHeaderSize))
    {
        CountMiss();
        ::DeleteFileW(path.c_str());    // 半截文件直接扔掉
        return false;
    }

    if (std::memcmp(header, "YIC1", 4) != 0 || header[4] != static_cast<BYTE>(kind))
    {
        CountMiss();
        ::DeleteFileW(path.c_str());    // 不是一个版本 / 不是这种类，扔掉
        return false;
    }

    const unsigned int keyChars = GetU32(header + 12);
    if (keyChars == 0 || keyChars > 32768)
    {
        CountMiss();
        ::DeleteFileW(path.c_str());
        return false;
    }

    std::wstring storedKey(keyChars, L'\0');
    if (!ReadAll(file.value, &storedKey[0], static_cast<size_t>(keyChars) * sizeof(wchar_t)))
    {
        CountMiss();
        ::DeleteFileW(path.c_str());
        return false;
    }

    // key 必须逐字相同：哈希撞车、或者文件被换过，都在这里拦下
    if (storedKey != key)
    {
        CountMiss();
        ::DeleteFileW(path.c_str());
        return false;
    }

    const BYTE  flags  = header[5];
    const int   width  = static_cast<int>(GetU16(header + 6));
    const int   height = static_cast<int>(GetU16(header + 8));

    // 负缓存：确定取不到，没有像素数据
    if ((flags & 0x01) != 0)
    {
        entry.width    = 0;
        entry.height   = 0;
        entry.negative = true;
        CountHit();
        return true;
    }

    if (width <= 0 || height <= 0 || width > kMaxDimension || height > kMaxDimension)
    {
        CountMiss();
        ::DeleteFileW(path.c_str());
        return false;
    }

    const size_t pixelBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    if (pixelBytes > kMaxPixelBytes)
    {
        CountMiss();
        ::DeleteFileW(path.c_str());
        return false;
    }

    entry.width  = width;
    entry.height = height;
    entry.pixels.resize(pixelBytes);

    if (!ReadAll(file.value, entry.pixels.data(), pixelBytes))
    {
        entry = Entry{};
        CountMiss();
        ::DeleteFileW(path.c_str());
        return false;
    }

    if ((flags & 0x02) != 0)
    {
        const size_t maskBytes = static_cast<size_t>(MaskStride(width)) * static_cast<size_t>(height);
        entry.mask.resize(maskBytes);
        if (!ReadAll(file.value, entry.mask.data(), maskBytes))
        {
            entry = Entry{};
            CountMiss();
            ::DeleteFileW(path.c_str());
            return false;
        }
    }

    CountHit();

    // 顺手记"最后使用"（同一 key 本进程只刷一次）
    if (m_lockReady)
    {
        bool needTouch = false;
        ::EnterCriticalSection(&m_lock);
        if (m_touched.find(key) == m_touched.end())
        {
            m_touched.insert(key);
            needTouch = true;
        }
        ::LeaveCriticalSection(&m_lock);

        if (needTouch)
        {
            FILETIME now = {};
            ::GetSystemTimeAsFileTime(&now);
            ::SetFileTime(file.value, nullptr, nullptr, &now);
        }
    }

    return true;
}

// ============================================================================
// 全局停写（只在「清除所有痕迹」时调用一次，见头文件说明）
// ============================================================================
void IconDiskCache::DisableAllWrites()
{
    s_writesDisabled.store(true);
}

// ============================================================================
// 写
// ============================================================================

bool IconDiskCache::Save(Kind kind, const std::wstring& key, const Entry& entry)
{
    // 「清除所有痕迹」按下后不再写：否则刚删掉的目录会被后台线程立刻写回来
    if (s_writesDisabled.load())
    {
        return false;
    }

    if (m_root.empty() || key.empty())
    {
        return false;
    }

    // 数据自检：宁可这次不存，也不写坏文件
    if (!entry.negative)
    {
        if (entry.width <= 0 || entry.height <= 0 ||
            entry.width > kMaxDimension || entry.height > kMaxDimension)
        {
            return false;
        }

        const size_t pixelBytes = static_cast<size_t>(entry.width) * static_cast<size_t>(entry.height) * 4u;
        if (entry.pixels.size() != pixelBytes)
        {
            return false;
        }

        if (!entry.mask.empty() &&
            entry.mask.size() != static_cast<size_t>(MaskStride(entry.width)) * static_cast<size_t>(entry.height))
        {
            return false;
        }
    }

    // 头部 + key + 像素 + 掩码，一次组装好再一次写盘
    std::vector<BYTE> buffer;
    buffer.resize(kHeaderSize);

    buffer[0] = 'Y';
    buffer[1] = 'I';
    buffer[2] = 'C';
    buffer[3] = '1';
    buffer[4] = static_cast<BYTE>(kind);

    BYTE flags = 0;
    if (entry.negative)          { flags |= 0x01; }
    if (!entry.mask.empty())     { flags |= 0x02; }
    buffer[5] = flags;

    PutU16(buffer, 6,  static_cast<unsigned short>(entry.negative ? 0 : entry.width));
    PutU16(buffer, 8,  static_cast<unsigned short>(entry.negative ? 0 : entry.height));
    PutU16(buffer, 10, 0);
    PutU32(buffer, 12, static_cast<unsigned int>(key.size()));

    const BYTE* keyBytes = reinterpret_cast<const BYTE*>(key.data());
    buffer.insert(buffer.end(), keyBytes, keyBytes + key.size() * sizeof(wchar_t));

    if (!entry.negative)
    {
        buffer.insert(buffer.end(), entry.pixels.begin(), entry.pixels.end());
        buffer.insert(buffer.end(), entry.mask.begin(), entry.mask.end());
    }

    // 先保证子目录存在
    const std::wstring path = FilePath(kind, key);
    const size_t slashPos = path.find_last_of(L'\\');
    if (slashPos != std::wstring::npos)
    {
        const std::wstring dir = path.substr(0, slashPos);
        std::error_code error;
        std::filesystem::create_directories(dir, error);
        if (error)
        {
            return false;
        }
    }

    // 临时文件写到同一目录，再改名替换：要么是旧内容，要么是完整新内容，不会出现半截
    const std::wstring tempPath = path + L".tmp" + std::to_wstring(::GetCurrentProcessId());

    ScopedHandle file;
    file.value = ::CreateFileW(tempPath.c_str(),
                               GENERIC_WRITE,
                               0,
                               nullptr,
                               CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL,
                               nullptr);
    if (!file.Valid())
    {
        return false;
    }

    if (!WriteAll(file.value, buffer.data(), buffer.size()))
    {
        ::CloseHandle(file.value);
        file.value = INVALID_HANDLE_VALUE;
        ::DeleteFileW(tempPath.c_str());
        return false;
    }

    ::CloseHandle(file.value);
    file.value = INVALID_HANDLE_VALUE;

    if (!::MoveFileExW(tempPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        ::DeleteFileW(tempPath.c_str());
        return false;
    }

    if (m_lockReady)
    {
        ::EnterCriticalSection(&m_lock);
        m_bytesApprox += static_cast<long long>(buffer.size());
        ::LeaveCriticalSection(&m_lock);
    }
    return true;
}

// ============================================================================
// 记"使用"（供内存命中时调用；磁盘读命中已经在 Load 里顺手刷了）
// ============================================================================

void IconDiskCache::Touch(Kind kind, const std::wstring& key)
{
    // 停写后也不再刷时间（文件马上就要被删了）
    if (s_writesDisabled.load())
    {
        return;
    }

    if (m_root.empty() || key.empty() || !m_lockReady)
    {
        return;
    }

    // 同一个 key 本进程只刷一次：反复开同一目录时不产生大量元数据写
    ::EnterCriticalSection(&m_lock);
    const bool already = (m_touched.find(key) != m_touched.end());
    if (!already)
    {
        m_touched.insert(key);
    }
    ::LeaveCriticalSection(&m_lock);

    if (already)
    {
        return;
    }

    ScopedHandle file;
    file.value = ::CreateFileW(FilePath(kind, key).c_str(),
                               FILE_WRITE_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr,
                               OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL,
                               nullptr);
    if (!file.Valid())
    {
        return;
    }

    FILETIME now = {};
    ::GetSystemTimeAsFileTime(&now);
    ::SetFileTime(file.value, nullptr, nullptr, &now);
}

// ============================================================================
// 统计与清理
// ============================================================================

long long IconDiskCache::ScanBytes()
{
    if (m_root.empty())
    {
        return 0;
    }

    long long total = 0;

    std::error_code error;
    std::filesystem::recursive_directory_iterator iterator(
        m_root, std::filesystem::directory_options::skip_permission_denied, error);

    for (; !error && iterator != std::filesystem::recursive_directory_iterator(); iterator.increment(error))
    {
        if (error)
        {
            error.clear();
            continue;
        }

        std::error_code itemError;
        if (iterator->is_regular_file(itemError) &&
            iterator->path().extension() == L".icn")
        {
            total += static_cast<long long>(iterator->file_size(itemError));
        }
        itemError.clear();
    }

    if (m_lockReady)
    {
        ::EnterCriticalSection(&m_lock);
        m_bytesApprox = total;
        ::LeaveCriticalSection(&m_lock);
    }
    return total;
}

void IconDiskCache::SweepIfOverBudget()
{
    if (m_root.empty() || m_budgetBytes <= 0)
    {
        return;
    }

    long long approximate = 0;
    if (m_lockReady)
    {
        ::EnterCriticalSection(&m_lock);
        approximate = m_bytesApprox;
        ::LeaveCriticalSection(&m_lock);
    }

    // 没超就先不扫：扫一次要读几千个文件属性
    if (approximate <= m_budgetBytes)
    {
        return;
    }

    long long total = ScanBytes();
    if (total <= m_budgetBytes)
    {
        return;
    }

    // 收集所有缓存文件，按"最后使用"从旧到新排
    struct CacheFile
    {
        long long    stamp = 0;
        long long    size  = 0;
        std::wstring path;
    };

    std::vector<CacheFile> files;

    std::error_code error;
    std::filesystem::recursive_directory_iterator iterator(
        m_root, std::filesystem::directory_options::skip_permission_denied, error);

    for (; !error && iterator != std::filesystem::recursive_directory_iterator(); iterator.increment(error))
    {
        if (error)
        {
            error.clear();
            continue;
        }

        std::error_code itemError;
        if (!iterator->is_regular_file(itemError) ||
            iterator->path().extension() != L".icn")
        {
            itemError.clear();
            continue;
        }

        CacheFile file;
        file.path  = iterator->path().wstring();
        file.size  = static_cast<long long>(iterator->file_size(itemError));
        file.stamp = static_cast<long long>(
            std::filesystem::last_write_time(iterator->path(), itemError).time_since_epoch().count());
        itemError.clear();

        files.push_back(std::move(file));
    }

    std::sort(files.begin(), files.end(), [](const CacheFile& left, const CacheFile& right)
    {
        return left.stamp < right.stamp;    // 越旧越靠前
    });

    // 删到预算的 80%，留下一点余量，避免过两天又触发
    const long long target = m_budgetBytes * 8 / 10;
    long long removedBytes = 0;
    int       removedCount = 0;

    for (const auto& file : files)
    {
        if (total <= target)
        {
            break;
        }
        if (::DeleteFileW(file.path.c_str()))
        {
            total -= file.size;
            removedBytes += file.size;
            ++removedCount;
        }
    }

    // 回收删空后留下的标识 / 后缀空目录，避免空壳堆积
    RemoveEmptyDirectories(m_root);

    if (m_lockReady)
    {
        ::EnterCriticalSection(&m_lock);
        m_bytesApprox = total;
        ::LeaveCriticalSection(&m_lock);
    }

    Logger::Info(L"图标磁盘缓存清理：删 " + std::to_wstring(removedCount) + L" 个文件，释放 " +
                 std::to_wstring(removedBytes / 1024) + L" KB，当前 " + std::to_wstring(total / 1024) + L" KB");
}

// ============================================================================
// 按目录前缀清负缓存
// ============================================================================

std::vector<std::wstring> IconDiskCache::ClearNegativeUnderPath(
    Kind kind, const std::wstring& dirPrefix)
{
    std::vector<std::wstring> removed;
    if (m_root.empty() || dirPrefix.empty())
    {
        return removed;
    }

    std::error_code error;
    std::filesystem::recursive_directory_iterator iterator(
        m_root, std::filesystem::directory_options::skip_permission_denied, error);

    for (; !error && iterator != std::filesystem::recursive_directory_iterator(); iterator.increment(error))
    {
        if (error)
        {
            error.clear();
            continue;
        }

        std::error_code itemError;
        if (!iterator->is_regular_file(itemError) ||
            iterator->path().extension() != L".icn")
        {
            itemError.clear();
            continue;
        }
        itemError.clear();

        const std::wstring filePath = iterator->path().wstring();

        ScopedHandle file;
        file.value = ::CreateFileW(filePath.c_str(),
                                   GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr,
                                   OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL,
                                   nullptr);
        if (!file.Valid())
        {
            continue;
        }

        BYTE header[kHeaderSize] = {};
        if (!ReadAll(file.value, header, kHeaderSize))
        {
            continue;
        }
        if (std::memcmp(header, "YIC1", 4) != 0 || header[4] != static_cast<BYTE>(kind))
        {
            continue;
        }
        // 只清负缓存条目；已成功的成品位图原样保留
        if ((header[5] & 0x01) == 0)
        {
            continue;
        }

        const unsigned int keyChars = GetU32(header + 12);
        if (keyChars == 0 || keyChars > 32768)
        {
            continue;
        }

        std::wstring storedKey(keyChars, L'\0');
        if (!ReadAll(file.value, &storedKey[0], static_cast<size_t>(keyChars) * sizeof(wchar_t)))
        {
            continue;
        }

        // key 形如 `<前缀>|<文件路径>|<大小>|<时间>|<边长>|v1`，取中间的路径段
        const size_t firstPipe  = storedKey.find(L'|');
        if (firstPipe == std::wstring::npos)
        {
            continue;
        }
        const size_t secondPipe = storedKey.find(L'|', firstPipe + 1);
        if (secondPipe == std::wstring::npos)
        {
            continue;
        }
        const std::wstring pathSegment =
            storedKey.substr(firstPipe + 1, secondPipe - firstPipe - 1);

        // 前缀比对：dirPrefix 已带尾部分隔符，不会误命中同名相邻目录
        if (pathSegment.compare(0, dirPrefix.size(), dirPrefix) != 0)
        {
            continue;
        }

        // Windows 上文件句柄开着不能删，先关掉再删
        ::CloseHandle(file.value);
        file.value = INVALID_HANDLE_VALUE;

        if (::DeleteFileW(filePath.c_str()))
        {
            removed.push_back(std::move(storedKey));
        }
    }

    return removed;
}

// ============================================================================
// 计数
// ============================================================================

void IconDiskCache::CountHit()
{
    if (!m_lockReady)
    {
        ++m_hits;
        return;
    }
    ::EnterCriticalSection(&m_lock);
    ++m_hits;
    ::LeaveCriticalSection(&m_lock);
}

void IconDiskCache::CountMiss()
{
    if (!m_lockReady)
    {
        ++m_misses;
        return;
    }
    ::EnterCriticalSection(&m_lock);
    ++m_misses;
    ::LeaveCriticalSection(&m_lock);
}

} // namespace shell
