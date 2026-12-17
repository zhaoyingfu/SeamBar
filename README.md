# SeamBar

Windows 11 沉浸式任务栏工具：隐藏原生任务栏背景，让桌面壁纸/窗口内容直通任务栏；窗口最大化时，任务栏颜色会与窗口边缘无缝衔接。

## 功能

- **透明任务栏**：通过注入 `explorer.exe` 的 XAML TAP，将任务栏背景节点（`BackgroundFill` / `BackgroundStroke` / `ScreenEdgeStroke`）的 `Opacity` 置为 0，而不破坏原有的 `AcrylicBrush`。
- **接缝染色**：检测到最大化窗口时，采样窗口与任务栏接缝处的颜色，用分层叠加窗口把任务栏渲染成窗口内容的延续，并带淡入淡出动画。
- **多显示器支持**：同时处理主任务栏 `Shell_TrayWnd` 和副屏任务栏 `Shell_SecondaryTrayWnd`，也支持顶部任务栏。
- **无痕恢复**：暂停或退出时清除属性 `Opacity`、恢复任务栏原生强调色，不修改任何系统文件。
- **托盘常驻**：右键菜单可暂停/恢复、开关开机自启、退出；双击图标快速切换启用状态。
- **自动重连**：explorer 重启或任务栏重建后可自动重新发现并注入。

## 工作原理

```
┌──────────────┐   SetWindowsHookEx(WH_CALLWNDPROC)   ┌─────────────────┐
│ SeamBar.exe  │ ───────────────────────────────────▶ │ explorer.exe    │
│  (托盘宿主)   │                                       │  └ SeamBarTap   │
│              │                                       │    (COM XAML TAP)│
│  Service     │   进程内连接 XAML Diagnostics          └────────┬────────┘
│  Overlay     │ ◀──────────────────────────────                  │
└──────┬───────┘                                       IVisualTreeService
       │ 采样接缝颜色 / 渲染叠加层                      设置背景节点 Opacity=0
       ▼
  任务栏区域（叠加窗口位于任务栏窗口之后，通过透明任务栏透出）
```

- `Tap/Tap.cpp`：驻留在 `explorer.exe` 内的 COM XAML TAP，进程内连接 XAML Diagnostics 通道，监听可视化树变化并隐藏任务栏背景节点；属性名记录在案，断开时可精确恢复。
- `App/Service.cpp`：任务栏发现、`SetWinEventHook` 事件监听、最大化窗口判定、接缝取色（按 96 段采样去噪）、动画与渲染调度、TAP DLL 释放与注入线程。
- `App/Overlay.cpp`：`WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE` 叠加窗口，使用 `UpdateLayeredWindow` 输出预乘 alpha 的渐变条。
- `App/main.cpp`：单实例互斥、托盘图标与菜单、开机自启（`HKCU\...\Run`）。

## 目录结构

```
SeamBar/
├─ App/
│  ├─ main.cpp        程序入口、托盘与自启
│  ├─ Service.h/.cpp  核心服务：注入、采样、动画
│  ├─ Overlay.h/.cpp  分层叠加窗口
│  ├─ Log.h/.cpp      日志（输出到 %LOCALAPPDATA%\SeamBar）
│  ├─ app.rc / app.manifest / SeamBar.ico
├─ Tap/
│  ├─ Tap.cpp         explorer 侧 XAML TAP
│  └─ Tap.def         导出表
├─ Common/
│  └─ TapClsid.h      共享 CLSID 与事件名
└─ build.bat          一键构建脚本
```

## 构建

### 环境要求

- Windows 11 x64
- Visual Studio 2022（或 Build Tools），安装「使用 C++ 的桌面开发」与 Windows 10/11 SDK（需要 `xamlOM.h`）

### 编译

```bat
build.bat
```

脚本会先用 `vswhere` 定位 `vcvars64.bat`，然后：

1. 编译 `Tap\Tap.cpp` 为 `build\SeamBarTap.dll`
2. 编译资源 `app.rc`（其中把 `SeamBarTap.dll` 以 `RCDATA` 资源 `100` 内嵌，图标资源 `101`）
3. 编译 `SeamBar.exe` 并链接 `user32/gdi32/shell32/ole32/dwmapi/advapi32`

产物：`build\SeamBar.exe`（单文件，TAP DLL 已内嵌，运行时释放到 `%LOCALAPPDATA%\SeamBar\tap_<hash>.dll`）。

## 使用

1. 运行 `build\SeamBar.exe`，托盘出现图标。
2. 任务栏背景变为透明；最大化任意窗口，任务栏会平滑过渡为与窗口边缘衔接的颜色。
3. 托盘图标：
   - 左键双击：暂停 / 恢复
   - 右键：暂停 / 恢复、开机自启、退出

日志位置：

- `%LOCALAPPDATA%\SeamBar\seambar.log`
- `%LOCALAPPDATA%\SeamBar\seambar-tap.log`

## 已知限制与注意事项

- 仅支持 Windows 11。TAP 依赖未公开的 XAML Diagnostics 接口（`IVisualTreeService`），系统大版本更新后可能失效。
- 注入是注入到当前会话的 `explorer.exe`，程序与 explorer 需处于同一用户会话；若 explorer 以更高权限运行则注入会失败。
- 某些全屏独占（DirectX exclusive）应用或系统 UI 变化时，接缝取色可能短暂不准，属预期行为。
- 本项目仅用于个人学习与自用，请自行评估使用风险。
