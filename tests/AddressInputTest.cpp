// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：tests/AddressInputTest.cpp
//
// 地址栏输入分类的纯函数回归：网址 / 命令 / 命名空间路径。
// 只测字符串判定，不启动程序、不读写 %APPDATA%、不碰注册表。
//
// 编译方式见 tools/run-address-input-tests.ps1。
// ============================================================================

#include "core/AddressInput.h"

#include <cstdio>
#include <string>

namespace
{

int g_failures = 0;

void Check(bool ok, const char* what)
{
    if (!ok)
    {
        std::printf("FAIL: %s\n", what);
        ++g_failures;
    }
}

const char* KindName(addressinput::Kind kind)
{
    switch (kind)
    {
    case addressinput::Kind::Url:     return "Url";
    case addressinput::Kind::Command: return "Command";
    case addressinput::Kind::Path:    return "Path";
    }
    return "?";
}

void ExpectUrl(const std::wstring& input, const std::wstring& expectUrl)
{
    const addressinput::Result r = addressinput::Parse(input);
    Check(r.kind == addressinput::Kind::Url,
          "expected Url");
    Check(r.url == expectUrl, "url completed correctly");
}

void ExpectCommand(const std::wstring& input, const std::wstring& expectProgram)
{
    const addressinput::Result r = addressinput::Parse(input);
    Check(r.kind == addressinput::Kind::Command, "expected Command");
    Check(r.executable == expectProgram, "program parsed correctly");
}

void ExpectPath(const std::wstring& input)
{
    const addressinput::Result r = addressinput::Parse(input);
    Check(r.kind == addressinput::Kind::Path, "expected Path");
}

void ExpectAmbiguous(const std::wstring& input, const std::wstring& expectUrl)
{
    const addressinput::Result r = addressinput::Parse(input);
    Check(r.kind == addressinput::Kind::Ambiguous, "expected Ambiguous");
    Check(r.url == expectUrl, "ambiguous url completed correctly");
    Check(r.executable == input, "ambiguous candidate name kept");
}

// ---- 网址 ----
void TestUrlSchemes()
{
    ExpectUrl(L"https://www.example.com/a?x=1", L"https://www.example.com/a?x=1");
    ExpectUrl(L"http://b.com", L"http://b.com");
    ExpectUrl(L"ftp://fileserver.cn", L"ftp://fileserver.cn");
    ExpectUrl(L"mailto:a@b.com", L"mailto:a@b.com");
}

void TestUrlAutoComplete()
{
    ExpectUrl(L"www.example.com", L"https://www.example.com");
    ExpectUrl(L"sub.example.co.jp", L"https://sub.example.co.jp");
    ExpectUrl(L"my-blog.dev", L"https://my-blog.dev");
    ExpectUrl(L"example.net", L"https://example.net");
}

// ---- 歧义后缀：既是候选网址也是候选本地文件，主窗复核存在性 ----
void TestAmbiguous()
{
    ExpectAmbiguous(L"example.com", L"https://example.com");
    ExpectAmbiguous(L"source.cc", L"https://source.cc");
    ExpectAmbiguous(L"script.pl", L"https://script.pl");
    ExpectAmbiguous(L"art.ai", L"https://art.ai");
}

// ---- 命名空间 / 特殊路径：整条当路径 ----
void TestNamespacePath()
{
    ExpectPath(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}");
    ExpectPath(L"shell:RecycleBinFolder");
    ExpectPath(L"");
}

// ---- 盘符 / UNC 绝对路径：末段无点当目录，末段有点走命令/文档 ----
void TestAbsolutePath()
{
    // 盘根 / 共享根：末段为空，当目录放行
    ExpectPath(L"W:\\");
    ExpectPath(L"\\\\server\\share\\");

    // 末段看不出扩展名（不含点）：当目录放行，不做主线程属性探测
    ExpectPath(L"D:\\tools\\report");
    ExpectPath(L"\\\\server\\share\\dir");

    // 末段含点：文件 / 程序，走原有命令路线复核
    ExpectCommand(L"D:\\docs\\a.pdf", L"D:\\docs\\a.pdf");
    ExpectCommand(L"D:\\tools\\x.exe", L"D:\\tools\\x.exe");
    ExpectCommand(L"\\\\server\\share\\dir\\file.pdf", L"\\\\server\\share\\dir\\file.pdf");
}

// ---- 命令 ----
void TestCommand()
{
    ExpectCommand(L"notepad", L"notepad");
    ExpectCommand(L"notepad C:\\a.txt", L"notepad");
    ExpectCommand(L"app.exe --help", L"app.exe");
    ExpectCommand(L"\"C:\\Program Files\\app.exe\" arg",
                  L"C:\\Program Files\\app.exe");
    ExpectCommand(L"report.pdf", L"report.pdf");
}

// ---- 不该被当成域名的输入 ----
void TestNotDomain()
{
    // 末段是常见扩展名（不在 TLD 白名单）：按文件名 / 命令走，不补 https://
    ExpectCommand(L"照片.jpg", L"照片.jpg");
    ExpectCommand(L"notes.txt", L"notes.txt");

    // 末段不是白名单 TLD
    ExpectCommand(L"192.168.1.1", L"192.168.1.1");
    ExpectCommand(L"a.b.c", L"a.b.c");
}

} // namespace

int main()
{
    TestUrlSchemes();
    TestUrlAutoComplete();
    TestAmbiguous();
    TestNamespacePath();
    TestAbsolutePath();
    TestCommand();
    TestNotDomain();

    if (g_failures != 0)
    {
        std::printf("\n%d failure(s)\n", g_failures);
        return 1;
    }

    std::printf("AddressInputTest: all passed\n");
    return 0;
}
