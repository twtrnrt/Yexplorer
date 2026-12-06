// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/shell/TraceCleanup.h
//
// 「清除本软件在电脑上的全部个人痕迹」。
//
// 只清用户数据和自己写过的注册表，不动软件本体：
//   · %APPDATA%\FileExplorer 整个目录（settings.json、打开方式账本、
//     固定项、视图记忆、批量重命名模板、历史坏档备份等）
//   · %LOCALAPPDATA%\FileExplorer 图标 / 缩略图磁盘缓存
//   · %LOCALAPPDATA%\Yexplorer 后台宿主/代理 launcher.log（目录名不同，别漏）
//   · HKCU\Software\FileExplorer 整棵注册表键（默认管理器原值备份等）
//   · %TEMP%\Yexp 压缩包解压缓存
//   · %TEMP%\FileExplorer-owner-probe-* 菜单探测崩溃残留目录
//   · exe 同目录主程序日志（由调用方关闭日志句柄后经 DeleteFileIfPresent 删）
//
// 注意：System32 代理、Listary 插件、开机自启、默认关联这些系统改动
// 不在本模块处理——它们由撤销集成流程先撤掉（提权部分见 main.cpp
// 的 --restore-system 分支）。
// ============================================================================

#pragma once

#include <string>

namespace shell
{

// 删除上面列出的全部个人痕迹。单项失败只记日志、继续清其它项；
// 返回 true 表示所有项都成功（或本来就不存在）。
bool DeleteAllUserTraces();

// 删除一个文件；不存在算成功。主程序日志需先关闭日志句柄再调用。
bool DeleteFileIfPresent(const std::wstring& filePath);

} // namespace shell
