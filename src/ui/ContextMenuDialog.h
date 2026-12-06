// ============================================================================
// 文件管理器（自研 Explorer 替代品）
// 文件：src/ui/ContextMenuDialog.h
//
// 「自定义右键菜单」配置窗口（单列表版）。
//
//   ┌──────────────────────────────────────────────────────────────┐
//   │ [空白处] [单选文件] [单选文件夹] [多选]        ☐ 经典  ☐ 现代 │
//   ├──────────────────────────────────────────────────────────────┤
//   │ ☑ 打开                                                       │
//   │ ☑ 打开方式                                                   │
//   │ ...                                                          │
//   │ ☐ WPS Office（经典）                                         │
//   │ ☐ WPS Office（现代）                                         │
//   │ ☐ 7-Zip（经典）                                              │
//   │ ☐ 用 XXX 打开（手动）                                        │
//   │ ☑ 属性                                                       │
//   ├──────────────────────────────────────────────────────────────┤
//   │ [+ 添加程序] [- 删除] [↑] [↓] [+ 分隔线] [恢复默认]        [取消] [确定] │
//   └──────────────────────────────────────────────────────────────┘
//
// 规则：
//   · 第三方按「应用 + 经典/现代」平铺；默认不勾；设置里不展开、不预览功能。
//   · 右键菜单里只显示应用名，不显示括号；勾了经典+现代就是两条同名子菜单。
//   · 「添加程序…」是手动加一条「用 XXX 打开」，不是第三方动态组。
//   · 「删除」只删手动程序；第三方靠取消勾选。
// ============================================================================

#pragma once

#include <windows.h>

#include <string>
#include <vector>

#include "ui/CustomWindow.h"
#include "ui/MenuLayout.h"

namespace ui
{

class ContextMenuDialog : public CustomWindow
{
public:
    explicit ContextMenuDialog(HWND owner);
    ~ContextMenuDialog();

    ContextMenuDialog(const ContextMenuDialog&) = delete;
    ContextMenuDialog& operator=(const ContextMenuDialog&) = delete;

    bool ShowModal();

private:
    struct Row
    {
        enum class Kind { Builtin, Separator, ThirdParty, Manual };

        Kind         kind = Kind::Builtin;
        std::wstring id;       // Builtin：内置 ID；Manual：动作 ID
        std::wstring key;      // ThirdParty：AppSourceKey
        std::wstring appName;  // ThirdParty
        int          source = 0;   // ThirdParty：0 经典 / 1 现代
        std::wstring label;
        std::wstring note;
        std::wstring alias;    // 右键显示名别名；空 = 用默认
        int          section = 0;   // 0 内置 / 1 第三方 / 2 手动
        bool         checked = true;
    };

    LRESULT HandleMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) override;

    static bool EnsureClassRegistered();
    bool CreateDialogWindow();
    void CreateControls();
    void Layout();
    void DrawHint(HDC dc);

    // 底部自绘按钮（复用 FlatDraw 统一画法，与设置 / 批量重命名窗口同一风格）
    struct FlatButton
    {
        UINT        id = 0;
        std::wstring text;
        RECT        rect = {};
        bool        hot = false;      // 鼠标悬停
        bool        pressed = false;  // 左键按下中
        bool        primary = false;  // 蓝底主按钮（确定）
    };
    std::vector<FlatButton> m_buttons;
    bool m_trackingLeave = false;

    FlatButton* ButtonById(UINT id);
    FlatButton* ButtonAt(POINT pt);
    void DrawButton(HDC dc, FlatButton& btn);
    void ActivateButton(UINT id);
    int  MeasureButtonWidth(const std::wstring& text);

    void ReloadScene();
    void ReloadList();
    // 探测 / 列表构建期间在列表区放一行占位提示；ReloadList() 会清空重填。
    void ShowScanningPlaceholder();
    void FillListItem(int index);
    int  InsertRow(int index, Row row);
    void RemoveRow(int index);
    void Commit();
    void OnSceneChanged(MenuScene target);
    void OnSceneTabClicked(int index);
    // 跨全部四个场景批量勾选 / 取消某一来源（0 经典 / 1 现代）的第三方项。
    void ApplySourceBatch(int source, bool check);
    // 「隐藏内置项」复选框状态变化：仅刷新本窗口列表显示，不改右键菜单配置。
    void OnHideBuiltinChanged();
    // 自绘一个场景选项卡按钮。
    void DrawSceneTab(LPDRAWITEMSTRUCT dis);

    void MoveRow(int delta);
    void AddProgram();
    void AddSeparator();
    void DeleteRow();
    void RestoreDefaults();
    void Save();
    void Cancel();

    void SyncRowChecks();

    std::wstring RowAliasKey(const Row& row) const;
    std::wstring RowDefaultName(const Row& row) const;
    std::wstring RowEffectiveName(const Row& row) const;
    void BeginAliasEdit();
    void CommitAliasEdit(bool selectRow = true);
    void CancelAliasEdit();
    static LRESULT CALLBACK AliasEditSubclass(HWND hWnd, UINT msg, WPARAM wParam,
                                              LPARAM lParam, UINT_PTR id,
                                              DWORD_PTR refData);
    static LRESULT CALLBACK ListClickSubclass(HWND hWnd, UINT msg, WPARAM wParam,
                                              LPARAM lParam, UINT_PTR id,
                                              DWORD_PTR refData);

    std::wstring SceneKeyOf(MenuScene scene) const;
    std::wstring SceneTitle(MenuScene scene) const;
    // 选项卡序号 → 场景（顺序：空白处 / 单选文件 / 单选文件夹 / 多选）
    static MenuScene SceneAtTab(int index);
    int SectionOf(const Row& row) const;

    HWND m_hOwner = nullptr;
    HWND m_hSceneTabs[4] = { nullptr, nullptr, nullptr, nullptr };
    HWND m_hCheckClassic = nullptr;
    HWND m_hCheckModern = nullptr;
    HWND m_hCheckHideBuiltin = nullptr;
    HWND m_hList = nullptr;
    HWND m_hAliasEdit = nullptr;
    int  m_aliasRow = -1;
    HFONT m_font = nullptr;

    MenuLayout m_layout;
    MenuScene  m_scene = MenuScene::File;
    std::vector<Row> m_rows;
    // 仅本窗口是否隐藏内置项及其内置分隔线；默认勾选。只影响列表显示，不改右键菜单配置。
    bool m_hideBuiltin = true;
    bool m_saved = false;
};

} // namespace ui
