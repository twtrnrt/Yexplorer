# 方案 A：大批量文件操作提前起进度框（执行单）

> 状态：**已搁置（同线程注入外部框实测不通，代码已撤回基线 d38d9a9）**。本文留作排查记录，避免下次重复踩坑。
> 目标：复制 / 移动 / 删除大批量文件时，进度框在"准备段"就提前亮出来，避免用户以为操作没成功。
> 前置：方案 B（枚举存 PIDL）已评估回退，不并入本轮。

### 实测结论（2026-12-12）

- 做法：`DeleteItems` 注入手动外部 `IOperationsProgressDialog`，>300 项 `StartProgressDialog` 后 `SetProgressDialog` 交给 `IFileOperation`，准备段 `PDM_INDETERMINATE`。
- 实测现象：删除到回收站只弹"正在处理"，**进度条不刷新**；永久删除（未注入，走系统默认框）进度表现与本轮无关。
- 根因（与 SDK 备注一致）：进度框起在后台作业线程、与 `PerformOperations` **同线程**，进度更新消息发不出来。SDK 要求框在与文件操作不同的线程。
- 未验证：改成独立线程的正规架构能否走通——`SetProgressDialog` 是官方接口，理论可行；但公开文档无完整示例、工程无跨线程传 COM 框接口先例，进度谁喂、是否双框均未确认。社区可参考实现极少。
- 处置：本轮外部框接入已全部撤回，恢复系统默认进度框；回归 Release/Debug 0 错误，规则 400 条、两个 e2e 全过，日志 0 error。
- 备选方向（未开工）：放弃注入原生框，走轻量反馈——准备段先在状态栏/任务栏显示"正在准备 N 项…"（现有 `PasteProgressBar` 机制可复用），不碰跨线程 COM。

## 目录

1. 现象与根因
2. 已核实的系统机制
3. 拍板口径
4. 分期执行单
5. 风险与兜底清单
6. 本期范围排除

---

## 1. 现象与根因

### 1.1 现象
选中几千项做粘贴 / 删除 / 移动时，要等比较久进度框才浮出来；这段时间界面没有任何反馈，容易被误认为操作没成功。文件越多、框起得越晚。

### 1.2 根因
- 现有操作全部走 `IFileOperation`，**进度框是系统在 `PerformOperations()` 内部才弹出的**。
- `Perform` 之前的准备段：建操作实例、造壳数组（`IShellItemArray`）、逐项登记 Copy/Move/DeleteItem，全程框外无反馈。
- 分段计时（日志 `[复制计时]/[移动计时]/[删除计时]/[永久删除计时]`）：同目录复制 1616 项准备段约 2422ms；删除 1947 项打包约 1261ms；移动 1947 项约 1341ms；永久删除 1784 项约 1229ms。

## 2. 已核实的系统机制

### 2.1 外部进度框可注入
`IFileOperation::SetProgressDialog(IOperationsProgressDialog* popd)` 是官方接口，允许把我们自己创建的原生进度框交给它；`PerformOperations` 期间复用这个框，不再另弹一个（待阶段 0 实测确认）。

### 2.2 进度框对象与接口
- 进度框对象即系统 `CLSID_ProgressDialog`，GUID `F8383852-FCD3-11d1-A6B9-006097DF5BD4`（SDK `ShlGuid.h`），`CoCreateInstance(…, CLSCTX_INPROC_SERVER, …)`。
- 创建后 `QueryInterface` 取 `IOperationsProgressDialog`。
- 关键方法：`StartProgressDialog(hwndOwner, flags)`、`StopProgressDialog()`、`SetMode(PDMODE)`、`UpdateProgress(…)`、`UpdateLocations(…)`、`GetOperationStatus(…)`。
- 不确定进度模式：`PDM_INDETERMINATE`（准备段"准备中"用）；操作进行：`PDM_RUN`。

### 2.3 线程约束（本方案最大风险点）
SDK 文档原话：进度框必须创建在**与文件操作不同的线程**；同线程下进度消息最多按资源允许发送，甚至根本发不出来，进度条可能不刷新。

现状：`PerformOperations` 跑在后台 STA 线程（`StartFileOperation` 的作业线程），主线程是 UI 线程。框不能在这个后台线程里起，必须安排在另一个线程。

