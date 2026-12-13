// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/core/AddressInput.cpp
//
// 地址栏输入分类的实现。规则全部基于字符串，运行时不查注册表、不解析 DNS、
// 不探测文件是否存在。
// ============================================================================

#include "core/AddressInput.h"

#include <algorithm>
#include <cwctype>
#include <vector>

namespace addressinput
{
namespace
{

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

// 去掉首尾空白（空格、制表符）
std::wstring Trim(const std::wstring& s)
{
    size_t begin = 0;
    while (begin < s.size() && iswspace(static_cast<wint_t>(s[begin])))
    {
        ++begin;
    }

    size_t end = s.size();
    while (end > begin && iswspace(static_cast<wint_t>(s[end - 1])))
    {
        --end;
    }

    return s.substr(begin, end - begin);
}

// 忽略大小写判断是否以前缀开头
bool StartsWithIgnoreCase(const std::wstring& s, const std::wstring& prefix)
{
    if (s.size() < prefix.size())
    {
        return false;
    }

    for (size_t i = 0; i < prefix.size(); ++i)
    {
        if (towlower(static_cast<wint_t>(s[i])) !=
            towlower(static_cast<wint_t>(prefix[i])))
        {
            return false;
        }
    }
    return true;
}

std::wstring ToLower(std::wstring s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(
                       towlower(static_cast<wint_t>(c))); });
    return s;
}

// 字符串里是否包含指定字符集中的任意一个
bool ContainsAny(const std::wstring& s, const std::wstring& chars)
{
    return s.find_first_of(chars) != std::wstring::npos;
}

// ---------------------------------------------------------------------------
// 静态白名单 / 表（编译期定好，运行时不再查系统）
// ---------------------------------------------------------------------------

// 常见顶级域名（裸域名末段命中才算网址）。二级域名如 com.cn 末段是 cn，
// 命中这里即可，不细分二级后缀。
const wchar_t* kTldWhitelist[] = {
    L"com", L"net", L"org", L"edu", L"gov", L"mil", L"int",
    L"cn", L"io", L"co", L"dev", L"app", L"xyz", L"info", L"biz",
    L"cc", L"tv", L"me", L"us", L"uk", L"de", L"jp", L"kr", L"fr",
    L"ru", L"au", L"ca", L"in", L"nl", L"se", L"it", L"pl", L"ai",
    L"top", L"vip", L"site", L"online", L"shop", L"club", L"wang"
};

// 与常见文件后缀撞车的域名后缀：既能当网址，本地也可能有同名程序 / 文档 / 源码。
// 纯逻辑层标成 Ambiguous，主窗先复核本地是否存在，再决定开网址还是开文件。
//   com —— DOS/Windows 可执行程序
//   cc  —— C++ 源文件
//   pl  —— Perl 脚本
//   ai  —— Adobe Illustrator 文档
const wchar_t* kAmbiguousExtensions[] = {
    L"com", L"cc", L"pl", L"ai"
};

// 可执行 / 脚本后缀。命令首段带这些后缀时，明确按程序对待。
const wchar_t* kExecutableExtensions[] = {
    L"exe", L"com", L"bat", L"cmd", L"msi", L"msp", L"msu", L"scr",
    L"ps1", L"vbs", L"js", L"jse", L"wsf", L"wsh", L"lnk", L"url",
    L"pif", L"reg", L"cpl", L"ahk", L"py", L"sh"
};

bool InList(const std::wstring& value, const wchar_t* const* list, size_t count)
{
    const std::wstring lower = ToLower(value);
    for (size_t i = 0; i < count; ++i)
    {
        if (lower == list[i])
        {
            return true;
        }
    }
    return false;
}

// 单个域名标签是否合法：字母 / 数字 / 连字符，不以连字符开头结尾
bool ValidLabel(const std::wstring& label)
{
    if (label.empty() || label.size() > 63)
    {
        return false;
    }
    if (label.front() == L'-' || label.back() == L'-')
    {
        return false;
    }
    for (wchar_t c : label)
    {
        const bool ok = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
                        (c >= L'0' && c <= L'9') || (c == L'-');
        if (!ok)
        {
            return false;
        }
    }
    return true;
}

