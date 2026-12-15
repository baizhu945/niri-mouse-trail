# mouse-trail

为 Wayland 合成器（niri、Sway、Hyprland 等）打造的流星状光标拖尾叠加层，基于 wlr-layer-shell 与 Cairo 构建。

[English](README.md)

![版本](https://img.shields.io/badge/version-0.14.0-blue)

> **指针输入：** 拖尾通常允许点击穿透。前台捕获期间，绘制层可能截获窗口上的点击、改变指针焦点或打断拖拽。捕获没有超时限制，直到收到有效的指针事件或被取消才会结束。若不能接受这种干扰，可设置 `foreground_capture=off` 或使用 `--foreground-capture off`（默认开启）。独立的桌面校准表面在露出时仍可能截获壁纸的点击；`mouse-trail-ctl hide` 会关闭两个表面的输入。

---

## 系统要求

使用 mouse-trail 前请确保满足以下条件：

- **Wayland 合成器** 支持 `wlr-layer-shell-unstable-v1`（niri、Sway、Hyprland、River 等）
- **Linux evdev 权限**：进程需要能读取 `/dev/input/event*` 中的指针设备。如果系统通过 `input` 组授予读取权限，可按下例加组（这也可能允许读取其他用户的输入）：
  ```bash
  sudo usermod -aG input $USER
  # 重新登录后生效
  ```
- 建议使用 **`flat` 加速配置** 以减少位置偏差。在 niri 中设置：
  ```kdl
  mouse {
      accel-profile "flat"
  }
  ```
- **evtest**（可选，用于调试输入设备）：`nix-shell -p evtest`
- **手动编译依赖**：`wayland`、`wayland-protocols`、`wlroots`、`cairo`、`libevdev`、`libudev`、`json-c`（Nix：`json_c`）、`pkg-config`、`gcc`

---

## 关于本项目

**mouse-trail** 在透明叠加层上渲染一条渐隐的彗星状轨迹，跟随鼠标光标。支持多显示器、实时颜色切换、透明度控制、拖尾宽度/速度可调、HSL 彩虹变色循环，以及自动主题色同步。

> **本项目主要由 [GPT 5.6](https://openai.com/) 开发与调试，人工在 NixOS + niri 环境上进行测试验证。** 全部 C 代码、协议绑定、bug 修复均由 AI 辅助迭代生成。人类贡献者负责在双屏 HiDPI（1.77× / 1.60× 分数缩放）环境下实地测试，发现边界情况，并指导调试过程。

---

## 特性

- **流星尾迹**：头部亮且宽，尾部随 t³ 渐隐、(1−t)² 渐细
- **两种视觉风格**：流畅彗星线（默认）或离散渐隐小球（可配置）
- **多显示器**：为每个输出创建独立的 layer surface
- **输入设备热插拔**：通过 udev 监视指针设备的接入和移除，无需重启覆盖层；失效句柄立即撤销监听，并定期重试恢复设备
- **实时控制**：通过 Unix socket 实时切换颜色、宽度、透明度、速度
- **HSL 彩虹循环**：连续彩虹色拖尾，可调节循环速度
- **光标校准**：根据 Wayland 指针事件确认实际屏幕与屏内坐标；在前台捕获期间，也能在窗口上方定位。

- **静止渐隐**：按 `length` 设置的毫秒数淡出。
- **位移估算**：按完整的 Linux evdev 位移报告更新位置估计，并将其限制在屏幕边界内。

- **配置文件**：`~/.config/mouse-trail/config`，支持 `import=` 引入外部配置
- **主题同步**：自动读取 noctalia 壁纸颜色，实现全局主题一致
- **Toggle 脚本**：`mouse-trail-toggle` 一次运行开启，再次运行关闭，可绑定快捷键
- **日志系统**：带时间戳的 debug/info/warn/error 日志输出，便于诊断

---

## 安装

### NixOS / home-manager

在你的 home-manager imports 中添加模块：

```nix
# ~/.config/home-manager/home.nix
{
  imports = [
    ./mouse-trail/mouse-trail.nix
  ];
}
```

然后重建：

```bash
home-manager switch
```

这将安装 `mouse-trail`、`mouse-trail-toggle`、`mouse-trail-ctl` 和 `mouse-trail-sync-theme`。

### 手动编译

```bash
# 依赖：wayland, wayland-protocols, wlroots, cairo, libevdev, libudev, json-c, pkg-config, gcc
make
```

生成的可执行文件为 `./mouse-trail`。

`make test` 无需桌面或输入设备，覆盖轨迹、evdev 报告、跨输出重定位、前台捕获与释放、三种原生 IPC 和 Wayland 激活窗口通知，以及缓冲区残影回归测试。`make input-probe`
会另外以只读方式打开有权限的输入设备，不创建覆盖层、不注入鼠标或按键；
报告区间 CPU 占用，并检查退出后是否释放全部文件描述符。
实际拔插设备的测试仍需在硬件上进行。

---

## 使用方法

### 快速开始

```bash
mouse-trail-toggle          # 启动（再次运行即停止）
mouse-trail-ctl help        # 列出所有控制命令
```

### Toggle（快捷键绑定）

niri 绑定示例：

```
Mod+Ctrl+T { spawn-sh "mouse-trail-toggle"; }
```

### 运行时控制

```bash
mouse-trail-ctl color ff6b6b        # 设置颜色（十六进制，可带或不带 #）
mouse-trail-ctl alpha 0.5           # 设置透明度（0-1）
mouse-trail-ctl width 12            # 设置头部半径（像素）
mouse-trail-ctl speed 300           # 设置拖尾持续时间（毫秒）
mouse-trail-ctl color-cycle on      # 开启 HSL 彩虹循环
mouse-trail-ctl color-cycle off     # 关闭
mouse-trail-ctl show                # 显示拖尾
mouse-trail-ctl hide                # 隐藏拖尾
mouse-trail-ctl warp                # 在光标跳转后重新定位，不移动光标
mouse-trail-ctl help                # 显示所有命令及默认值
```

### 如何检测切屏

Wayland 核心协议没有全局光标跳转事件。以下可选通知只提示**何时重新定位**，不提供光标落点。无需按合成器改写 mouse-trail 配置。

| 环境 | 通知或线索 |
|---|---|
| niri | 通过 `NIRI_SOCKET` 事件流检测焦点所在输出的变化。 |
| Sway 或兼容 Sway IPC 的 Wayland 合成器 | 通过 `SWAYSOCK`（或经同一 Wayland 服务端身份核验的 `I3SOCK`）获取工作区焦点事件与工作区快照，检测焦点是否切换到另一屏；不适用于 i3/X11。 |
| Hyprland | 从 `$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/.socket2.sock` 接收 `focusedmon` 事件，检测焦点屏幕变化。 |
| 无可用原生通知 | 若合成器提供 `zwlr_foreign_toplevel_manager_v1`，且能明确判定激活窗口完全位于另一输出，则将其作为切屏线索。空工作区、跨屏或在所有工作区显示的窗口、激活状态不明确以及未改变激活窗口的跳转都可能漏报。 |
| 任一受支持的合成器 | 在跳转完成后显式调用 `mouse-trail-ctl warp`。 |

若跳转落在窗口上方且没有相应通知，请在切屏或光标跳转动作的**完成回调**中，确认光标已移动后运行：

```sh
mouse-trail-ctl warp
```

例如，若切屏命令会同步等待动作完成，可在 shell 包装脚本中使用 `"$@" && mouse-trail-ctl warp`，将切屏命令及其参数传给脚本。若命令提前返回，请改用完成事件。检测过程不解析快捷键、不保存窗口标题，也不猜测坐标。

### 命令行选项

```
mouse-trail --help

选项：
  --config PATH       配置文件路径（默认：~/.config/mouse-trail/config）
  --device PATH       额外指定的输入设备（仍保留自动检测）
  --kbd-device PATH    已弃用；仅为兼容而接受此参数，不起作用
  --calibration-layer background|bottom  桌面校准层（默认：background）
  --foreground-capture on|off  允许在窗口上方等待指针事件以定位光标（默认：on）
  --guard-outputs on|off  已弃用；仅为兼容而接受，不起作用
  --color RRGGBB      拖尾颜色（默认：ffffff）
  --alpha N           透明度 0-1（默认：1.0）
  --width N           头部半径（像素，默认：8）
  --length N          拖尾持续时间（毫秒，默认：500）
  --min-speed N       静止检测阈值（像素，默认：2）
  --smooth-factor N   按时间平滑历史轨迹的系数 0-1（默认：0.6）
  --color-cycle on|off
  --cycle-speed N     彩虹循环周期（秒，默认：5）
  --socket PATH       控制 socket 路径
  --log-level debug|info|warn|error（默认：info）
  --log-file PATH     日志文件（默认：stderr）
  --ctl "CMD"         向运行中的实例发送命令后退出
```

### 配置文件

默认路径：`~/.config/mouse-trail/config`

```ini
# 光标拖尾配置
# 使用 import=path 引入其他配置文件

color=80c8ff
alpha=1.0
width=8
length=500
min_speed=2
smooth_factor=0.6
calibration_layer=background
foreground_capture=on
color_cycle=off
cycle_speed=5
trail_style=comet
import=/path/to/theme.conf
```

---

## 配置与环境说明

### `remove-without-permission` → `rm`

如果你在**原作者 NixOS 环境之外**的系统上使用本项目，需要将 `mouse-trail/mouse-trail.nix` 中的 `remove-without-permission` 替换为 `rm`。

**原因：** 原作者系统上安装了一个交互式的 `rm` 封装器，因此使用自定义的 `remove-without-permission` 脚本来绕过它。大多数用户的系统没有这个封装器，直接使用 `rm` 即可正常工作。

修改方法，将 `mouse-trail.nix` 中以下行：

```diff
-        remove-without-permission -f "$PIDFILE" "$SOCK"
+        rm -f "$PIDFILE" "$SOCK"
```

（toggle 脚本中出现两次。）

---

## 设计说明

### Wayland 安全模型与光标位置精度的权衡

Wayland 刻意阻止客户端查询全局光标位置。这是一项安全特性——恶意客户端不应在用户不知情的情况下追踪光标。然而，这对光标拖尾特效造成了根本性挑战：拖尾本质上需要知道光标在哪里。

### 哪些表面会接收输入？

每个输出有两个全屏表面：

| 表面 | 输入行为 |
|---|---|
| `mouse-trail`（Overlay 层） | 绘制拖尾，通常输入区域为空。前台捕获期间，所有可参与捕获的绘制层同时将各自的整个输出作为输入区域。 |
| `mouse-trail-calibration`（默认 Background 层） | 静态透明表面。显示时，未被遮挡的区域可接收输入。根据 `wl_pointer.enter` 或 `wl_pointer.motion` 确定所在输出和局部坐标。`hide` 将其输入区域也清空。 |

启动时（包括首个支持指针的 Wayland seat 就绪时）、收到上表所述切屏通知或线索时，或显式执行 `warp` 时，前台捕获会同时开启所有可用绘制层的整个输入区域。键盘焦点和指针不一定在同一屏。绘制层或桌面校准表面收到的首个真实、坐标在表面范围内的 `wl_pointer.enter` 或 `wl_pointer.motion` 事件决定输出和光标位置，并立即清空**所有绘制层**的输入区域。不猜测屏幕中心、不设置中心校准环，也不重启进程。

若光标被隐藏、锁定，或其他客户端仍持有指针抓取，可能收不到上述事件。捕获会一直等待：没有捕获超时，也没有定时重试。在收到有效事件或取消捕获前，点击都可能被截获。

隐藏拖尾、禁用前台捕获、失去指针 seat 或退出进程都会取消捕获。`hide` 还会清空桌面校准表面的输入区域。`show` 只恢复被动校准；此时如需前台捕获，请显式执行 `warp`。普通的 evdev 队列溢出（`SYN_DROPPED`）不会触发前台捕获。非活动屏幕上绝不会常驻输入守卫；旧配置 `guard_outputs=on|off` 不起作用。

**如何选层：** `background` 位于 Bottom 层和常见窗口、面板之下。校准表面与 Background 壁纸同层时，两者上下顺序没有跨合成器的保证。可接收输入的壁纸若在校准表面上方，可能挡住校准；反之，校准表面收到 `wl_pointer` 悬停事件时，不能同时把点击转发给下方的壁纸或其他客户端。若 Background 壁纸无需交互，可显式选择 `bottom`，让校准表面位于壁纸上方，但同在 Bottom 层的组件可能收不到点击。

以作者的一次 niri 只读查询为例：壁纸在 Background 层，eDP 上的 Noctalia 音频可视化组件在 Bottom 层，Waybar 和 Noctalia 面板在 Top 层。当时外接屏上没有 Bottom 层表面；其他布局应以实际情况为准。

---

## 架构

- **切屏后定位：** 切屏通知、激活窗口提供的线索或 `warp` 命令都可触发所有可用绘制层同时等待指针事件。绘制层或桌面校准表面收到有效事件即可结束捕获；桌面校准表面的输入策略保持独立。
- **位移估算：** 输入线程轮询指针设备和 udev 监视器。使用 Linux evdev 单调时钟时间戳，累积相对 X/Y 增量，在每个 `SYN_REPORT` 边界合并更新一次。两次 Wayland 观测之间只能估算位置；加速度、缩放和合成器策略都可能造成偏差。
- **轨迹历史：** 头部固定在最新位置，按经过的时间平滑绝对位置历史。小幅校正保留连续性；位置突变时重置历史，避免在两个屏幕之间画出连线。
- **渲染：** 由合成器为各输出发送的帧回调驱动 Cairo 绘制到 `wl_shm`。每个缓冲区分别记录局部损坏区域，包括复用时需要擦除的旧轨迹。
- **输出布局：** 优先使用可选的 `xdg-output` 逻辑原点与尺寸；没有时使用 `wl_output.geometry` 和 layer surface 配置的尺寸。即使两个输出报告重叠的布局，也用实际收到指针事件的表面区分，不在两处重复画头部。

### 文件结构

```
mouse-trail/
├── src/
│   ├── log.h                              # 带时间戳的日志宏
│   ├── trail.h / trail.c                  # 轨迹状态、环形缓冲区、清理
│   ├── capture.h / capture.c              # 桌面位置校准与过期输入屏障
│   ├── desktop-sensor.h / desktop-sensor.c # 独立的透明桌面输入表面
│   ├── focus-source.c / focus-watch.c     # 会话选择与原生切屏通知
│   ├── wlr-focus.c                        # 可选的跨合成器激活窗口提示
│   ├── main.c                             # Wayland、Cairo、输入回调、控制、CLI
│   ├── input.h / input.c                  # 热插拔、设备生命周期、位移报告
│   ├── wlr-layer-shell-client-protocol.h/c # 预生成的 wlr-layer-shell v1
│   ├── xdg-shell-client-protocol.c        # 预生成的 xdg-shell（依赖项）
│   ├── xdg-output-client-protocol.h/c     # 可选逻辑布局协议
│   └── relative-pointer-client-protocol.h/c # 已生成（未使用，保留参考）
├── mouse-trail.nix                        # Nix home-manager 模块
├── Makefile                               # 手动 gcc 编译
├── README.md                              # 英文 README
├── README.zh-CN.md                        # 本文件（中文 README）
└── test-mouse-trail.sh                    # 基于日志的验证脚本
```

---

## 依赖

| 依赖 | 用途 |
|------|------|
| `wayland` | Wayland 客户端协议 |
| `wayland-protocols` | xdg-shell 协议 |
| `wlroots` | wlr-layer-shell 协议（代码生成的 XML 源文件） |
| `cairo` | 共享内存缓冲区上的 2D 渲染 |
| `libevdev` | 读取指针设备的原始位移报告 |
| `libudev` | 输入设备枚举与热插拔监视 |
| `json-c`（Nix：`json_c`） | 解析 niri 与 Sway 兼容 IPC 的 JSON 消息 |

---

## 主题同步

原作者的 NixOS 配置包含从 [noctalia-shell](https://github.com/Noctalia-Development/noctalia-shell) 壁纸颜色自动同步主题的功能：

- `wallpaper-theme-sync.sh` 监视 `~/.config/noctalia/colors.json`
- 壁纸更换时，将 `mPrimary` 主色推送到：
  - DankMaterialShell（DMS 自定义主题）
  - Waybar（CSS `@define-color lyrics`）
  - **mouse-trail**（通过 `mouse-trail-ctl color`）
- `mouse-trail-toggle` 在启动时也会读取当前的 noctalia 颜色

---

## 故障排查

### 拖尾出现在错误位置

若错过跳转，请在跳转后执行 `mouse-trail-ctl warp`。若指针锁定、光标隐藏或拖拽妨碍定位，请解除锁定或结束拖拽，再移动鼠标。若不想继续等待，可用 `hide` 取消捕获，再用 `show` 恢复被动校准。禁用前台捕获时，请移到露出的桌面重新定位。

### 拖尾滞后于光标

可短时使用 `--log-level debug`：`evdev-to-commit` 在窗口上方使用 evdev 估算时，报告从最新位移报告到客户端提交新帧的最大耗时（不是实际上屏时间）；`Pointer anchor` 的 `error=(dx,dy)` 是重新定位前的位置差（逻辑像素，首次捕获无可比值）。前者随负载升高提示帧延迟，后者持续偏大则应检查 `Input queue overrun` 和合成器加速度设置。`flat` 可减少偏差，但原始位移不等于全局光标坐标。

### 看不到拖尾

1. 检查输入设备：`mouse-trail --device /dev/input/event2`（用 `evtest` 确认设备路径）
2. 查看日志：`mouse-trail --log-level debug --log-file /tmp/trail.log`
   将鼠标移到露出的桌面，检查校准表面是否被可接收输入的壁纸遮住。
3. 确认合成器支持 `wlr-layer-shell-unstable-v1`

### 彩虹循环颜色不对

颜色循环使用 HSL 色彩空间插值。`--cycle-speed` 参数控制循环速度（默认：5 秒一个完整周期）。

---

## 建议的硬件验证步骤

- 在 CPU 或图形负载较高时斜向移动鼠标并反向，观察不同刷新率屏幕上的头部滞后、残影和渐隐是否均匀。
- 快速连续切屏、隐藏光标后切屏，并尝试落点不在屏幕中心的跳转。恢复移动后，检查拖尾所在屏幕与位置，以及是否出现跨屏连线。
- 分别在显示和隐藏状态下，比较窗口、面板与交互式桌面组件的点击行为。跳转到被窗口覆盖的屏幕后执行 `warp`：检查拖尾是否在窗口上方的实际光标位置出现，随后点击能否正常穿透。设置 `foreground_capture=off` 检查露出桌面后的被动恢复，再用 `hide` / `show` 检查能否取消捕获。

## 许可

MIT
