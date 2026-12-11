// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/shell/ShellOperations.cpp
//
// IFileOperation 封装实现。
// ============================================================================

#include "ShellOperations.h"

#include <windows.h>
#include <shobjidl.h>       // IFileOperation / IShellItem / SHCreateShellItemArrayFromIDLists
#include <shobjidl_core.h>
#include <shlobj.h>         // SHParseDisplayName / SHCreateItemFromParsingName
#include <shlobj_core.h>    // FOF_ALLOWUNDO / FOF_NOCONFIRMATION 等标志位
#include <shellapi.h>

#include <wil/com.h>

#include <propsys.h>      // PSGetPropertyKeyFromName（读回收站项的原位置属性）
#pragma comment(lib, "propsys.lib")

#include <set>
#include <string>
#include <vector>
#include <cstring>
#include <chrono>
#include <mutex>

#include "core/Logger.h"   // 删除 / 撤销分段计时诊断日志
#include "core/PathUtil.h"   // MakeLongPath：包内解压路径可能超过 260

namespace
{

// ----------------------------------------------------------------------------
// 取路径所属卷的去重键：盘符路径取 "X:\"；UNC 路径取 "\\server\share"；
// 其余兜底整条路径。同一卷的多个文件归到同一个键，避免重复查回收站。
// ----------------------------------------------------------------------------
std::wstring VolumeKeyOf(const std::wstring& path)
{
    if (path.size() >= 3 && path[1] == L':' &&
        (path[2] == L'\\' || path[2] == L'/'))
    {
        return path.substr(0, 3);
    }

    if (path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\')
    {
        const size_t serverSep = path.find(L'\\', 2);
        if (serverSep != std::wstring::npos)
        {
            const size_t shareSep = path.find(L'\\', serverSep + 1);
            if (shareSep != std::wstring::npos)
            {
                return path.substr(0, shareSep);
            }
        }
    }

    return path;
}

// ----------------------------------------------------------------------------
// 取路径所属卷的规范根目录：盘符路径返回 "X:\"；UNC 路径返回 "\\server\share\"；
// 解析不出来返回空串。供 GetDriveTypeW / GetFileAttributesW 等按卷 API 使用。
// ----------------------------------------------------------------------------
std::wstring VolumeRootOf(const std::wstring& path)
{
    if (path.size() >= 3 && path[1] == L':' &&
        (path[2] == L'\\' || path[2] == L'/'))
    {
        return path.substr(0, 3);
    }

    if (path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\')
    {
        const size_t serverSep = path.find(L'\\', 2);
        if (serverSep != std::wstring::npos)
        {
            const size_t shareSep = path.find(L'\\', serverSep + 1);
            if (shareSep != std::wstring::npos)
            {
                std::wstring root = path.substr(0, shareSep);
                root.push_back(L'\\');
                return root;
            }
        }
    }

    return L"";
}

// ----------------------------------------------------------------------------
// 还原用：该路径所在的卷现在能不能用（U 盘拔了 / 网络盘断了 → 不能用）
//
// 只看卷根能不能读到属性，不深入路径（原目录本身不存在，不能拿它判断）。
// ----------------------------------------------------------------------------
bool IsRootAvailable(const std::wstring& root)
{
    if (root.empty())
    {
        return false;
    }

    const DWORD attr = ::GetFileAttributesW(root.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// ----------------------------------------------------------------------------
// 还原用：按完整路径把整条目录链建出来（原文件夹被删掉了，还原时得先把它建回来）
//
// 为什么逐级建：CreateDirectoryW 只会建最后一级，父级不在就失败；而删除时
// 父级也可能一起没了，所以要一级一级往上补。
//
// 超过 260 字符走 \\?\ 写法（复用公共的 pathutil::MakeLongPath）。
// 已经存在、或建成功，都返回 true；最后以「目标目录能不能访问」为准。
// ----------------------------------------------------------------------------
bool EnsureDirectoryChain(const std::wstring& dir)
{
    if (dir.empty())
    {
        return false;
    }

    const std::wstring longDir = pathutil::MakeLongPath(dir);

    // 已经在了就直接返回
    DWORD attr = ::GetFileAttributesW(longDir.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0)
    {
        return true;
    }

    // 逐级建：遇到每个分隔符就把前面的部分尝试建一次。
    // 对 \\?\C: 这种半截路径建目录会失败，忽略即可，最后统一校验目标目录。
    for (size_t i = 1; i < longDir.size(); ++i)
    {
        if (longDir[i] != L'\\' && longDir[i] != L'/')
        {
            continue;
        }

        // 盘符后面那个分隔符（"C:\"）不用建
        if (i == 2 && longDir.size() > 1 && longDir[1] == L':')
        {
            continue;
        }

        const std::wstring part = longDir.substr(0, i);
        ::CreateDirectoryW(part.c_str(), nullptr);   // 已存在会返回 ERROR_ALREADY_EXISTS，忽略
    }

    ::CreateDirectoryW(longDir.c_str(), nullptr);

    attr = ::GetFileAttributesW(longDir.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// 读注册表 DWORD；键或值不存在、类型不符时返回默认值。只读本地配置，不遍历回收站。
DWORD ReadRegDword(HKEY root, const std::wstring& subKey, const wchar_t* valueName, DWORD def)
{
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subKey.c_str(), 0, KEY_READ, &hkey) != ERROR_SUCCESS)
    {
        return def;
    }

    DWORD type = 0;
    DWORD data = 0;
    DWORD size = sizeof(data);
    const LONG rc = ::RegQueryValueExW(hkey, valueName, nullptr, &type,
                                       reinterpret_cast<LPBYTE>(&data), &size);
    ::RegCloseKey(hkey);

    if (rc == ERROR_SUCCESS && type == REG_DWORD)
    {
        return data;
    }
    return def;
}

// 全局策略是否禁用回收站（NoRecycleFiles=1 时删除不进回收站）。HKLM 机器策略、HKCU 用户策略都查。
bool GlobalRecycleDisabled()
{
    const std::wstring subKey =
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer";
    return ReadRegDword(HKEY_LOCAL_MACHINE, subKey, L"NoRecycleFiles", 0) == 1 ||
           ReadRegDword(HKEY_CURRENT_USER,  subKey, L"NoRecycleFiles", 0) == 1;
}

// 该卷是否被单独设为「不移动到回收站」（BitBucket\Volume\{卷GUID}\NukeOnDelete=1）。
// 取不到卷名或未配置时按未禁用处理；网络盘在类型判断那一步已被排除，不会走到这里。
bool VolumeNukeOnDelete(const std::wstring& root)
{
    wchar_t volumeName[MAX_PATH] = {0};
    if (!::GetVolumeNameForVolumeMountPointW(root.c_str(), volumeName, MAX_PATH))
    {
        return false;
    }

    // volumeName 形如 "\\?\Volume{7a084900-....}\"，提取中间的 {GUID}
    const std::wstring vn(volumeName);
    const size_t lb = vn.find(L'{');
    const size_t rb = vn.find(L'}');
    if (lb == std::wstring::npos || rb == std::wstring::npos || rb < lb)
    {
        return false;
    }
    const std::wstring guid = vn.substr(lb, rb - lb + 1);

    const std::wstring subKey =
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\BitBucket\\Volume\\" + guid;
    return ReadRegDword(HKEY_CURRENT_USER, subKey, L"NukeOnDelete", 0) == 1;
}

// ----------------------------------------------------------------------------
// 取路径的父目录
// 例：C:\a\b  →  C:\a
//     C:\a    →  C:\
// ----------------------------------------------------------------------------
std::wstring ParentDirectoryOf(const std::wstring& path)
{
    std::wstring trimmed = path;

    // 先去掉末尾多余的反斜杠（但保留 "C:\" 这种盘符根）
    while (trimmed.size() > 3 && (trimmed.back() == L'\\' || trimmed.back() == L'/'))
    {
        trimmed.pop_back();
    }

    size_t lastSeparator = trimmed.find_last_of(L"\\/");
    if (lastSeparator == std::wstring::npos)
    {
        return L"";
    }
    if (lastSeparator <= 2)
    {
        return trimmed.substr(0, 3);   // 盘符根
    }
    return trimmed.substr(0, lastSeparator);
}

// ----------------------------------------------------------------------------
// 两个目录是否同一个（忽略大小写和末尾反斜杠）
// ----------------------------------------------------------------------------
bool IsSameDirectory(const std::wstring& left, const std::wstring& right)
{
    std::wstring a = left;
    std::wstring b = right;

    while (a.size() > 3 && (a.back() == L'\\' || a.back() == L'/'))
    {
        a.pop_back();
    }
    while (b.size() > 3 && (b.back() == L'\\' || b.back() == L'/'))
    {
        b.pop_back();
    }

    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

// ----------------------------------------------------------------------------
// 这批来源是不是全都在目标目录里（也就是「在同一目录里复制」）
// ----------------------------------------------------------------------------
bool AllSourcesInTargetDirectory(const std::vector<std::wstring>& sourcePaths,
                                 const std::wstring& targetDirectory)
{
    if (sourcePaths.empty())
    {
        return false;
    }

    for (const std::wstring& path : sourcePaths)
    {
        if (!IsSameDirectory(ParentDirectoryOf(path), targetDirectory))
        {
            return false;
        }
    }
    return true;
}

// ----------------------------------------------------------------------------
// 取路径最后一段的名字（文件名或文件夹名）
// ----------------------------------------------------------------------------
std::wstring FileNameOf(const std::wstring& path)
{
    std::wstring trimmed = path;
    while (trimmed.size() > 3 && (trimmed.back() == L'\\' || trimmed.back() == L'/'))
    {
        trimmed.pop_back();
    }

    size_t lastSeparator = trimmed.find_last_of(L"\\/");
    if (lastSeparator == std::wstring::npos)
    {
        return trimmed;
    }
    return trimmed.substr(lastSeparator + 1);
}

// ----------------------------------------------------------------------------
// 生成副本名字：和资源管理器一致
//   文件夹 a      →  a - 副本
//   文件 fe.txt   →  fe - 副本.txt
// 如果已经存在同名副本，就继续加序号 "a - 副本 (2)"
// ----------------------------------------------------------------------------
std::wstring MakeCopyName(const std::wstring& directory,
                          const std::wstring& sourcePath,
                          bool isFolder)
{
    std::wstring fileName = FileNameOf(sourcePath);

    std::wstring baseName = fileName;
    std::wstring extension;

    if (!isFolder)
    {
        size_t lastDot = fileName.find_last_of(L'.');
        // 点在开头（如 ".gitignore"）或者没有点，就不拆扩展名
        if (lastDot != std::wstring::npos && lastDot > 0)
        {
            baseName  = fileName.substr(0, lastDot);
            extension = fileName.substr(lastDot);
        }
    }

    std::wstring directoryWithSlash = directory;
    if (!directoryWithSlash.empty() &&
        (directoryWithSlash.back() != L'\\' && directoryWithSlash.back() != L'/'))
    {
        directoryWithSlash += L'\\';
    }

    for (int index = 1; index <= 1000; ++index)
    {
        std::wstring candidate;
        if (index == 1)
        {
            candidate = baseName + L" - 副本" + extension;
        }
        else
        {
            candidate = baseName + L" - 副本 (" + std::to_wstring(index) + L")" + extension;
        }

        std::wstring fullPath = directoryWithSlash + candidate;
        if (::GetFileAttributesW(fullPath.c_str()) == INVALID_FILE_ATTRIBUTES)
        {
            return candidate;
        }
    }

    return baseName + L" - 副本" + extension;
}

// ----------------------------------------------------------------------------
// 把一批完整路径转成 IShellItemArray
// （IFileOperation 的所有批量操作都要这个类型，才能一次弹一个进度框）
// ----------------------------------------------------------------------------
HRESULT CreateItemArray(const std::vector<std::wstring>& paths, IShellItemArray** result)
{
    *result = nullptr;

    if (paths.empty())
    {
        return E_INVALIDARG;
    }

    // 用「只读 PIDL」保存，正好匹配 SHCreateShellItemArrayFromIDLists 的参数类型
    std::vector<LPCITEMIDLIST> pidls;
    pidls.reserve(paths.size());

    HRESULT hr = S_OK;

    for (const std::wstring& path : paths)
    {
        PIDLIST_ABSOLUTE pidl = nullptr;
        hr = ::SHParseDisplayName(path.c_str(), nullptr, &pidl, 0, nullptr);
        if (FAILED(hr))
        {
            break;
        }
        pidls.push_back(pidl);
    }

    if (SUCCEEDED(hr))
    {
        hr = ::SHCreateShellItemArrayFromIDLists(
            static_cast<UINT>(pidls.size()),
            pidls.data(),
            result);
    }

    // 不管成功失败都要释放 PIDL
    for (LPCITEMIDLIST pidl : pidls)
    {
        ::CoTaskMemFree(const_cast<PIDLIST_ABSOLUTE>(pidl));
    }

    return hr;
}

// ----------------------------------------------------------------------------
// 把一批绝对 PIDL 字节转成 IShellItemArray（回收站等虚拟项内部粘贴用）
// ----------------------------------------------------------------------------
HRESULT CreateItemArrayFromPidls(const std::vector<std::vector<unsigned char>>& pidlBytes,
                                 IShellItemArray** result)
{
    *result = nullptr;

    if (pidlBytes.empty())
    {
        return E_INVALIDARG;
    }

    std::vector<PIDLIST_ABSOLUTE> owned;
    std::vector<LPCITEMIDLIST>     refs;
    owned.reserve(pidlBytes.size());
    refs.reserve(pidlBytes.size());

    HRESULT hr = S_OK;

    for (const auto& bytes : pidlBytes)
    {
        if (bytes.size() < sizeof(USHORT) * 2)
        {
            hr = E_INVALIDARG;
            break;
        }

        PIDLIST_ABSOLUTE abs = static_cast<PIDLIST_ABSOLUTE>(::CoTaskMemAlloc(bytes.size()));
        if (abs == nullptr)
        {
            hr = E_OUTOFMEMORY;
            break;
        }
        std::memcpy(abs, bytes.data(), bytes.size());
        owned.push_back(abs);
        refs.push_back(abs);
    }

    if (SUCCEEDED(hr))
    {
        hr = ::SHCreateShellItemArrayFromIDLists(
            static_cast<UINT>(refs.size()), refs.data(), result);
    }

    for (PIDLIST_ABSOLUTE pidl : owned)
    {
        ::CoTaskMemFree(pidl);
    }

    return hr;
}

// ----------------------------------------------------------------------------
// 创建 IFileOperation 实例，设置标志和父窗口
//
// 【为什么要 SetOwnerWindow】
//   不设置的话，系统的进度框/确认框没有归属窗口，可能显示在奇怪的位置，
//   甚至"看不见但一直等用户点"，导致操作永远不结束。
// ----------------------------------------------------------------------------
HRESULT CreateFileOperation(wil::com_ptr<IFileOperation>& operation, DWORD flags, HWND owner)
{
    HRESULT hr = ::CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL,
                                    IID_PPV_ARGS(operation.put()));
    if (FAILED(hr))
    {
        return hr;
    }

    if (owner != nullptr)
    {
        operation->SetOwnerWindow(owner);
    }

    return operation->SetOperationFlags(flags);
}

// ----------------------------------------------------------------------------
// 逐项完成口径：判断某项是否真正完成
//
// 跳过 / 重试 / 未处理 / 排队待处理这些"看着是成功码"的状态不算完成；
// 目标项已经不在（链接目标本批先被删了）算完成，避免重复报错。
// 口径对照资源管理器与 Arke 的 finished()：只把可落地的成功算完成。
// ----------------------------------------------------------------------------
bool ItemFinished(HRESULT hr)
{
    // 项已不存在：算完成（和资源管理器口径一致）
    if (hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
        hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND))
    {
        return true;
    }
    if (FAILED(hr))
    {
        return false;
    }
    switch (hr)
    {
    case COPYENGINE_S_USER_IGNORED: // 用户在冲突框点了"跳过"
    case COPYENGINE_S_USER_RETRY:   // 提示重试，还没成
    case COPYENGINE_S_NOT_HANDLED:  // 引擎没处理这项
    case COPYENGINE_S_PENDING:      // 排队待处理
        return false;
    default:
        return true;
    }
}

// 从 IShellItem 取文件系统路径；取不到（虚拟项）兜底取解析名；都没有返回空串
std::wstring ItemPathOf(IShellItem* item)
{
    if (item == nullptr)
    {
        return L"";
    }
    PWSTR psz = nullptr;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz != nullptr)
    {
        std::wstring path(psz);
        ::CoTaskMemFree(psz);
        return path;
    }
    if (psz != nullptr)
    {
        ::CoTaskMemFree(psz);
    }
    if (SUCCEEDED(item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &psz)) && psz != nullptr)
    {
        std::wstring path(psz);
        ::CoTaskMemFree(psz);
        return path;
    }
    if (psz != nullptr)
    {
        ::CoTaskMemFree(psz);
    }
    return L"";
}

// ----------------------------------------------------------------------------
// 手写 IFileOperationProgressSink：在 Post*Item 回调里逐项采集结果。
//
// 回调由后台 STA 线程串行触发；这里仍加一把锁，防极端情况下的并发写。
// 引用计数照 MenuInventory / ShellDragDrop 里既有 COM 对象的写法，用原子加减。
// ----------------------------------------------------------------------------
class OperationSink : public IFileOperationProgressSink
{
public:
    explicit OperationSink(shellops::OpResult* result) : m_result(result), m_ref(1) {}

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (ppv == nullptr) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IFileOperationProgressSink)
        {
            *ppv = static_cast<IFileOperationProgressSink*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return ::InterlockedIncrement(&m_ref);
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG ref = ::InterlockedDecrement(&m_ref);
        if (ref == 0) delete this;
        return ref;
    }

    // 生命周期 / 进度：不关心，直接放行
    HRESULT STDMETHODCALLTYPE StartOperations() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResetTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PauseTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResumeTimer() override { return S_OK; }

    // Pre*：不关心
    HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }

