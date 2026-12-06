// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/ui/DisplayDefaultsDialog.h
//
// 「默认显示方式」配置窗口（模态）。
//
// 一张「位置显示默认」表：每个位置单独一套 视图 / 排序 / 分组 / 固定开关。
//   · 左侧列表：全局、此电脑、控制面板、下载、回收站，以及手动添加的目录；
//   · 右侧编辑区：固定勾选 + 查看 / 排序列 / 方向 / 分组 下拉；
//   · 固定勾上后，在管理器里右键改动只临时生效，不回写本表；在本窗口改才存盘。
//
// 【即改即存】改动记在工作副本里，点「确定」一次性写回配置；「取消」丢弃。
// ============================================================================

#pragma once

#include <windows.h>

#include <string>
#include <vector>

#include "core/Settings.h"
#include "ui/CustomWindow.h"

namespace ui
{

class DisplayDefaultsDialog : public CustomWindow
{
public:
    explicit DisplayDefaultsDialog(HWND owner);
    ~DisplayDefaultsDialog();

    DisplayDefaultsDialog(const DisplayDefaultsDialog&) = delete;
    DisplayDefaultsDialog& operator=(const DisplayDefaultsDialog&) = delete;

    // 显示模态窗口。返回 true = 用户点了「确定」（配置已写回并落盘）。
    bool ShowModal();

private:
    LRESULT HandleMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) override;

    static bool EnsureClassRegistered();

    bool CreateDialogWindow();
    void CreateControls();
    void Layout();

    // 工作副本 ↔ 控件
    void ReloadList();                       // 工作副本 → 左侧列表
    void FillControlsFromSelection();        // 选中条目 → 右侧控件
    void SaveControlsToSelection();            // 右侧控件 → 选中条目
    void RefreshFixedLabel();                // 按固定勾选态刷新复选框括号说明

    // 条目显示名（内置给中文名，自定义用路径）
    static std::wstring DisplayNameOf(const core::DisplayDefault& item);
    // 该位置是否禁用排序（此电脑分组视图不参与按列排序）
    static bool SortDisabledForKey(const std::wstring& key);
    // 该位置是否禁用分组（只有普通磁盘目录参与分组）
    static bool GroupDisabledForKey(const std::wstring& key);

    void AddCustomFolder();   // 「+ 添加目录」选文件夹加入
    void RemoveSelected();    // 删除选中的自定义条目（内置不可删）
    void SaveNow();          // 工作副本 → 配置文件

    // 控件 ID
    enum ControlId
    {
        IdList = 1,
        IdFixed,
        IdView,
        IdSortColumn,
        IdSortOrder,
        IdGroup,
        IdAdd,
        IdRemove,
        IdOk,
        IdCancel
    };

    HWND m_hOwner = nullptr;

    HWND m_hList          = nullptr;
    HWND m_hFixed         = nullptr;
    HWND m_hView          = nullptr;
    HWND m_hSortColumn    = nullptr;
    HWND m_hSortOrder     = nullptr;
    HWND m_hGroup         = nullptr;
    HWND m_hAdd           = nullptr;
    HWND m_hRemove        = nullptr;
    HWND m_hOk            = nullptr;
    HWND m_hCancel        = nullptr;

    HFONT m_font = nullptr;

    std::vector<core::DisplayDefault> m_items;   // 工作副本
    int   m_selected = -1;                        // 左侧列表选中行
    bool  m_confirmed = false;
};

} // namespace ui
