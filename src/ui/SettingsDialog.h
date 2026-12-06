// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/ui/SettingsDialog.h
//
// 「设置」窗口（地址栏右边那个齿轮按钮弹出来的就是这个）。
//
// 【四块】
//   1. 查看：右键菜单图标 + 配置右键入口、同步状态 + 齿轮入口、快捷方式小箭头、
//      显示隐藏文件 / 显示受保护的系统文件。
//   2. 功能设置：启动位置下拉框 + 多功能地址栏开关（说明文字在悬停提示里）。
//   3. 窗口：多标签模式、只允许一个实例。
//   4. 注册与集成：一键注册三态总开关，联动 6 项——默认管理器、代理、Listary、
//      Shell 窗口、开机后台、接管 Win+E。
//
// 【风格】
//   和「打开方式」设置窗口一套：无边框客户区、浅灰底、右下角一个自绘关闭按钮。
//   控件只有复选框/单选是系统原生的，其余自己画。
//
// 【保存】
//   改动立即写 settings.json；注册类/快速启动类操作立刻执行，点关闭就行。
// ============================================================================

#pragma once

#include <windows.h>
#include <deque>
#include <string>

#include "ui/CustomWindow.h"

class SettingsDialog : public CustomWindow
{
public:
    SettingsDialog() = default;
    ~SettingsDialog();

    SettingsDialog(const SettingsDialog&) = delete;
    SettingsDialog& operator=(const SettingsDialog&) = delete;

    bool ShowModal(HWND owner);

    // 角标配置弹窗点过确定（套范围 / 顺序有改动），主窗口关闭设置后据此刷新当前目录
    bool OverlayConfigDirty() const { return m_overlayConfigDirty; }

    // 「默认显示方式」弹窗点过确定（视图/排序/分组/固定有改动），主窗口关闭设置后据此重套当前目录
    bool DisplayDefaultsDirty() const { return m_displayDefaultsDirty; }

private:
    LRESULT HandleMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) override;

    static bool EnsureClassRegistered();

    bool CreateDialogWindow();
    void Layout();

    void Draw(HDC dc);
    void DrawButton(HDC dc, const RECT& rect, const wchar_t* text,
                    bool hot, bool pressed, bool enabled = true);

    // 查看类复选框 → 写配置
    void ApplyCheckState();

    // 启动位置单选
    void ApplyStartupLocation();
    void PickCustomStartupFolder();
    void RefreshStartupControls();

    // 快速启动两个复选框
    void OnQuickStartToggle(int controlId);
    void RefreshQuickStart();

    // 窗口模式
    void RefreshWindowModeChecks();

    // 注册类复选框
    void OnRegistrationToggle(int controlId);
    void OnAllRegisterToggle();
    bool ApplyRegistrationAction(int controlId, bool want);
    bool IsRegistrationItemOn(int controlId);   // 读某项当前实际注册/启用状态
    void RefreshRegistrationChecks();

    // 同步状态角标：总开关联动配置按钮置灰；点「配置…」打开角标配置窗口
    void RefreshOverlayControls();
    void OnOverlayConfigButton();

    // 「默认显示方式」：打开位置视图/排序/分组记忆配置窗口
    void OnDisplayDefaultsButton();

    // 「恢复/重置」按钮：弹二选一框（是=清除所有痕迹，否=不做改动），确认后执行
    void OnRestoreButton();

    // 撤销全部系统集成（默认关联、代理、Listary 插件、Shell 窗口、后台自启、
    // Win+E）；逐项按真实状态跳过，代理/插件都未部署时不发起提权。
    // 一键注册取消勾选、清除痕迹前的撤销共用本函数。返回是否全部成功。
    bool TeardownSystemIntegration();

    // 在撤销集成基础上删除全部个人痕迹，然后退出程序。
    void PurgeAllTracesAndExit();

    static bool IsChecked(HWND check);
    static int  GetCheck(HWND check);   // 返回 BST_CHECKED / BST_UNCHECKED / BST_INDETERMINATE
    static void SetChecked(HWND check, bool checked);

private:
    HWND  m_hOwner = nullptr;
    HWND  m_hCheck = nullptr;
    HWND  m_hCheckHidden = nullptr;
    HWND  m_hCheckSystem = nullptr;
    HWND  m_hCheckAddressRun = nullptr;

    // 启动位置（下拉框）
    HWND  m_hStartupCombo = nullptr;

    // 快速启动
    HWND  m_hCheckBackground = nullptr;
    HWND  m_hCheckWinE = nullptr;

    // 窗口模式
    HWND  m_hCheckTabs = nullptr;
    HWND  m_hCheckSingleInstance = nullptr;

    // 注册与集成
    HWND  m_hCheckDefaultManager = nullptr;
    HWND  m_hCheckProxy = nullptr;
    HWND  m_hCheckListary = nullptr;
    HWND  m_hCheckShellWindow = nullptr;
    HWND  m_hCheckAllRegister = nullptr;   // 一键注册总开关（三态：全勾/全不勾/半选）

    // 悬停被截断的复选框时显示完整文字
    HWND  m_hTooltip = nullptr;
    std::deque<std::wstring> m_tipTexts;   // tooltip 文本副本（指针需长期有效）

    // 同步状态角标（Overlay）：总开关复选框 + 原生齿轮配置按钮
    HWND  m_hCheckOverlay = nullptr;
    HWND  m_hGearButton = nullptr;
    RECT  m_overlayConfigRect = {};
    bool  m_hotOverlayConfig = false;
    bool  m_pressedOverlayConfig = false;
    bool  m_overlayConfigDirty = false;
    bool  m_displayDefaultsDirty = false;

    // 快捷方式箭头：图标左下角叠系统自带小箭头的开关复选框
    HWND  m_hCheckShortcutArrow = nullptr;

    // 缩略图总开关：打开后可出图的位图文件在各档位显示内容预览
    HWND  m_hCheckThumbnails = nullptr;

    // 自定义右键菜单入口（原生按钮，点开 ContextMenuDialog）
    HWND  m_hCtxMenuButton = nullptr;

    // 「默认显示方式」入口（原生按钮，点开 DisplayDefaultsDialog）
    HWND  m_hDisplayButton = nullptr;

    HFONT m_font        = nullptr;
    HFONT m_fontTitle   = nullptr;
    HFONT m_fontSection = nullptr;

    RECT  m_closeRect  = {};
    bool  m_hotClose   = false;
    bool  m_pressedClose = false;

    // 「恢复/重置」按钮（自绘，位于关闭按钮左侧）
    RECT  m_restoreRect = {};
    bool  m_hotRestore  = false;
    bool  m_pressedRestore = false;

    bool  m_lastActionFailed = false;

    bool  m_trackingLeave = false;
};