    // Post*：采集源项路径与该项返回码，按完成口径记进结果
    HRESULT STDMETHODCALLTYPE PostRenameItem(DWORD, IShellItem* psiItem, LPCWSTR,
                                              HRESULT hr, IShellItem*) override
    { Record(psiItem, hr); return S_OK; }

    HRESULT STDMETHODCALLTYPE PostMoveItem(DWORD, IShellItem* psiItem, IShellItem*, LPCWSTR,
                                           HRESULT hr, IShellItem*) override
    { Record(psiItem, hr); return S_OK; }

    HRESULT STDMETHODCALLTYPE PostCopyItem(DWORD, IShellItem* psiItem, IShellItem*, LPCWSTR,
                                           HRESULT hr, IShellItem*) override
    { Record(psiItem, hr); return S_OK; }

    HRESULT STDMETHODCALLTYPE PostDeleteItem(DWORD, IShellItem* psiItem,
                                             HRESULT hr, IShellItem*) override
    { Record(psiItem, hr); return S_OK; }

    HRESULT STDMETHODCALLTYPE PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD,
                                           HRESULT, IShellItem*) override
    { return S_OK; }

private:
    void Record(IShellItem* psiItem, HRESULT hr)
    {
        if (m_result == nullptr) return;

        shellops::ItemOpResult rec;
        rec.path = ItemPathOf(psiItem);
        rec.hr = hr;
        rec.finished = ItemFinished(hr);

        std::lock_guard<std::mutex> lock(m_mutex);
        m_result->items.push_back(std::move(rec));
    }

    shellops::OpResult* m_result;
    std::mutex          m_mutex;
    long                m_ref;
};

