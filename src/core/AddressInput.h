// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/core/AddressInput.h
//
// 地址栏回车时的输入分类（纯逻辑，不碰注册表、不碰文件系统、不读配置）。
//
// 【为什么单独拆出来】
//   分类规则（网址 / 命令 / 路径）要能在无 UI、无系统调用的环境下跑回归测试，
//   所以这里只做"字符串长什么样"的判断；文件是否存在、PATH 能不能找到、
//   用哪个程序打开，全部留给主窗去复核。
//
// 判定顺序（开关打开时才走这套；关闭时调用方直接当目录，等价现状）：
//   1. 明显的系统/本地路径形态  → Path（不被网址、命令误判）
//      · 命名空间（::{GUID}、shell:）；
//      · 盘符 / UNC 绝对路径，且末段看不出扩展名（不含点）→ 当目录；末段含点的留命令/文档。
//   2. 网址（已知协议 / www. / 裸域名）→ Url；其中末段与常见文件后缀撞车的
//      裸域名标成 Ambiguous，交主窗先复核本地是否存在，再决定开网址还是开文件
//   3. 其余按命令行拆成 程序 + 参数 → Command（主窗再复核是不是已存在的文档）
// ============================================================================

#pragma once

#include <string>

namespace addressinput
{

// 判定出的种类
enum class Kind
{
    Url,        // 网址：url 字段是补全后的完整地址，交给默认浏览器打开
    Ambiguous,  // 裸域名但末段与文件后缀撞车：既可能是网址也可能是本地文件，
                // 主窗先在当前目录 / 绝对路径 / PATH 复核存在性，命中文件走文件，否则开网址
    Command,    // 命令 / 可执行：executable = 程序，arguments = 参数（不含程序名）
    Path        // 目录 / 路径 / 认不出：维持现状，当目录去枚举
};

// 解析结果。各字段按 kind 取用：
//   Url       → url
//   Ambiguous → url（候选网址）、executable（候选本地文件名）
//   Command   → executable、arguments
//   Path      → raw（原始输入，原样交给枚举）
struct Result
{
    Kind        kind = Kind::Path;
    std::wstring raw;          // 去首尾空白后的原始输入
    std::wstring url;          // Url/Ambiguous：补全后的完整 URL
    std::wstring executable;   // Command/Ambiguous：程序名或候选本地文件名
    std::wstring arguments;    // Command：参数部分（程序名之后的原文）
};

// 解析一行地址栏输入。
// 注意：本函数不读设置开关；开关是否生效由调用方在外面判断。
Result Parse(const std::wstring& input);

// 扩展名（含点或不含点均可）是否属于可执行 / 脚本类型。
// 用于主窗判断：已存在的这个文件是直接运行，还是按文档走「打开方式」。
bool IsExecutableExtension(const std::wstring& extension);

} // namespace addressinput