## 3. 拍板口径

- **A1 接入范围**：先只接**普通删除（进回收站）**一条线跑通框架；验收后再依次套复制 / 移动 / 永久删除 / 回收站删除 / 还原。
- **A2 小批量阈值**：选中项 **≤300** 走系统默认进度框；**>300** 才注入手动提前起框，避免一两项秒完还闪一下框。
- **A3 线程安排**：先做最小实验验证"UI 线程起/停框、后台作业线程跑 Perform"能否直接工作；跨线程传框指针不稳时，再改独立进度框线程。

## 4. 分期执行单

### 阶段 0：最小实验（线程模型先验证，不改正式行为）
- 目标：确认注入外部框后，`Perform` 是否只弹一个框、进度是否刷新、取消是否可用、跨线程传框指针是否需要封送。
- 验证项：
  1. 框在 UI 线程 `StartProgressDialog`，后台作业线程 `SetProgressDialog` + `PerformOperations`；
  2. 观察：是否单框、进度条刷新、取消按钮生效、无残留框；
  3. 若跨线程裸指针有问题，记录现象，改用独立进度框线程（框线程负责 Start/Stop，操作线程负责 Perform）。
- 产出：确定正式线程结构，再进阶段 1。

### 阶段 1：删除线接入进度框（先只接普通删除）
- **1.1 进度框封装**（`ShellOperations.cpp` 匿名命名空间内）：
  - 创建：`CoCreateInstance(CLSID_ProgressDialog)` → QI `IOperationsProgressDialog` → `StartProgressDialog(owner, PROGDLG_NORMAL)`。
  - 关闭：RAII / 作用域兜底，函数任意退出路径（成功、失败、早退）都 `StopProgressDialog()`，不残留。
- **1.2 阈值判定**：`paths.size() <= 300` 不注入，走系统默认框；`>300` 才创建并 `operation->SetProgressDialog(popd)`。
- **1.3 接入位置**：`DeleteItems` 内，`CreateFileOperation` 成功之后、打包项之前；准备段 `SetMode(PDM_INDETERMINATE)`，`Perform` 期间由系统驱动进度。
- **1.4 兜底**：框创建失败不阻断操作，退回系统默认框；日志记录注入成功 / 失败。

### 阶段 2：验收后套入其余操作线
- 复用阶段 1 同一封装与阈值，依次接入：`CopyItems`、`MoveItems`、`DeleteItemsPermanently`、`DeleteItemsByPidls`、`RestoreItemsByPidls`。
- 每条线接入后核对：取消、部分失败、撞名冲突框、撤销记账行为与现状一致。

## 5. 风险与兜底清单

| 编号 | 风险 | 兜底 / 对策 |
|---|---|---|
| R1 | 跨线程传框指针需要 COM 封送，裸指针不安全 | 阶段 0 实验验证；不稳则独立框线程或 `CoMarshalInterThreadInterfaceInStream` 封送 |
| R2 | 注入外部框后系统仍另弹一个框，出现双框 | 阶段 0 确认；若重复，检查是否漏传 `SetProgressDialog` 或框线程不对 |
| R3 | 准备段框不刷新 / 卡住 | 用 `PDM_INDETERMINATE`；核对框线程与操作线程分离 |
| R4 | 取消按钮不生效 | 核对 `GetOperationStatus`/`IsCanceled` 读取；沿用现有 `OpResult.aborted` 采集口径 |
| R5 | 永久删除确认框、撞名冲突框与进度框错位 | 接入后逐条实测；确认框仍由 `IFileOperation` 在 `Perform` 内弹，进度框不挡 |
| R6 | 阈值边界小批量闪框 | 300 为界；实测确认 ≤300 不出现手动框 |
| R7 | 异常路径框残留不关闭 | RAII 兜底 Stop；回归覆盖失败 / 取消路径 |

## 6. 本期范围排除

- 不回切方案 B（枚举存 PIDL）；打包解析仍走现状路径通道。
- 自定义进度框标题 / 动画 / 文案：本期沿用系统默认。
- 版本号、打包 dist、打 tag：日常提交不涉及。