// 挂上进度回调；result 为空则不挂。cookie 出参，结束后交给 CompleteOperation 解绑。
void AttachSink(IFileOperation* operation, shellops::OpResult* result,
                wil::com_ptr<OperationSink>& sink, DWORD& cookie)
{
    cookie = 0;
    if (result == nullptr)
    {
        return;
    }
    sink = wil::com_ptr<OperationSink>(new OperationSink(result));
    operation->Advise(sink.get(), &cookie);
}

// PerformOperations 结束后：回填整批返回码、是否被中止，解绑进度回调。
void CompleteOperation(IFileOperation* operation, shellops::OpResult* result,
                       HRESULT hr, DWORD cookie)
{
    if (result == nullptr)
    {
        return;
    }
    result->hr = hr;

    BOOL aborted = FALSE;
    if (SUCCEEDED(operation->GetAnyOperationsAborted(&aborted)))
    {
        result->aborted = aborted != FALSE;
    }

    if (cookie != 0)
    {
        operation->Unadvise(cookie);
    }
}

} // namespace

namespace shellops
{

// ============================================================================
// 复制
// ============================================================================
HRESULT CopyItems(const std::vector<std::wstring>& sourcePaths,
                  const std::wstring& targetDirectory,
                  HWND owner,
                  std::vector<std::wstring>* outCopiedPaths,
                  shellops::OpResult* result)
{
    // 分段计时：定位大批量复制卡在「建操作 / 解析目标 / 打包准备 / 登记 / Perform」哪一段
    const auto tEnter = std::chrono::steady_clock::now();
    auto copyElapsed = [](const std::chrono::steady_clock::time_point& a,
                          const std::chrono::steady_clock::time_point& b)
    {
        return std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count());
    };

    wil::com_ptr<IFileOperation> operation;
    HRESULT hr = CreateFileOperation(operation, FOF_ALLOWUNDO, owner);
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tCreate = std::chrono::steady_clock::now();

    // 挂上逐项结果回调（不需要结果时不挂）
    wil::com_ptr<OperationSink> sink;
    DWORD sinkCookie = 0;
    AttachSink(operation.get(), result, sink, sinkCookie);

    wil::com_ptr<IShellItem> target;
    hr = ::SHCreateItemFromParsingName(targetDirectory.c_str(), nullptr,
                                       IID_PPV_ARGS(target.put()));
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tTarget = std::chrono::steady_clock::now();

    // ------------------------------------------------------------------
    // 情况一：在同一目录里复制（Ctrl+C 之后 Ctrl+V 没有换目录）
    //
    // 这种时候如果直接 CopyItems 到同目录，系统会弹
    // 「目标文件夹和源文件夹相同」，要用户先点一下才能继续。
    // 资源管理器不会弹——它是直接生成「xxx - 副本」。
    // 所以我们自己算好新名字，用 CopyItem(..., 新名字) 逐个复制。
    // ------------------------------------------------------------------
    if (AllSourcesInTargetDirectory(sourcePaths, targetDirectory))
    {
        for (const std::wstring& sourcePath : sourcePaths)
        {
            wil::com_ptr<IShellItem> item;
            hr = ::SHCreateItemFromParsingName(sourcePath.c_str(), nullptr,
                                               IID_PPV_ARGS(item.put()));
            if (FAILED(hr))
            {
                return hr;
            }

            DWORD attributes = ::GetFileAttributesW(sourcePath.c_str());
            bool isFolder = (attributes != INVALID_FILE_ATTRIBUTES) &&
                            ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0);

            std::wstring newName = MakeCopyName(targetDirectory, sourcePath, isFolder);

            // 把真实副本完整路径带回给撤销记录：同目录复制会自动加「 - 副本」后缀，
            // 撤销时必须按这个名字删，拿原名拼会误删到原版。
            if (outCopiedPaths != nullptr)
            {
                std::wstring dir = targetDirectory;
                if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/')
                {
                    dir += L'\\';
                }
                outCopiedPaths->push_back(dir + newName);
            }

            // 第 4 个参数是进度回调接口，不需要就传 nullptr
            hr = operation->CopyItem(item.get(), target.get(), newName.c_str(), nullptr);
            if (FAILED(hr))
            {
                return hr;
            }
        }
        const auto tRegister = std::chrono::steady_clock::now();

        hr = operation->PerformOperations();
        CompleteOperation(operation.get(), result, hr, sinkCookie);
        const auto tDone = std::chrono::steady_clock::now();

        Logger::Info(L"[复制计时] 同目录 " + std::to_wstring(sourcePaths.size()) +
                     L" 项 建操作=" + copyElapsed(tEnter, tCreate) +
                     L"ms 解析目标=" + copyElapsed(tCreate, tTarget) +
                     L"ms 逐项准备登记=" + copyElapsed(tTarget, tRegister) +
                     L"ms Perform=" + copyElapsed(tRegister, tDone) +
                     L"ms 总=" + copyElapsed(tEnter, tDone) + L"ms");
        return hr;
    }

    // ------------------------------------------------------------------
    // 情况二：普通的复制到别的目录，批量做（一个进度框搞定）
    // ------------------------------------------------------------------
    wil::com_ptr<IShellItemArray> items;
    hr = CreateItemArray(sourcePaths, items.put());
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tArray = std::chrono::steady_clock::now();

    hr = operation->CopyItems(items.get(), target.get());
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tRegister = std::chrono::steady_clock::now();

    hr = operation->PerformOperations();
    CompleteOperation(operation.get(), result, hr, sinkCookie);
    const auto tDone = std::chrono::steady_clock::now();

    Logger::Info(L"[复制计时] 跨目录 " + std::to_wstring(sourcePaths.size()) +
                 L" 项 建操作=" + copyElapsed(tEnter, tCreate) +
                 L"ms 解析目标=" + copyElapsed(tCreate, tTarget) +
                 L"ms 打包项=" + copyElapsed(tTarget, tArray) +
                 L"ms 登记=" + copyElapsed(tArray, tRegister) +
                 L"ms Perform=" + copyElapsed(tRegister, tDone) +
                 L"ms 总=" + copyElapsed(tEnter, tDone) + L"ms");
    return hr;
}

// ============================================================================
// 移动（剪切粘贴）
// ============================================================================
HRESULT MoveItems(const std::vector<std::wstring>& sourcePaths,
                  const std::wstring& targetDirectory,
                  HWND owner,
                  shellops::OpResult* result)
{
    // 分段计时：定位大批量移动卡在「建操作 / 打包项 / 解析目标 / 登记 / Perform」哪一段
    const auto tEnter = std::chrono::steady_clock::now();
    auto moveElapsed = [](const std::chrono::steady_clock::time_point& a,
                          const std::chrono::steady_clock::time_point& b)
    {
        return std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count());
    };

    wil::com_ptr<IFileOperation> operation;
    HRESULT hr = CreateFileOperation(operation, FOF_ALLOWUNDO, owner);
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tCreate = std::chrono::steady_clock::now();

    // 挂上逐项结果回调（不需要结果时不挂）
    wil::com_ptr<OperationSink> sink;
    DWORD sinkCookie = 0;
    AttachSink(operation.get(), result, sink, sinkCookie);

    wil::com_ptr<IShellItemArray> items;
    hr = CreateItemArray(sourcePaths, items.put());
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tArray = std::chrono::steady_clock::now();

    wil::com_ptr<IShellItem> target;
    hr = ::SHCreateItemFromParsingName(targetDirectory.c_str(), nullptr,
                                       IID_PPV_ARGS(target.put()));
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tTarget = std::chrono::steady_clock::now();

    hr = operation->MoveItems(items.get(), target.get());
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tRegister = std::chrono::steady_clock::now();

    hr = operation->PerformOperations();
    CompleteOperation(operation.get(), result, hr, sinkCookie);
    const auto tDone = std::chrono::steady_clock::now();

    Logger::Info(L"[移动计时] " + std::to_wstring(sourcePaths.size()) +
                 L" 项 建操作=" + moveElapsed(tEnter, tCreate) +
                 L"ms 打包项=" + moveElapsed(tCreate, tArray) +
                 L"ms 解析目标=" + moveElapsed(tArray, tTarget) +
                 L"ms 登记=" + moveElapsed(tTarget, tRegister) +
                 L"ms Perform=" + moveElapsed(tRegister, tDone) +
                 L"ms 总=" + moveElapsed(tEnter, tDone) + L"ms");
    return hr;
}