// 看起来像裸域名：example.com、www.example.co.jp 这类（不带协议、不带路径）
bool LooksLikeDomain(const std::wstring& host)
{
    // 域名里不该出现空格、路径分隔符、端口冒号、查询参数等
    if (ContainsAny(host, L" \\ /:?#@%&="))
    {
        return false;
    }

    const size_t dot = host.find(L'.');
    if (dot == std::wstring::npos || dot == 0 || dot == host.size() - 1)
    {
        return false;
    }

    // 按点分段
    std::vector<std::wstring> labels;
    size_t start = 0;
    while (start <= host.size())
    {
        size_t next = host.find(L'.', start);
        if (next == std::wstring::npos)
        {
            labels.push_back(host.substr(start));
            break;
        }
        labels.push_back(host.substr(start, next - start));
        start = next + 1;
    }

    if (labels.size() < 2)
    {
        return false;
    }

    const std::wstring tld = ToLower(labels.back());

    // 末段必须命中 TLD 白名单；像 pdf/jpg/txt 这类扩展名本就不在白名单里，
    // 自然不会被当成域名，无需再单独维护一份扩展名排除表。
    if (!InList(tld, kTldWhitelist,
                sizeof(kTldWhitelist) / sizeof(kTldWhitelist[0])))
    {
        return false;
    }

    for (const std::wstring& label : labels)
    {
        if (!ValidLabel(label))
        {
            return false;
        }
    }
    return true;
}

// 已知协议前缀（http/https/ftp/file 走 //，mailto 直接冒号）
bool HasKnownScheme(const std::wstring& text)
{
    static const wchar_t* kSchemes[] = {
        L"http://", L"https://", L"ftp://", L"file://", L"mailto:"
    };
    for (const wchar_t* scheme : kSchemes)
    {
        if (StartsWithIgnoreCase(text, scheme))
        {
            return true;
        }
    }
    return false;
}

// 是不是系统命名空间特殊路径（整条当路径，不被网址、命令误吃）。
// 普通盘符 / 反斜杠路径不在这里拦：命令参数里常会带 C:\...，整条否决会误伤命令；
// 路径形态是否存在、是目录还是文件，交给主窗在文件系统上复核。
bool IsNamespacePath(const std::wstring& text)
{
    // 命名空间 GUID：::{20D04FE0-...}
    if (text.compare(0, 2, L"::") == 0)
    {
        return true;
    }

    // shell: 特殊路径
    if (StartsWithIgnoreCase(text, L"shell:"))
    {
        return true;
    }

    return false;
}

// 是不是盘符绝对路径（C:\…）或 UNC 路径（\\服务器\…）。
bool IsAbsolutePathLike(const std::wstring& s)
{
    const bool driveAbsolute = s.size() >= 2 && s[1] == L':' &&
        ((s[0] >= L'A' && s[0] <= L'Z') ||
         (s[0] >= L'a' && s[0] <= L'z'));
    const bool uncAbsolute = s.size() >= 2 &&
        s[0] == L'\\' && s[1] == L'\\';
    return driveAbsolute || uncAbsolute;
}

// 取最后一个路径分隔符（\ 或 /）之后的末段（目录名 / 文件名）；
// 没有分隔符时返回整条。盘根 W:\ 的末段为空串。
std::wstring LastSegment(const std::wstring& s)
{
    const size_t pos = s.find_last_of(L"\\/");
    if (pos == std::wstring::npos)
    {
        return s;
    }
    return s.substr(pos + 1);
}

// ---------------------------------------------------------------------------
// 命令行拆分：首段为程序，其余为参数；支持双引号包裹带空格的路径
// ---------------------------------------------------------------------------

struct SplitCommand
{
    std::wstring program;   // 去引号后的首段
    std::wstring arguments; // 程序名之后的原文（保留用户写法，不重组引号）
};

