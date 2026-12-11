// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/shell/ShellOperations.h
//
// 文件操作（复制 / 剪切 / 删除 / 新建）。
//
// 【为什么用 IFileOperation 而不是自己 CopyFile / DeleteFile】
//   自己调 API 的话，这些事都得自己实现：
//     · 进度条窗口
//     · 重名冲突时"覆盖 / 跳过 / 改名"的询问框
//     · 目标空间不足的提示
//     · 长路径、只读文件、权限不足的处理
//     · 删除时进回收站、以及"撤销"
//     · 复制大文件时不要卡死界面
//   而 IFileOperation 是 Windows 给资源管理器自己用的同一套接口，
//   所有这些都由系统完成，界面和资源管理器一模一样。
// ============================================================================

#pragma once

#include <windows.h>
#include <atomic>
#include <string>
#include <vector>

namespace shellops
{

// ----------------------------------------------------------------------------
// 一次批量操作的结果（进度回调逐项采集 + 整批中止状态）
//
// 【为什么不只看整批返回码】
//   IFileOperation 在操作被用户中止、或某几项失败/跳过时，整批也可能回一个成功码。
//   只看 SUCCEEDED(hr) 会把"没删干净的项"误当成已完成摘行、清剪贴板、记假撤销。
//   这里把整批返回码、是否被中止、逐项结果都带回去，由收尾方按"确实完成"的项处理。
// ----------------------------------------------------------------------------

// 单项操作结果：进度回调逐项采集到的源项路径与该项状态
struct ItemOpResult
{
    std::wstring path;          // 源项文件系统路径（回调能解析到才填，否则空）
    HRESULT      hr = E_FAIL;   // 该项操作返回码
    bool         finished = false; // 是否真正完成（finished 口径，见 ShellOperations.cpp）
};

// 整批操作结果
struct OpResult
{
    HRESULT                    hr = E_FAIL;     // PerformOperations 整批返回码
    bool                       aborted = false; // GetAnyOperationsAborted：用户/系统中止
    std::vector<ItemOpResult>  items;           // 逐项结果（进度回调采集）
};

// 把若干项复制到目标目录
// owner：主窗口句柄，系统的进度框/确认框会挂在它上面
// outCopiedPaths：可选出参，回传同目录复制时系统自动改名后的真实副本完整路径
//   （如「报告 - 副本.docx」）；跨目录复制名字不变，不填，由调用方按原名拼。
//   撤销复制要按这份真实路径删副本，填原名会误删到原版。
// result：可选出参，带回整批中止状态与逐项完成结果；不需要就传空。
// 返回 S_OK 表示成功；用户在冲突框里点了"取消"会返回一个失败码
HRESULT CopyItems(const std::vector<std::wstring>& sourcePaths,
                  const std::wstring& targetDirectory,
                  HWND owner,
                  std::vector<std::wstring>* outCopiedPaths = nullptr,
                  OpResult* result = nullptr);

// 把若干项移动到目标目录（剪切粘贴用这个）
// result：可选出参，带回整批中止状态与逐项完成结果；不需要就传空。
HRESULT MoveItems(const std::vector<std::wstring>& sourcePaths,
                  const std::wstring& targetDirectory,
                  HWND owner,
                  OpResult* result = nullptr);

// 删除若干项（进回收站，可撤销）
// result：可选出参，带回整批中止状态与逐项完成结果；不需要就传空。
HRESULT DeleteItems(const std::vector<std::wstring>& paths, HWND owner,
                    OpResult* result = nullptr);

// 判断路径所在卷是否提供回收站（本地盘/可移动盘有；网络共享等不提供）。
// 不支持回收站的卷上删除是永久删除、不可撤销，调用方据此决定要不要记撤销。
bool SupportsRecycleBin(const std::wstring& path);

// 这批路径里是否存在落在「不支持回收站」卷上的项。
// 按盘符 / UNC 卷去重，每个卷只判断一次，避免同卷重复读取卷特征与注册表。
bool HasUnsupportedRecycleBinVolume(const std::vector<std::wstring>& paths);

// 永久删除若干项（不进回收站，没法撤销）。
//
// 和 DeleteItems 只差标志位：不带 FOF_ALLOWUNDO（不进回收站），
// 也不带 FOF_NOCONFIRMATION（让 Shell 自己弹"确实要永久删除这些项吗？"）。
// 确认框就是系统那个，和资源管理器 Shift+Delete 的体验一致。
// result：可选出参，带回整批中止状态与逐项完成结果；不需要就传空。
HRESULT DeleteItemsPermanently(const std::vector<std::wstring>& paths, HWND owner,
                              OpResult* result = nullptr);

// ----------------------------------------------------------------------------
// 按「绝对 PIDL」复制 / 移动到目标目录（回收站等虚拟命名空间内部粘贴专用）
//
// 这类项磁盘路径是 $R 内部编号名，按路径复制会错名；直接用枚举时记下的
// 绝对 PIDL 造 IShellItemArray，交 IFileOperation 处理，由 Shell 按原名落地。
//
// pidlBytes：ShellEntry::pidl（枚举时已经拷好的绝对 PIDL 字节）
// ----------------------------------------------------------------------------
HRESULT CopyItemsByPidls(const std::vector<std::vector<unsigned char>>& pidlBytes,
                         const std::wstring& targetDirectory,
                         HWND owner,
                         std::vector<std::wstring>* outCopiedPaths = nullptr);

HRESULT MoveItemsByPidls(const std::vector<std::vector<unsigned char>>& pidlBytes,
                         const std::wstring& targetDirectory,
                         HWND owner);

// ----------------------------------------------------------------------------
// 按「绝对 PIDL」批量永久删除（回收站多选删除专用）
//
// 逐项取回收站文件夹自己的「删除」动词执行（IContextMenu::InvokeCommand）。
// 为什么不整批交 IFileOperation::DeleteItems：回收站项是虚拟项，copy engine 会先把项
// 映射回「删除前的原路径」，而那个路径早没了，于是整批什么都不做却仍返回 S_OK（实测）。
// 多项塞进同一个菜单对象也不删，只有单项菜单里的 delete 才走回收站自己的处理器。
// 不带 FOF_ALLOWUNDO 语义：不进回收站、不可撤销，调用方不要压撤销栈。
//
// pidlBytes：ShellEntry::pidl（枚举时已经拷好的绝对 PIDL 字节）
// removedPaths：可选出参，回传「删除后核对确实已经不在」的项路径（$R 路径）。
//   任何一个删除通道返回 S_OK 都不等于每一项真的删掉了，所以删完必须逐项核对
//   存在性：只有核对到已经不在的才回传，界面只摘这些行，剩下的留在列表里可重试。
// ----------------------------------------------------------------------------
HRESULT DeleteItemsByPidls(const std::vector<std::vector<unsigned char>>& pidlBytes,
                           HWND owner,
                           std::vector<std::wstring>* removedPaths = nullptr);

// ----------------------------------------------------------------------------
// 还原结果的分类计数（回收站「还原」用）
//
// 为什么要分这么细：文件能读到、但「删除前所在的原文件夹」可能已经不存在，
// 或者原盘拔了、或者没权限建目录。这几种都得如实告诉用户，不能一声不吭跳过。
// ----------------------------------------------------------------------------
struct RestoreOutcome
{
    long long requested  = 0;   // 请求还原的项数
    long long restored    = 0;  // 原文件夹还在，直接搬回
    long long recreated   = 0;  // 原文件夹不在，新建目录后搬回
    long long noProperty  = 0;  // 读不到「原位置」属性，跳过
    long long volumeGone  = 0;  // 原文件所在盘当前不可用（U 盘拔了 / 网络盘断了），跳过
    long long noPermission = 0; // 原文件夹建不出来（没有权限等），跳过
    long long otherFailed  = 0; // 其他失败（建 Shell 项失败等），跳过
};

// ----------------------------------------------------------------------------
// 按「绝对 PIDL」批量把回收站项还原回原位置（回收站右键「还原」专用）
//
// 读每项的「原位置(DeletedFrom) + 原名」，把多个 MoveItem 攒进同一个
// IFileOperation，一次执行，整批只出一个进度框。不经过撤销栈。
//
// 原文件夹不存在时：先按原路径把整条目录链建出来，再搬回去（前提是原盘还在）。
// 原盘不在 / 建不出目录：跳过该项，计入 outcome 对应分类，交给界面说明原因。
//
// pidlBytes：ShellEntry::pidl（枚举时已经拷好的绝对 PIDL 字节）
// outcome  ：可传 nullptr；传入时把各类计数写回，供界面提示
// ----------------------------------------------------------------------------
HRESULT RestoreItemsByPidls(const std::vector<std::vector<unsigned char>>& pidlBytes,
                            HWND owner,
                            RestoreOutcome* outcome = nullptr);

// 在指定目录里新建一个文件夹，自动避开重名
// 比如目录里已有「新建文件夹」，就建「新建文件夹 (2)」
// 成功时 newFolderPath 返回新建出来的完整路径
HRESULT CreateNewFolder(const std::wstring& directory, std::wstring& newFolderPath);

// ----------------------------------------------------------------------------
// 把压缩包容器内部的一项「提取」到普通目录（也就是解出来一个真实文件）
//
// 用途：容器里双击文件要先解到临时目录再打开（和资源管理器一个做法），
// 以后"容器内复制到外部"也走这一条。
//
// 为什么不能用 IFileOperation：容器里的项（C:\a.rar\inner.txt）磁盘上不存在，
// SHCreateItemFromParsingName 对 rar/7z/tar 直接返回 0x80070002，
// 只有 SHParseDisplayName 能拿到 PIDL；拿到 PIDL 后用
// IShellFolder::BindToObject(IID_IStream) 把内容读出来，自己写文件。
//
// virtualPath    ：容器内部项的虚拟路径（C:\a.rar\sub\inner.txt）
// containerRoot  ：它所属的压缩包完整路径（C:\a.rar）——走 Shell 自动化通道要用
// relativePath   ：这一项在包内的相对路径（sub\inner.txt），决定落到目标目录的哪个子目录
// targetDirectory：解到哪个普通目录（不存在会自动建）
// partialFilePath：内容中途写到哪个文件（写完才改名成正式文件），
//                  由调用方给：调用方要盯着它的大小算进度，两边必须是同一个名字
// stagingDirectory：Shell 自动化通道（rar/7z）先把内容复制到哪个临时子目录，
//                  确认复制收尾后再挪到正式位置；同样由调用方给（进度也盯它）
// cancel         ：取消标志（可为 nullptr）。为 true 时立刻收手，
//                  半成品（中间文件 / 临时子目录）都删掉，正式文件不会出现
// error          ：失败时的原因（中文，可直接给用户看）
// 返回：解出来的真实文件完整路径；失败返回空串
// ----------------------------------------------------------------------------
std::wstring ExtractContainerEntry(const std::wstring& virtualPath,
                                   const std::wstring& containerRoot,
                                   const std::wstring& relativePath,
                                   const std::wstring& targetDirectory,
                                   const std::wstring& partialFilePath,
                                   const std::wstring& stagingDirectory,
                                   const std::atomic<bool>* cancel,
                                   std::wstring& error);

// 重命名一项（F2）
// oldPath：现在的完整路径；newName：新名字（只给名字，不带路径）
// 名字里含非法字符会直接返回失败，不弹系统框
HRESULT RenameItem(const std::wstring& oldPath, const std::wstring& newName, HWND owner);

// 给某个文件/文件夹建一个快捷方式（拖动时按住 Alt 用这个）
// targetPath：快捷方式指向的目标；linkPath：快捷方式文件本身的完整路径（以 .lnk 结尾）
HRESULT CreateShortcut(const std::wstring& targetPath, const std::wstring& linkPath);

// 递归删掉一个文件/目录，尽力而为：删不掉（被占用、无权限）就跳过，不报错弹窗。
// 只读文件会先放开属性再删。供解压取消清理和启动时的临时缓存清理复用。
void RemoveTreeBestEffort(const std::wstring& path);

} // namespace shellops