// ============================================================================
// 按 PIDL 复制（回收站等虚拟项内部粘贴）
// ============================================================================
HRESULT CopyItemsByPidls(const std::vector<std::vector<unsigned char>>& pidlBytes,
                         const std::wstring& targetDirectory,
                         HWND owner,
                         std::vector<std::wstring>* /*outCopiedPaths*/)
{
    // 分段计时：定位大批量复制卡在「建操作 / 解析目标 / 打包项 / 登记 / Perform」哪一段
    const auto tEnter = std::chrono::steady_clock::now();
    auto copyPidlElapsed = [](const std::chrono::steady_clock::time_point& a,
                              const std::chrono::steady_clock::time_point& b)
    {
        return std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count());
    };

    wil::com_ptr<IFileOperation> operation;
    HRESULT hr = CreateFileOperation(operation, FOF_ALLOWUNDO, owner);
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tCreate = std::chrono::steady_clock::now();

    wil::com_ptr<IShellItem> target;
    hr = ::SHCreateItemFromParsingName(targetDirectory.c_str(), nullptr,
                                       IID_PPV_ARGS(target.put()));
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tTarget = std::chrono::steady_clock::now();

    wil::com_ptr<IShellItemArray> items;
    hr = CreateItemArrayFromPidls(pidlBytes, items.put());
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tArray = std::chrono::steady_clock::now();

    hr = operation->CopyItems(items.get(), target.get());
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tRegister = std::chrono::steady_clock::now();

    HRESULT performHr = operation->PerformOperations();
    const auto tDone = std::chrono::steady_clock::now();

    Logger::Info(L"[复制计时] PIDL " + std::to_wstring(pidlBytes.size()) +
                 L" 项 建操作=" + copyPidlElapsed(tEnter, tCreate) +
                 L"ms 解析目标=" + copyPidlElapsed(tCreate, tTarget) +
                 L"ms 打包项=" + copyPidlElapsed(tTarget, tArray) +
                 L"ms 登记=" + copyPidlElapsed(tArray, tRegister) +
                 L"ms Perform=" + copyPidlElapsed(tRegister, tDone) +
                 L"ms 总=" + copyPidlElapsed(tEnter, tDone) + L"ms");
    return performHr;
}

// ============================================================================
// 按 PIDL 移动（回收站等虚拟项内部剪切粘贴）
// ============================================================================
HRESULT MoveItemsByPidls(const std::vector<std::vector<unsigned char>>& pidlBytes,
                         const std::wstring& targetDirectory,
                         HWND owner)
{
    // 分段计时：定位大批量移动卡在「建操作 / 解析目标 / 打包项 / 登记 / Perform」哪一段
    const auto tEnter = std::chrono::steady_clock::now();
    auto movePidlElapsed = [](const std::chrono::steady_clock::time_point& a,
                              const std::chrono::steady_clock::time_point& b)
    {
        return std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count());
    };

    wil::com_ptr<IFileOperation> operation;
    HRESULT hr = CreateFileOperation(operation, FOF_ALLOWUNDO, owner);
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tCreate = std::chrono::steady_clock::now();

    wil::com_ptr<IShellItem> target;
    hr = ::SHCreateItemFromParsingName(targetDirectory.c_str(), nullptr,
                                       IID_PPV_ARGS(target.put()));
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tTarget = std::chrono::steady_clock::now();

    wil::com_ptr<IShellItemArray> items;
    hr = CreateItemArrayFromPidls(pidlBytes, items.put());
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tArray = std::chrono::steady_clock::now();

    hr = operation->MoveItems(items.get(), target.get());
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tRegister = std::chrono::steady_clock::now();

    HRESULT performHr = operation->PerformOperations();
    const auto tDone = std::chrono::steady_clock::now();

    Logger::Info(L"[移动计时] PIDL " + std::to_wstring(pidlBytes.size()) +
                 L" 项 建操作=" + movePidlElapsed(tEnter, tCreate) +
                 L"ms 解析目标=" + movePidlElapsed(tCreate, tTarget) +
                 L"ms 打包项=" + movePidlElapsed(tTarget, tArray) +
                 L"ms 登记=" + movePidlElapsed(tArray, tRegister) +
                 L"ms Perform=" + movePidlElapsed(tRegister, tDone) +
                 L"ms 总=" + movePidlElapsed(tEnter, tDone) + L"ms");
    return performHr;
}

// ============================================================================
// 删除（进回收站）
// ============================================================================

// 判断路径所在卷是否提供回收站（删除后能否从回收站捡回）。
//
// 以前用 SHQueryRecycleBinW 的成功/失败来判断，但那个 API 的本职是统计回收站
// 大小和项数，内部要遍历整个回收站；回收站条目多时单次查询就要几秒甚至上百秒，
// 在界面主线程直接卡住。这里改成只看静态特征，全部是本地卷信息 / 注册表读取，
// 不遍历回收站：
//   1) 卷类型必须是本地固定硬盘（DRIVE_FIXED）；网络盘、光盘、RAM 盘、
//      可移动盘（U 盘/SD 卡）、未知类型一律保守判为不支持；
//   2) 卷根下存在回收站目录 $Recycle.Bin（隐藏/系统属性不影响属性读取）；
//   3) 全局策略没有禁用回收站（NoRecycleFiles）；
//   4) 该卷没有被单独设为「不移动到回收站」（NukeOnDelete）。
// 任一条件不满足即判不支持：删之前放开系统确认框、不记撤销，避免出现
// 「界面提示能撤销、实际已被永久删除」的误导。
bool SupportsRecycleBin(const std::wstring& path)
{
    const std::wstring root = VolumeRootOf(path);
    if (root.empty())
    {
        return false;
    }

    // 1) 卷类型：只认本地固定硬盘
    const UINT driveType = ::GetDriveTypeW(root.c_str());
    if (driveType != DRIVE_FIXED)
    {
        return false;
    }

    // 2) 卷根存在回收站目录
    const std::wstring binPath = root + L"$Recycle.Bin";
    const DWORD attr = ::GetFileAttributesW(binPath.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        return false;
    }

    // 3) 全局策略禁用回收站
    if (GlobalRecycleDisabled())
    {
        return false;
    }

    // 4) 该卷被单独设为不进回收站
    if (VolumeNukeOnDelete(root))
    {
        return false;
    }

    return true;
}

bool HasUnsupportedRecycleBinVolume(const std::vector<std::wstring>& paths)
{
    // 先按卷键去重，同一卷只问一次；只要有一个卷不支持回收站就算不支持。
    std::set<std::wstring> volumes;
    for (const std::wstring& path : paths)
    {
        volumes.insert(VolumeKeyOf(path));
    }

    for (const std::wstring& volume : volumes)
    {
        if (!SupportsRecycleBin(volume))
        {
            return true;
        }
    }

    return false;
}

HRESULT DeleteItems(const std::vector<std::wstring>& paths, HWND owner,
                    shellops::OpResult* result)
{
    const auto t0 = std::chrono::steady_clock::now();
    wil::com_ptr<IFileOperation> operation;

    // 这批路径里是否有落在「不支持回收站」卷上的项（网络盘 / 光盘 / RAM 盘等）。
    // 按卷去重判断：同一卷只查一次，不逐项重复问。
    const bool needConfirm = HasUnsupportedRecycleBinVolume(paths);
    const auto tVolume = std::chrono::steady_clock::now();

    // 标志必须跟卷能不能进回收站严格对齐（这是网络盘删除残留空壳的根因）：
    //   · 可回收卷（本地固定盘）：FOF_ALLOWUNDO 进回收站、可撤销；
    //     加 FOF_NOCONFIRMATION 不弹框，和资源管理器普通删除一致。
    //   · 不可回收卷（网络盘等）：不能带 FOF_ALLOWUNDO——否则 Shell 仍按"进回收站"
    //     规划删除，去登记那个积压 / 有孤立元数据的回收站，目录本体在登记环节失败、
    //     留个空壳，整批还回成功码。这里直接按永久删除提交；也不带 NOCONFIRMATION，
    //     保留系统原生"确实要永久删除吗"确认框，让用户明确确认一次。
    const UINT flags = needConfirm ? 0u : (FOF_ALLOWUNDO | FOF_NOCONFIRMATION);
    HRESULT hr = CreateFileOperation(operation, flags, owner);
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tCreate = std::chrono::steady_clock::now();

    // 挂上逐项结果回调（不需要结果时不挂）
    wil::com_ptr<OperationSink> sink;
    DWORD sinkCookie = 0;
    AttachSink(operation.get(), result, sink, sinkCookie);

    wil::com_ptr<IShellItemArray> items;
    hr = CreateItemArray(paths, items.put());
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tArray = std::chrono::steady_clock::now();

    hr = operation->DeleteItems(items.get());
    if (FAILED(hr))
    {
        return hr;
    }

    hr = operation->PerformOperations();
    CompleteOperation(operation.get(), result, hr, sinkCookie);
    const auto tDone = std::chrono::steady_clock::now();

    auto elapsedMs = [](const std::chrono::steady_clock::time_point& a,
                         const std::chrono::steady_clock::time_point& b)
    {
        return std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count());
    };

    // 完成 / 未完成项数：收尾方按这份清单摘行、记账，避免把残留空壳误当成已删
    size_t doneCount = 0;
    if (result != nullptr)
    {
        for (const auto& item : result->items)
        {
            if (item.finished) ++doneCount;
        }
    }
    Logger::Info(L"[删除计时] " + std::to_wstring(paths.size()) + L" 项 卷判断=" + elapsedMs(t0, tVolume) +
                 L"ms 建操作=" + elapsedMs(tVolume, tCreate) + L"ms 打包项=" + elapsedMs(tCreate, tArray) +
                 L"ms Perform=" + elapsedMs(tArray, tDone) + L"ms 总=" + elapsedMs(t0, tDone) + L"ms" +
                 L" 中止=" + std::wstring(result != nullptr && result->aborted ? L"是" : L"否") +
                 L" 完成=" + std::to_wstring(doneCount) + L"/" + std::to_wstring(result != nullptr ? result->items.size() : 0));

    return hr;
}