SplitCommand SplitCommandLine(const std::wstring& line)
{
    SplitCommand result;

    std::vector<std::wstring> argv;
    std::wstring current;
    bool inQuote = false;

    for (size_t i = 0; i < line.size(); ++i)
    {
        const wchar_t c = line[i];
        if (c == L'"')
        {
            inQuote = !inQuote;
            continue; // 引号本身不进 token
        }
        if (!inQuote && iswspace(static_cast<wint_t>(c)))
        {
            if (!current.empty())
            {
                argv.push_back(current);
                current.clear();
            }
            continue;
        }
        current.push_back(c);
    }
    if (!current.empty())
    {
        argv.push_back(current);
    }

    if (argv.empty())
    {
        return result;
    }

    result.program = argv.front();

    // 参数取原文里首段结束位置之后的部分，避免重新拼接引号时出错
    size_t programLen = argv.front().size();
    // 首段若带引号，原文长度要把引号算回去
    bool quoted = !line.empty() && line[0] == L'"';
    size_t consumed = quoted ? programLen + 2 : programLen;

    size_t argStart = consumed;
    while (argStart < line.size() &&
           iswspace(static_cast<wint_t>(line[argStart])))
    {
        ++argStart;
    }
    result.arguments = line.substr(argStart);

    return result;
}

} // namespace

// ============================================================================
// 对外入口
// ============================================================================

bool IsExecutableExtension(const std::wstring& extension)
{
    std::wstring ext = ToLower(extension);
    if (!ext.empty() && ext.front() == L'.')
    {
        ext.erase(0, 1);
    }
    return InList(ext, kExecutableExtensions,
                  sizeof(kExecutableExtensions) / sizeof(kExecutableExtensions[0]));
}

Result Parse(const std::wstring& input)
{
    Result out;
    out.raw = Trim(input);

    if (out.raw.empty())
    {
        out.kind = Kind::Path;
        return out;
    }

    // 1. 系统命名空间特殊路径（::{GUID}、shell:）→ 维持目录枚举
    if (IsNamespacePath(out.raw))
    {
        out.kind = Kind::Path;
        return out;
    }

    // 2. 网址
    if (HasKnownScheme(out.raw))
    {
        out.kind = Kind::Url;
        out.url = out.raw;
        return out;
    }

    if (StartsWithIgnoreCase(out.raw, L"www."))
    {
        out.kind = Kind::Url;
        out.url = L"https://" + out.raw;
        return out;
    }

    if (LooksLikeDomain(out.raw))
    {
        out.url = L"https://" + out.raw;

        // 末段与常见文件后缀撞车（com/cc/pl/ai）：标成歧义，主窗先复核本地
        // 是否存在同名文件 / 目录，命中走文件，命中不了才开网址。
        const size_t dot = out.raw.rfind(L'.');
        const std::wstring tld = ToLower(out.raw.substr(dot + 1));
        if (InList(tld, kAmbiguousExtensions,
                   sizeof(kAmbiguousExtensions) / sizeof(kAmbiguousExtensions[0])))
        {
            out.kind = Kind::Ambiguous;
            out.executable = out.raw;
        }
        else
        {
            out.kind = Kind::Url;
        }
        return out;
    }

    // 3. 盘符 / UNC 绝对路径：末段看不出扩展名（不含点）就直接当目录枚举，
    //    不在主线程做磁盘属性探测，避免首次进入掉线网络盘时主线程被 SMB 超时卡住；
    //    末段含点的仍按命令 / 文档交主窗复核存在性、类型。
    if (IsAbsolutePathLike(out.raw))
    {
        const std::wstring segment = LastSegment(out.raw);
        if (segment.find(L'.') == std::wstring::npos)
        {
            out.kind = Kind::Path;
            return out;
        }
        // 末段含点：落到下面的命令拆分，走原有复核路线。
    }

    // 4. 其余按命令行拆成 程序 + 参数；文件存在性留给主窗复核
    const SplitCommand cmd = SplitCommandLine(out.raw);
    if (cmd.program.empty())
    {
        out.kind = Kind::Path;
        return out;
    }

    out.kind = Kind::Command;
    out.executable = cmd.program;
    out.arguments  = cmd.arguments;
    return out;
}

} // namespace addressinput