// ============================================================================
// 永久删除（不进回收站，Shift+Delete / Shift+右键删除走这里）
//
// 和上面的 DeleteItems 只差两个标志位：
//   · 不带 FOF_ALLOWUNDO      → 不进回收站，直接抹掉
//   · 不带 FOF_NOCONFIRMATION → 让 Shell 自己弹"确实要永久删除这些项吗？"
// 这样确认框就是系统那个，和资源管理器 Shift+Delete 的体验一致。
// 注意：这条路径不可撤销，调用方要确保用户是一次明确的操作。
// ============================================================================
HRESULT DeleteItemsPermanently(const std::vector<std::wstring>& paths, HWND owner,
                              shellops::OpResult* result)
{
    // 分段计时：定位大批量永久删除卡在「建操作 / 打包项 / 登记 / Perform」哪一段
    const auto tEnter = std::chrono::steady_clock::now();
    auto delPermElapsed = [](const std::chrono::steady_clock::time_point& a,
                             const std::chrono::steady_clock::time_point& b)
    {
        return std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count());
    };

    wil::com_ptr<IFileOperation> operation;

    HRESULT hr = CreateFileOperation(operation, 0, owner);
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tCreate = std::chrono::steady_clock::now();

    // 挂上逐项结果回调（不需要结果时不挂）
    wil::com_ptr<OperationSink> sink;
    DWORD sinkCookie = 0;
    AttachSink(operation.get(), result, sink, sinkCookie);

    wil::com_ptr<IShellItemArray> items;
    hr = CreateItemArray(paths, items.put());
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tArray = std::chrono::steady_clock::now();

    hr = operation->DeleteItems(items.get());
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tRegister = std::chrono::steady_clock::now();

    hr = operation->PerformOperations();
    CompleteOperation(operation.get(), result, hr, sinkCookie);
    const auto tDone = std::chrono::steady_clock::now();

    size_t doneCount = 0;
    if (result != nullptr)
    {
        for (const auto& item : result->items)
        {
            if (item.finished) ++doneCount;
        }
    }
    Logger::Info(L"[永久删除计时] " + std::to_wstring(paths.size()) +
                 L" 项 建操作=" + delPermElapsed(tEnter, tCreate) +
                 L"ms 打包项=" + delPermElapsed(tCreate, tArray) +
                 L"ms 登记=" + delPermElapsed(tArray, tRegister) +
                 L"ms Perform=" + delPermElapsed(tRegister, tDone) +
                 L"ms 总=" + delPermElapsed(tEnter, tDone) + L"ms" +
                 L" 完成=" + std::to_wstring(doneCount) + L"/" +
                 std::to_wstring(result != nullptr ? result->items.size() : 0));
    return hr;
}

// ============================================================================
// 按 PIDL 批量永久删除（回收站多选删除）
// ============================================================================
HRESULT DeleteItemsByPidls(const std::vector<std::vector<unsigned char>>& pidlBytes,
                           HWND owner)
{
    // 分段计时：定位回收站大批量永久删除卡在「建操作 / 打包项 / 登记 / Perform」哪一段
    const auto tEnter = std::chrono::steady_clock::now();
    auto delPidlElapsed = [](const std::chrono::steady_clock::time_point& a,
                             const std::chrono::steady_clock::time_point& b)
    {
        return std::to_wstring(std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count());
    };

    wil::com_ptr<IFileOperation> operation;

    // flags=0：不带 FOF_ALLOWUNDO（永久删除、不进回收站）。
    // 回收站项不挂原生确认框，删除前的批量确认由调用方（MainWnd.DoDelete）统一弹。
    HRESULT hr = CreateFileOperation(operation, 0, owner);
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tCreate = std::chrono::steady_clock::now();

    wil::com_ptr<IShellItemArray> items;
    hr = CreateItemArrayFromPidls(pidlBytes, items.put());
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tArray = std::chrono::steady_clock::now();

    hr = operation->DeleteItems(items.get());
    if (FAILED(hr))
    {
        return hr;
    }
    const auto tRegister = std::chrono::steady_clock::now();

    HRESULT performHr = operation->PerformOperations();
    const auto tDone = std::chrono::steady_clock::now();

    Logger::Info(L"[永久删除计时] PIDL " + std::to_wstring(pidlBytes.size()) +
                 L" 项 建操作=" + delPidlElapsed(tEnter, tCreate) +
                 L"ms 打包项=" + delPidlElapsed(tCreate, tArray) +
                 L"ms 登记=" + delPidlElapsed(tArray, tRegister) +
                 L"ms Perform=" + delPidlElapsed(tRegister, tDone) +
                 L"ms 总=" + delPidlElapsed(tEnter, tDone) + L"ms");
    return performHr;
}

// ============================================================================
// 按绝对 PIDL 批量还原（回收站右键「还原」专用）
//
// 逐项 undelete 动词会每项各弹一次进度；这里读每项的「原位置(DeletedFrom)」，
// 把多个 MoveItem 攒进同一个 IFileOperation，最后一次 PerformOperations，
// 整批只出一个进度框，和资源管理器多选还原一致。
// ============================================================================
HRESULT RestoreItemsByPidls(const std::vector<std::vector<unsigned char>>& pidlBytes,
                            HWND owner,
                            RestoreOutcome* outcome)
{
    if (outcome != nullptr)
    {
        *outcome = RestoreOutcome{};
        outcome->requested = static_cast<long long>(pidlBytes.size());
    }

    if (pidlBytes.empty())
    {
        return E_INVALIDARG;
    }

    // System.Recycle.DeletedFrom：该项删除前所在的原目录。SDK 的 propkey.h 没
    // 预定义这个键，运行时按名字解析，只解析一次。
    static PROPERTYKEY deletedFromKey = {};
    static bool        keyResolved    = false;
    if (!keyResolved)
    {
        ::PSGetPropertyKeyFromName(L"System.Recycle.DeletedFrom", &deletedFromKey);
        keyResolved = true;
    }

    wil::com_ptr<IFileOperation> operation;
    // 撞名时交给原生冲突框（替换 / 跳过 / 比较后保留两者），不再用 NOCONFIRMATION 自动确认、
    // 也不隐藏错误 UI；标志口径和复制 / 移动路径保持一致，只保留允许撤销。
    HRESULT hr = CreateFileOperation(operation, FOF_ALLOWUNDO, owner);
    if (FAILED(hr))
    {
        return hr;
    }

    long long directCount    = 0;   // 原文件夹还在，直接搬回
    long long recreatedCount = 0;   // 原文件夹不在，新建后搬回

    for (const auto& bytes : pidlBytes)
    {
        if (bytes.size() < sizeof(USHORT) * 2)
        {
            if (outcome) ++outcome->otherFailed;
            continue;
        }

        // 枚举时存下的绝对 PIDL 原样拷回指针（PIDL 内部只有偏移量、没有指针）
        PCIDLIST_ABSOLUTE pidl =
            reinterpret_cast<PCIDLIST_ABSOLUTE>(const_cast<unsigned char*>(bytes.data()));

        wil::com_ptr<IShellItem2> item2;
        hr = ::SHCreateItemFromIDList(pidl, IID_IShellItem2, item2.put_void());
        if (FAILED(hr))
        {
            Logger::Warn(L"批量还原：建 ShellItem 失败，跳过该项");
            if (outcome) ++outcome->otherFailed;
            continue;
        }

        // 读删除前所在的原目录
        LPWSTR deletedFrom = nullptr;
        if (FAILED(item2->GetString(deletedFromKey, &deletedFrom)) || deletedFrom == nullptr)
        {
            Logger::Warn(L"批量还原：读不到原位置属性，跳过该项");
            if (outcome) ++outcome->noProperty;
            continue;
        }

        const std::wstring originalDir = deletedFrom;
        ::CoTaskMemFree(deletedFrom);

        // 先在原目录直接尝试还原：目录还在就是最省事的一条路
        wil::com_ptr<IShellItem> destination;
        hr = ::SHCreateItemFromParsingName(originalDir.c_str(), nullptr,
                                           IID_PPV_ARGS(destination.put()));
        if (FAILED(hr) || destination == nullptr)
        {
            // 原目录打不开：先判断是「盘不在了」还是「盘在、目录被删了」
            //   盘不在（U 盘拔了 / 网络盘断了）→ 建也白建，跳过
            //   盘在、目录没了           → 按原路径把整条目录链建出来再搬
            const std::wstring root = VolumeRootOf(originalDir);
            if (root.empty() || !IsRootAvailable(root))
            {
                Logger::Warn(L"批量还原：原盘不可用，跳过该项：" + originalDir);
                if (outcome) ++outcome->volumeGone;
                continue;
            }

            if (!EnsureDirectoryChain(originalDir))
            {
                Logger::Warn(L"批量还原：重建原文件夹失败，跳过该项：" + originalDir);
                if (outcome) ++outcome->noPermission;
                continue;
            }

            hr = ::SHCreateItemFromParsingName(originalDir.c_str(), nullptr,
                                               IID_PPV_ARGS(destination.put()));
            if (FAILED(hr) || destination == nullptr)
            {
                Logger::Warn(L"批量还原：重建后仍打不开原文件夹，跳过该项：" + originalDir);
                if (outcome) ++outcome->otherFailed;
                continue;
            }

            Logger::Info(L"批量还原：原文件夹已重建 " + originalDir);
            ++recreatedCount;
        }
        else
        {
            ++directCount;
        }

        // 搬回原目录 = 还原；先攒着，最后一次执行
        operation->MoveItem(item2.get(), destination.get(), nullptr, nullptr);
    }

    if (outcome != nullptr)
    {
        outcome->restored  = directCount;
        outcome->recreated = recreatedCount;
    }

    if (directCount + recreatedCount == 0)
    {
        Logger::Warn(L"批量还原：没有可还原的项");
        return E_FAIL;
    }

    // 汇总日志：把各类计数都打出来，出问题时不用再猜
    HRESULT performHr = operation->PerformOperations();
    Logger::Info(L"批量还原：直接还原=" + std::to_wstring(directCount) +
                 L"，重建目录后还原=" + std::to_wstring(recreatedCount) +
                 L"，原盘不可用=" + std::to_wstring(outcome ? outcome->volumeGone : 0) +
                 L"，建不出目录=" + std::to_wstring(outcome ? outcome->noPermission : 0) +
                 L"，其他失败=" + std::to_wstring(outcome ? outcome->otherFailed : 0) +
                 L"，结果=" + Logger::FormatHresult(performHr));
    return performHr;
}

// ============================================================================
// 新建文件夹（自动避开重名）
// ============================================================================
HRESULT CreateNewFolder(const std::wstring& directory, std::wstring& newFolderPath)
{
    newFolderPath.clear();

    if (directory.empty())
    {
        return E_INVALIDARG;
    }

    // 目录结尾没带反斜杠就补一个
    std::wstring base = directory;
    if (base.back() != L'\\' && base.back() != L'/')
    {
        base += L'\\';
    }

    // 「新建文件夹」「新建文件夹 (2)」「新建文件夹 (3)」…… 一直试到成功
    for (int index = 1; index <= 1000; ++index)
    {
        std::wstring name = L"新建文件夹";
        if (index > 1)
        {
            name += L" (" + std::to_wstring(index) + L")";
        }

        std::wstring fullPath = base + name;

        if (::CreateDirectoryW(fullPath.c_str(), nullptr))
        {
            newFolderPath = fullPath;
            return S_OK;
        }

        if (::GetLastError() != ERROR_ALREADY_EXISTS)
        {
            return HRESULT_FROM_WIN32(::GetLastError());
        }
    }

    return E_FAIL;
}

// ============================================================================
// 重命名
// ============================================================================
HRESULT RenameItem(const std::wstring& oldPath, const std::wstring& newName, HWND owner)
{
    if (oldPath.empty() || newName.empty())
    {
        return E_INVALIDARG;
    }

    // 文件名里不能有这些字符，自己先挡掉，免得系统再弹一个看不懂的报错
    if (newName.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos)
    {
        return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
    }

    wil::com_ptr<IShellItem> item;
    HRESULT hr = ::SHCreateItemFromParsingName(oldPath.c_str(), nullptr, IID_PPV_ARGS(&item));
    if (FAILED(hr))
    {
        return hr;
    }

    wil::com_ptr<IFileOperation> operation;
    hr = CreateFileOperation(operation, FOF_ALLOWUNDO, owner);
    if (FAILED(hr))
    {
        return hr;
    }

    hr = operation->RenameItem(item.get(), newName.c_str(), nullptr);
    if (FAILED(hr))
    {
        return hr;
    }

    return operation->PerformOperations();
}

HRESULT CreateShortcut(const std::wstring& targetPath, const std::wstring& linkPath)
{
    if (targetPath.empty() || linkPath.empty())
    {
        return E_INVALIDARG;
    }

    wil::com_ptr<IShellLinkW> shellLink;
    HRESULT hr = ::CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&shellLink));
    if (FAILED(hr))
    {
        return hr;
    }

    // 指向的目标
    hr = shellLink->SetPath(targetPath.c_str());
    if (FAILED(hr))
    {
        return hr;
    }

    // 工作目录设成目标所在的目录（双击运行时相对路径才正常）
    std::wstring parentDirectory = ParentDirectoryOf(targetPath);
    if (!parentDirectory.empty())
    {
        shellLink->SetWorkingDirectory(parentDirectory.c_str());
    }

    // 图标：直接用目标自己的图标
    shellLink->SetIconLocation(targetPath.c_str(), 0);

    // 让资源管理器把"这是个文件夹快捷方式"显示正确
    if (::GetFileAttributesW(targetPath.c_str()) & FILE_ATTRIBUTE_DIRECTORY)
    {
        shellLink->SetDescription(L"文件夹快捷方式");
    }

    wil::com_ptr<IPersistFile> persistFile;
    hr = shellLink->QueryInterface(IID_PPV_ARGS(&persistFile));
    if (FAILED(hr))
    {
        return hr;
    }

    // TRUE = 记住，立即写盘
    return persistFile->Save(linkPath.c_str(), TRUE);
}

namespace
{

// HRESULT 转成 "0x80070002" 这种文本，写日志和提示框用
std::wstring HResultText(HRESULT hr)
{
    wchar_t buffer[32] = {};
    ::_snwprintf_s(buffer, _countof(buffer), _TRUNCATE, L"0x%08X",
                  static_cast<unsigned int>(hr));
    return buffer;
}

// 一级一级建目录；目录已经存在也算成功
bool EnsureDirectoryExists(const std::wstring& directory)
{
    if (directory.empty())
    {
        return false;
    }

    // 解压落点可能超 260，这里也套一层 \\?\（上级递归同样走这里，所以整条链都覆盖）
    const std::wstring longDirectory = pathutil::MakeLongPath(directory);

    DWORD attributes = ::GetFileAttributesW(longDirectory.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES)
    {
        return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }

    // 先把上级建出来，再建自己
    std::wstring parent = ParentDirectoryOf(directory);
    if (!parent.empty() && parent != directory && !EnsureDirectoryExists(parent))
    {
        return false;
    }

    ::CreateDirectoryW(longDirectory.c_str(), nullptr);

    attributes = ::GetFileAttributesW(longDirectory.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// ----------------------------------------------------------------------------
// 备用提取通道：借 Shell.Application（资源管理器自己的自动化对象）来复制
//
// 为什么需要这条路：
//   WinRAR 给 rar / 7z / tar 提供的"只读压缩包处理器"不支持 IStream
//   （BindToObject 要 IStream 会返回 0x80004002 E_NOINTERFACE），
//   但它自己的"复制"通道是可用的：
//     Shell.Application.Namespace(压缩包).ParseName(包内路径)   → 拿到那一项
//     Shell.Application.Namespace(目标目录).CopyHere(那一项)     → 就解出来了
//   实测 zip / rar / 7z / tar 四种都能解出来（含包里的多级子目录）。
//
// 注意 CopyHere 是异步的：调用返回时文件可能还没落地，调用方要轮询等。
// ----------------------------------------------------------------------------

// 按名字调一个自动化方法/属性（拿不到 ITypeInfo，只能走 GetIDsOfNames 这一套）
HRESULT InvokeAutomation(IDispatch* object, const wchar_t* name,
                         VARIANT* arguments, unsigned int argumentCount, VARIANT* result)
{
    if (object == nullptr)
    {
        return E_POINTER;
    }

    LPOLESTR nameList[1] = {const_cast<LPOLESTR>(name)};
    DISPID id = 0;

    HRESULT hr = object->GetIDsOfNames(IID_NULL, nameList, 1, LOCALE_SYSTEM_DEFAULT, &id);
    if (FAILED(hr))
    {
        return hr;
    }

    DISPPARAMS parameters = {};
    parameters.rgvarg = arguments;
    parameters.cArgs = argumentCount;

    // DISPPARAMS 的参数是"最后一个参数在前"，调用方自己按这个顺序摆好
    return object->Invoke(id, IID_NULL, LOCALE_SYSTEM_DEFAULT,
                          DISPATCH_METHOD | DISPATCH_PROPERTYGET,
                          &parameters, result, nullptr, nullptr);
}

// 把 BSTR 参数和返回值都收拾干净的用法：这里手写，注意每一处 VariantClear
HRESULT GetAutomationFolder(IDispatch* shellApp, const std::wstring& path,
                            wil::com_ptr<IDispatch>& folder)
{
    VARIANT argument;
    ::VariantInit(&argument);
    argument.vt = VT_BSTR;
    argument.bstrVal = ::SysAllocString(path.c_str());

    VARIANT value;
    ::VariantInit(&value);

    HRESULT hr = InvokeAutomation(shellApp, L"Namespace", &argument, 1, &value);

    ::VariantClear(&argument);

    if (FAILED(hr) || value.vt != VT_DISPATCH || value.pdispVal == nullptr)
    {
        ::VariantClear(&value);
        return FAILED(hr) ? hr : E_FAIL;
    }

    folder.attach(value.pdispVal);   // 接管这个引用，不需要再 VariantClear
    return S_OK;
}

} // namespace

// 递归删掉一个文件/目录，删不掉就算了（尽力而为）
//
// 用途：解压中途取消时清掉写了一半的东西；启动时清理超期临时缓存也复用它。
// 半截文件不可能被判成缓存（大小/时间都对不上），留着只是垃圾：
// 名字里带进程号的，进程一重启就再也没人认得出它。
//
// 临时根 + 包内深层路径很容易超 260，所有 Win32 调用都套 MakeLongPath，
// 否则深层缓存删不掉（会留下永远清不掉的残留）。
void RemoveTreeBestEffort(const std::wstring& path)
{
    const std::wstring longPath   = pathutil::MakeLongPath(path);
    const DWORD        attributes = ::GetFileAttributesW(longPath.c_str());

    if (attributes == INVALID_FILE_ATTRIBUTES)
    {
        return;
    }

    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        ::SetFileAttributesW(longPath.c_str(), FILE_ATTRIBUTE_NORMAL);   // 只读文件要先放开
        ::DeleteFileW(longPath.c_str());
        return;
    }

    ::SetFileAttributesW(longPath.c_str(), FILE_ATTRIBUTE_NORMAL);

    WIN32_FIND_DATAW findData = {};
    HANDLE find = ::FindFirstFileW(pathutil::MakeLongPath(path + L"\\*").c_str(), &findData);

    if (find != INVALID_HANDLE_VALUE)
    {
        do
        {
            // 跳过 "." 和 ".."
            if (findData.cFileName[0] == L'.' &&
                (findData.cFileName[1] == 0 ||
                 (findData.cFileName[1] == L'.' && findData.cFileName[2] == 0)))
            {
                continue;
            }

            RemoveTreeBestEffort(path + L"\\" + findData.cFileName);
        }
        while (::FindNextFileW(find, &findData));

        ::FindClose(find);
    }

    ::RemoveDirectoryW(longPath.c_str());
}


// 走 Shell 自动化把一项解出来（成功时文件已经落在 outputPath）
// stagingDirectory：专属临时子目录（CopyHere 先落这里，确认收尾后再挪到 outputPath）
// cancel          ：取消标志（可为 nullptr）；为 true 时不再发布正式文件
bool ExtractViaShellAutomation(const std::wstring& containerRoot,
                               const std::wstring& innerPath,
                               const std::wstring& outputPath,
                               const std::wstring& stagingDirectory,
                               const std::atomic<bool>* cancel,
                               std::wstring& error)
{
    wil::com_ptr<IDispatch> shellApp;

    // 用 ProgID 让 COM 自己去找 CLSID：写死 GUID 在个别机器上会撞到
    // "类没有注册"（REGDB_E_CLASSNOTREG），按名字找更稳
    CLSID shellApplicationClsid = {};
    HRESULT hr = ::CLSIDFromProgID(L"Shell.Application", &shellApplicationClsid);

    if (FAILED(hr))
    {
        error = L"系统里找不到 Shell.Application（" + HResultText(hr) + L"）";
        return false;
    }

    hr = ::CoCreateInstance(shellApplicationClsid, nullptr, CLSCTX_ALL,
                            IID_PPV_ARGS(shellApp.put()));
    if (FAILED(hr) || shellApp == nullptr)
    {
        error = L"启动系统 Shell 复制通道失败（" + HResultText(hr) + L"）";
        return false;
    }

    // ---- 1) 打开压缩包，拿到它内部的那一项 ----
    wil::com_ptr<IDispatch> containerFolder;
    if (FAILED(GetAutomationFolder(shellApp.get(), containerRoot, containerFolder)))
    {
        error = L"打不开这个压缩包（" + containerRoot + L"）";
        return false;
    }

    VARIANT nameArgument;
    ::VariantInit(&nameArgument);
    nameArgument.vt = VT_BSTR;
    nameArgument.bstrVal = ::SysAllocString(innerPath.c_str());

    VARIANT itemValue;
    ::VariantInit(&itemValue);

    hr = InvokeAutomation(containerFolder.get(), L"ParseName", &nameArgument, 1, &itemValue);
    ::VariantClear(&nameArgument);

    if (FAILED(hr) || itemValue.vt != VT_DISPATCH || itemValue.pdispVal == nullptr)
    {
        ::VariantClear(&itemValue);
        error = L"压缩包里找不到这一项：" + innerPath;
        return false;
    }

    wil::com_ptr<IDispatch> folderItem;
    folderItem.attach(itemValue.pdispVal);

    // ---- 2) 准备落地目录 ----
    //
    // CopyHere 只认"文件夹"，而且落地时用的是项自己的名字；为了不跟别人踩同一个
    // 正式文件（另一个窗口可能同时在解同一项，它们共用同一个临时目录），
    // 先落到调用方给的专属子目录，确认复制真的收尾之后再挪到正式位置。
    // 这样正式名上永远只出现"某一次完整复制的结果"。
    //
    // 目录名由调用方决定（调用方要盯着里面那个文件的大小算进度，两边必须是同一个路径）。
    // ---- 2b) 复制还没开始，先看一眼取消 ----
    //
    // CopyHere 一旦调进去就打断不了（复制循环在系统的代码里跑）。所以取消分两种情况：
    //   * 复制还没开始 → 真停，什么都不做；
    //   * 复制已经开始 → 只能等它跑完。跑完的结果留在专属子目录里，我们照常发布到
    //     正式名，当成本次解压的缓存（下次直接命中），而不是白删掉十几秒的活。
    if (cancel != nullptr && cancel->load())
    {
        error = L"已取消";
        return false;
    }

    ::CreateDirectoryW(pathutil::MakeLongPath(stagingDirectory).c_str(), nullptr);   // 已存在时返回失败，忽略即可

    wil::com_ptr<IDispatch> destinationFolder;
    if (FAILED(GetAutomationFolder(shellApp.get(), stagingDirectory, destinationFolder)))
    {
        error = L"打不开临时目录：" + stagingDirectory;
        ::RemoveDirectoryW(pathutil::MakeLongPath(stagingDirectory).c_str());
        return false;
    }

    // 这一项在包里的名字（落地文件名）
    std::wstring itemName;

    {
        VARIANT itemNameValue;
        ::VariantInit(&itemNameValue);

        if (SUCCEEDED(InvokeAutomation(folderItem.get(), L"Name", nullptr, 0, &itemNameValue)))
        {
            if (itemNameValue.vt == VT_BSTR && itemNameValue.bstrVal != nullptr)
            {
                itemName = itemNameValue.bstrVal;
            }
            ::VariantClear(&itemNameValue);
        }
    }

    if (itemName.empty())
    {
        // 拿不到名字就用目标文件名兜底
        size_t lastSeparator = outputPath.find_last_of(L"\\/");
        itemName = (lastSeparator == std::wstring::npos)
                       ? outputPath
                       : outputPath.substr(lastSeparator + 1);
    }

    std::wstring landingPath = stagingDirectory;

    if (landingPath.back() != L'\\' && landingPath.back() != L'/')
    {
        landingPath += L'\\';
    }
    landingPath += itemName;

    // ---- 3) 复制（CopyHere(项, 标志)）----
    // 标志 0x14 = 静默 + 不弹确认框，和资源管理器后台解压一个效果
    VARIANT copyArguments[2];
    ::VariantInit(&copyArguments[0]);
    ::VariantInit(&copyArguments[1]);

    copyArguments[0].vt = VT_I4;
    copyArguments[0].lVal = 0x14;

    copyArguments[1].vt = VT_DISPATCH;
    copyArguments[1].pdispVal = folderItem.get();
    folderItem.get()->AddRef();     // VariantClear 会 Release，这里先补一个引用

    hr = InvokeAutomation(destinationFolder.get(), L"CopyHere", copyArguments, 2, nullptr);

    ::VariantClear(&copyArguments[0]);
    ::VariantClear(&copyArguments[1]);

    if (FAILED(hr))
    {
        error = L"系统复制通道拒绝了这个操作（" + HResultText(hr) + L"）";
        return false;
    }

    // ---- 4) 等东西真的落盘（CopyHere 是异步的，最多等 5 秒）----
    //
    // 注意：复制从这里开始就已经打断不了了，所以循环里不再响应取消 ——
    // 让它跑完，结果当缓存留着（见上面 2b 的说明）。
    // 下面所有路径操作都套 MakeLongPath：缓存目录 + 包内深层路径可能超 260。
    const std::wstring longLandingPath = pathutil::MakeLongPath(landingPath);
    const std::wstring longOutputPath  = pathutil::MakeLongPath(outputPath);
    const std::wstring longStagingDir  = pathutil::MakeLongPath(stagingDirectory);

    bool landed = false;
    bool isDirectory = false;

    for (int attempt = 0; attempt < 100; ++attempt)
    {
        const DWORD attributes = ::GetFileAttributesW(longLandingPath.c_str());

        // 文件、目录都算落地：
        // 拖出压缩包里的整个文件夹时，CopyHere 复制出来的是一项目录，
        // 以前这里按"不是目录"判断，导致文件夹永远等不到、最后报超时。
        if (attributes != INVALID_FILE_ATTRIBUTES)
        {
            landed      = true;
            isDirectory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            break;
        }

        ::Sleep(50);
    }

    if (!landed)
    {
        error = L"复制超时，文件没有出现：" + landingPath;
        RemoveTreeBestEffort(stagingDirectory);
        return false;
    }

    // ---- 4b) 等复制真的收尾 ----
    //
    // CopyHere 有可能还在后台写，这时把文件挪走会挪走一个半截结果。
    // 探测办法：用"独占"方式（不共享）打开刚落地的文件，能打开说明复制线程已经放开句柄。
    // 等不到就继续往下走，退回改动前"文件出现就算完成"的老行为，不会比原来更差。
    if (!isDirectory)
    {
        for (int attempt = 0; attempt < 100; ++attempt)
        {
            HANDLE probe = ::CreateFileW(longLandingPath.c_str(), GENERIC_READ, 0, nullptr,
                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

            if (probe != INVALID_HANDLE_VALUE)
            {
                ::CloseHandle(probe);
                break;
            }

            ::Sleep(50);
        }
    }

    // ---- 5) 挪到准确位置，再设成只读 ----
    //
    // 走到这里复制已经完成，不再受取消影响：产物发布到正式名当缓存（见 2b）。
    // landingPath 一定在专属子目录里，和 outputPath 不会是同一个路径，所以总是移动。
    if (::GetFileAttributesW(longOutputPath.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        ::SetFileAttributesW(longOutputPath.c_str(), FILE_ATTRIBUTE_NORMAL);

        if (isDirectory)
        {
            // 目录撞名：上一次拖同一个文件夹留下来的缓存就在这个位置。
            // MoveFileEx 的 MOVEFILE_REPLACE_EXISTING 只能替换文件，替换不了已存在的目录，
            // 不先清掉就会一直报"挪不到目标位置" → 这一项算失败 → 整次拖动直接放弃。
            // 这个目录在临时目录里、内容都是我们自己解出来的，整个删掉重写最干净。
            RemoveTreeBestEffort(outputPath);
        }
        else
        {
            ::DeleteFileW(longOutputPath.c_str());
        }
    }

    // 清完还在 → 多半是里面的文件正被别的程序打开（用户双击过缓存的 pdf）
    if (::GetFileAttributesW(longOutputPath.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        error = L"缓存目录被占用，删不掉旧的同名文件夹：" + outputPath;
        RemoveTreeBestEffort(stagingDirectory);
        return false;
    }

    if (!::MoveFileExW(longLandingPath.c_str(), longOutputPath.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        error = L"解出来的内容挪不到目标位置：" + outputPath;
        RemoveTreeBestEffort(stagingDirectory);
        return false;
    }

    // 只读：和系统解出来的临时文件一样，防止把包里的原件改坏。
    // 目录不加只读标记（加了会让里面新建文件变麻烦）。
    if (!isDirectory)
    {
        DWORD outputAttributes = ::GetFileAttributesW(longOutputPath.c_str());

        if (outputAttributes != INVALID_FILE_ATTRIBUTES)
        {
            ::SetFileAttributesW(longOutputPath.c_str(),
                                 outputAttributes | FILE_ATTRIBUTE_READONLY);
        }
    }

    // 专属子目录这时候应该是空的，删掉；里面还有别的东西就留着（不误删）
    ::RemoveDirectoryW(longStagingDir.c_str());

    return true;
}

std::wstring ExtractContainerEntry(const std::wstring& virtualPath,
                                   const std::wstring& containerRoot,
                                   const std::wstring& relativePath,
                                   const std::wstring& targetDirectory,
                                   const std::wstring& partialFilePath,
                                   const std::wstring& stagingDirectory,
                                   const std::atomic<bool>* cancel,
                                   std::wstring& error)
{
    error.clear();

    if (virtualPath.empty() || targetDirectory.empty() ||
        partialFilePath.empty() || stagingDirectory.empty())
    {
        error = L"路径参数为空";
        return L"";
    }

    // ---- 这一项在包内的相对路径（决定落到目标目录里的哪个子目录）----
    std::wstring innerPath = relativePath;

    while (!innerPath.empty() && (innerPath.front() == L'\\' || innerPath.front() == L'/'))
    {
        innerPath.erase(innerPath.begin());
    }

    if (innerPath.empty())
    {
        // 没给相对路径就用虚拟路径自己的文件名
        size_t lastSeparator = virtualPath.find_last_of(L"\\/");
        innerPath = (lastSeparator == std::wstring::npos)
                        ? virtualPath
                        : virtualPath.substr(lastSeparator + 1);
    }

    // ---- 目标文件完整路径 ----
    std::wstring outputPath = targetDirectory;

    if (outputPath.back() != L'\\' && outputPath.back() != L'/')
    {
        outputPath += L'\\';
    }
    outputPath += innerPath;

    for (wchar_t& ch : outputPath)
    {
        if (ch == L'/')
        {
            ch = L'\\';
        }
    }

    if (!EnsureDirectoryExists(ParentDirectoryOf(outputPath)))
    {
        error = L"建不出临时目录：" + ParentDirectoryOf(outputPath);
        return L"";
    }

    // ---- 上一次留下的旧文件：这里不清 ----
    //
    // 以前是"先删掉旧的再解"，但如果另一个窗口正在解同一项（它们共用同一个临时目录，
    // 目录名由包指纹决定），删掉正式名会把对方刚发布好的结果删掉。
    // 现在改成"写完临时名再改名覆盖"，旧文件的作用就是被覆盖，不需要提前删除。

    // ---- 解析内部项的 PIDL（容器里的路径只有 PIDL 认得出来）----
    PIDLIST_ABSOLUTE absolutePidl = nullptr;
    HRESULT hr = ::SHParseDisplayName(virtualPath.c_str(), nullptr, &absolutePidl, 0, nullptr);

    if (FAILED(hr) || absolutePidl == nullptr)
    {
        error = L"定位容器内部项失败（" + HResultText(hr) + L"）";
        return L"";
    }

    // ---- 绑定它所在的文件夹，拿到"最后一段"的 PIDL ----
    wil::com_ptr<IShellFolder> parentFolder;
    PCUITEMID_CHILD childPidl = nullptr;

    hr = ::SHBindToParent(absolutePidl, IID_PPV_ARGS(parentFolder.put()), &childPidl);

    if (FAILED(hr) || parentFolder == nullptr || childPidl == nullptr)
    {
        ::CoTaskMemFree(absolutePidl);
        error = L"定位容器内部项失败（" + HResultText(hr) + L"）";
        return L"";
    }

    // ---- 读流：压缩包处理器把这一项的内容当成文件流交给我们 ----
    wil::com_ptr<IStream> stream;
    hr = parentFolder->BindToObject(childPidl, nullptr, IID_PPV_ARGS(stream.put()));

    ::CoTaskMemFree(absolutePidl);   // childPidl 的内存属于它，用完再放

    if (FAILED(hr) || stream == nullptr)
    {
        // WinRAR 给 rar / 7z / tar 的只读处理器要 IStream 会直接拒绝
        // （实测 0x80004002 E_NOINTERFACE），这时改走 Shell 自动化那条复制通道
        // （见上面 ExtractViaShellAutomation 的注释）。zip 一般走不到这里。
        if (ExtractViaShellAutomation(containerRoot, innerPath, outputPath, stagingDirectory,
                                      cancel, error))
        {
            return outputPath;
        }
        return L"";
    }

    // ---- 写到目标文件：先写临时名，写完再改名（原子发布）----
    //
    // 为什么不直接写正式名：两个窗口同时解同一个包里的同一项时，都往正式名写会互相踩，
    // 可能留下半截文件。写成"正式名.yexp-partial.<进程号>"各写各的，谁先写完谁改名成功，
    // 正式名上永远是"某一次完整的结果"。
    //
    // 附带的好处：正式名一出现就代表内容完整，调用方那套"文件在就算有缓存"的判断可以直接信。
    const std::wstring partialPath     = partialFilePath;
    const std::wstring longPartialPath = pathutil::MakeLongPath(partialPath);
    const std::wstring longOutputPath  = pathutil::MakeLongPath(outputPath);

    // 上次中断留下的同名临时文件先清掉（这类文件不值钱，直接删）
    ::SetFileAttributesW(longPartialPath.c_str(), FILE_ATTRIBUTE_NORMAL);
    ::DeleteFileW(longPartialPath.c_str());

    // 临时名不设只读：写坏了要能直接删掉
    HANDLE file = ::CreateFileW(longPartialPath.c_str(),
                                GENERIC_WRITE,
                                0,
                                nullptr,
                                CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL,
                                nullptr);

    if (file == INVALID_HANDLE_VALUE)
    {
        error = L"建不出临时文件：" + partialPath;
        return L"";
    }

    // ---- 一块一块读出来写进文件 ----
    std::vector<char> buffer(64 * 1024);
    bool succeeded = true;

    while (true)
    {
        // 用户按了 ESC / 松了手：直接收工，半成品在下面统一删掉
        if (cancel != nullptr && cancel->load())
        {
            succeeded = false;
            error = L"已取消";
            break;
        }

        ULONG readBytes = 0;
        hr = stream->Read(buffer.data(), static_cast<ULONG>(buffer.size()), &readBytes);

        if (FAILED(hr))
        {
            succeeded = false;
            error = L"读压缩包内容失败（" + HResultText(hr) + L"）";
            break;
        }

        if (readBytes == 0)
        {
            break;   // 读完了
        }

        DWORD writtenBytes = 0;
        if (!::WriteFile(file, buffer.data(), readBytes, &writtenBytes, nullptr) ||
            writtenBytes != readBytes)
        {
            succeeded = false;
            error = L"写临时文件失败：" + partialPath;
            break;
        }
    }

    ::CloseHandle(file);

    if (!succeeded)
    {
        // 写坏了：临时名直接删掉，正式名从头到尾都没出现过
        ::SetFileAttributesW(longPartialPath.c_str(), FILE_ATTRIBUTE_NORMAL);
        ::DeleteFileW(longPartialPath.c_str());
        return L"";
    }

    // ---- 发布：临时名 → 正式名 ----
    //
    // 发布之前最后确认一次取消：这一步过了，正式文件就出现了
    if (cancel != nullptr && cancel->load())
    {
        ::SetFileAttributesW(longPartialPath.c_str(), FILE_ATTRIBUTE_NORMAL);
        ::DeleteFileW(longPartialPath.c_str());
        error = L"已取消";
        return L"";
    }

    // 目标位置可能已经有旧文件（只读的），MoveFileEx 要替换只读文件会失败，先放开属性。
    if (::GetFileAttributesW(longOutputPath.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        ::SetFileAttributesW(longOutputPath.c_str(), FILE_ATTRIBUTE_NORMAL);
    }

    if (!::MoveFileExW(longPartialPath.c_str(), longOutputPath.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        error = L"解出来的内容挪不到目标位置：" + outputPath;
        ::SetFileAttributesW(longPartialPath.c_str(), FILE_ATTRIBUTE_NORMAL);
        ::DeleteFileW(longPartialPath.c_str());
        return L"";
    }

    // ---- 设只读：跟系统解出来的临时文件一致，防止把包里的原件改坏 ----
    const DWORD publishedAttributes = ::GetFileAttributesW(longOutputPath.c_str());

    if (publishedAttributes != INVALID_FILE_ATTRIBUTES)
    {
        ::SetFileAttributesW(longOutputPath.c_str(),
                             publishedAttributes | FILE_ATTRIBUTE_READONLY);
    }

    return outputPath;
}

} // namespace shellops
