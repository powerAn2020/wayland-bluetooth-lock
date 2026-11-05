# Wayland 蓝牙低功耗人走自动锁定 (Wayland Bluetooth Dynamic Lock)

[![Platform](https://img.shields.io/badge/Platform-Linux%20%7C%20Wayland%20%7C%20GNOME%2045--47-blue.svg)](https://www.gnome.org/)
[![C++17](https://img.shields.io/badge/Daemon-C%2B%2B17%20Native-00599C.svg?logo=c%2B%2B)](https://isocpp.org/)
[![GTK4 & Libadwaita](https://img.shields.io/badge/GUI-GTK4%20%2B%20Libadwaita-4A90E2.svg?logo=gnome)](https://gnome.pages.gitlab.gnome.org/libadwaita/)
[![License](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

**Wayland 蓝牙动态锁** 是一套专为现代 Linux 桌面（GNOME Wayland、Zorin OS、Ubuntu 24.04+、Fedora 等）打造的生产级**人走自动锁屏（Dynamic Lock）**系统级解决方案。

对标并超越 Windows 11 动态锁体验，通过低功耗蓝牙（BLE）广播嗅探感知主人离席状态；后台采用纯 C++17 原生异步事件驱动，消除虚拟机常驻内存；提供精美流畅的 GTK 4 + Libadwaita 图形化配置面板与 GNOME Shell 顶栏托盘扩展，具备实时日志追踪与纯用户态免 root 日志清理能力。

---

## 🌟 核心特性

- ⚡ **C++17 原生高能效守护进程**
  - 常驻内存（RSS）严格控制在 **2.5 MB** 以内，无 Python/Node 等虚拟机或解释器常驻开销。
  - 纯异步事件总线（GIO/GDBus），平时 CPU 占用趋近于 0.00%。
  - **锁屏深度休眠**：屏幕锁定时自动注销蓝牙监听并由内核 `epoll` 挂起，实现锁屏期间绝对零能耗。
- 📱 **手机端零 App & 零电量损耗**
  - 基于 BlueZ 纯被动 LE 广播嗅探（Passive BLE Advertisement），电脑仅接收、不主动向手机握手或发包。
  - 手机端无需安装任何额外 App，不消耗手机电量，不干扰车载/蓝牙耳机的正常音频连接。
- 🛡️ **物理离席最高优先级 (Priority Lock)**
  - 手机离开超时坚决锁屏，防止他人趁机接手敲击键盘鼠标推迟锁屏，彻底消除工位被冒领接管的物理安防盲区。
  - 支持可选的**视频会议/全屏观影防打扰开关**（`respect_inhibit`）。
- ⏱️ **5 秒锁屏前桌面预警缓冲 (Pre-Lock Warning)**
  - 离开判定超时后，在桌面右上方弹出 5 秒倒计时浮窗预警。若手机在此期间重新被探测到，立即自动取消锁屏，杜绝误锁打断工作流。
- 🔄 **离席手密解锁豁免与重连自愈**
  - **忘带手机场景**：主人离开后电脑锁定，若他人或主人在手机不在场时手动输入密码解锁，系统智能进入“解锁豁免态”，绝不反复死锁；
  - **自愈恢复**：一旦携带绑定的手机重新回到电脑旁，系统瞬时识别并静默重置为“受保护（PROTECTED）”状态。
- 🎨 **GTK 4 + Libadwaita 现代原生配置面板**
  - 纯原生自适应现代界面，按需启动（配置完毕关闭即释放全部内存）。
  - 支持智能过滤周围匿名信标，仅列出系统中已配对的设备，并显示设备名称与 MAC 地址。
  - 内置**系统运行日志监控面板**，支持实时刷新、剪贴板一键复制与纯用户态日志截断清理。
- 🧩 **GNOME Shell 45 ~ 47 顶栏托盘扩展**
  - 桌面顶栏原生微件，实时呈现受保护状态、未绑定告警与一键调出配置。
- 🔒 **纯用户态无特权运行 (Strict User-Space)**
  - 全流程无需 `sudo`，不篡改系统 `/etc/pam.d`，不触碰系统日志文件，安全可靠。

---

## 🏗️ 架构设计与工作流

### 1. 模块架构

```
┌────────────────────────────────────────────────────────────────────────┐
│                        用户空间 (User-Space)                           │
│                                                                        │
│   ┌────────────────────────────────┐    ┌───────────────────────────┐  │
│   │   GUI 配置程序 (GTK4/Libadwaita)│    │ C++17 原生守护进程 (Daemon)│  │
│   │   - 设备点选 / 策略滑块调节    │    │ - 内存常驻 < 2.5 MB RSS   │  │
│   │   - 实时日志查看器 (带自动滚动)│    │ - 纯被动 BLE 信号感知     │  │
│   │   - 用户态免 root 日志清理     │    │ - 锁屏挂起 CPU = 0.00%    │  │
│   │   - [按需启动，用完即退]       │    │ - [systemd --user 托管]   │  │
│   └───────────────┬────────────────┘    └─────────────▲─────────────┘  │
│                   │ 写入并热重载                      │ 监听变化     │
│                   ▼                                   │              │
│         ~/.config/wayland-bluetooth-lock/config.ini ──┘              │
│                                                                        │
│         D-Bus Session Bus                D-Bus System Bus              │
│       ┌───────────┴───────────┐                 │                      │
│       ▼                       ▼                 ▼                      │
│ org.gnome.ScreenSaver   org.freedesktop.login1  org.bluez.Adapter1     │
│ (ActiveChanged 监听)    (执行锁屏锁定)          (被动 LE 广播过滤嗅探) │
└────────────────────────────────────────────────────────────────────────┘
```

### 2. 状态机流转

```mermaid
stateDiagram-v2
    [*] --> INITIALIZING
    INITIALIZING --> PROTECTED: 屏幕未锁定 & 开始监听
    INITIALIZING --> LOCKED_AWAY: 启动时屏幕已锁定

    PROTECTED --> WARNING: 连续超期未检测到设备 (Away Timeout)
    WARNING --> PROTECTED: 倒计时内重新检测到设备 (取消锁屏)
    WARNING --> LOCKED_AWAY: 倒计时结束，调用 loginctl 锁定屏幕

    LOCKED_AWAY --> UNLOCKED_GRACE: 用户手动输密解锁 (手机仍在场外)
    UNLOCKED_GRACE --> PROTECTED: 重新捕获到目标设备信号 (自愈恢复)
    LOCKED_AWAY --> PROTECTED: 带着手机归位并手动解锁屏幕
```

---

## 💻 运行环境要求

- **操作系统**：Linux 发行版（Ubuntu 24.04 LTS、Zorin OS 17+、Fedora 40+、Debian 12+、Arch Linux 等）
- **桌面环境**：GNOME 45、46、47（Wayland 原生支持，X11 亦兼容）
- **蓝牙硬件**：支持 Bluetooth 4.0+ / BLE 低功耗蓝牙的适配器
- **构建依赖**：
  - C++17 编译器（`g++` >= 9 或 `clang++`）
  - `pkg-config`, `libglib2.0-dev`
  - `python3`, `python3-gi`, `gir1.2-gtk-4.0`, `gir1.2-adw-1`, `bluez`

```bash
# Ubuntu / Debian / Zorin OS 依赖安装命令:
sudo apt update
sudo apt install -y build-essential libglib2.0-dev pkg-config python3-gi python3-gi-cairo gir1.2-gtk-4.0 gir1.2-adw-1 bluez
```

---

## 🚀 快速安装

克隆仓库后，直接运行一键安装脚本：

```bash
git clone https://github.com/your-username/wayland-bluetooth-lock.git
cd wayland-bluetooth-lock
./install.sh
```

一键安装脚本将自动执行：
1. 编译 C++17 原生二进制文件到 `~/.local/bin/wayland-bluetooth-lock`；
2. 安装 GTK4 配置面板命令 `~/.local/bin/wayland-bluetooth-lock-config`；
3. 初始化默认配置文件 `~/.config/wayland-bluetooth-lock/config.ini`；
4. 注册多尺寸高清应用图标与 `.desktop` 启动器项；
5. 注册并立即启动 `wayland-bluetooth-lock.service` 用户服务；
6. 自动安装并启用 GNOME Shell 扩展 `dynamic-lock@zorin.org`。

> [!TIP]
> 若 GNOME Shell 顶栏未即刻显示托盘图标，在 Wayland 会话下注销并重新登录即可生效。

---

## ⚙️ 图形化配置面板与日志监控

在应用菜单中点击 **“蓝牙动态锁设置”**，或在终端执行命令调出：

```bash
wayland-bluetooth-lock-config
```

### 1. 设备绑定与超时调节
- **服务运行状态**：可直观查看守护进程运行状态，支持一键重启或停止/启动服务；
- **未配对的设备 / 不可见的设备**：支持按需开启扫描未配对设备及匿名/纯 MAC 信标设备（默认仅显示已配对设备，避免刷屏）；
- **选择目标设备（支持多选）**：已配对设备优先置顶显示，展开后可多选绑定多部设备（如手机 + 智能手表，任一设备在场即保持解锁）；
- **离开判定超时时间**：默认 25 秒，可根据办公走动范围在 10 ~ 120 秒内自由调节；
- **锁屏前预警倒计时**：默认 5 秒，桌面右上角弹出预警浮窗；
- **蓝牙绝对最高优先级**：开启后离席即锁，防止工位被他人接管；
- **视频会议/观影防打扰**：开启后，播放全屏视频或视频会议期间不强制锁屏。

### 2. 系统运行日志监控与纯用户态清理
- 点击 **“查看日志”**：弹出专用日志查看窗口，自动拉取 `journalctl` 守护进程日志，支持等宽字体展示、自动滚动至底部最新事件、一键刷新与复制到剪贴板。
- 点击 **“清理日志”**：无需 `sudo`，通过记录本地时间戳标记（`~/.config/wayland-bluetooth-lock/.last_cleared_log`）实现即时截断清理；在日志窗口中开启/关闭 **“仅显示清理后”** 开关，即可随时恢复查看完整历史日志。

---

## 📝 配置文件说明

配置文件位于：`~/.config/wayland-bluetooth-lock/config.ini`

```ini
[bluetooth]
# 绑定的目标蓝牙设备 MAC 地址（支持多设备，以逗号分隔，可在图形界面中点选）
target_mac = AA:BB:CC:DD:EE:FF, 11:22:33:44:55:66

# 离席判定超时时间（秒，超出该时长所有设备均未收到广播即判定离席，推荐 20~35）
away_timeout_seconds = 25

# 锁屏前预警倒计时（秒，推荐 3~5）
pre_lock_warning_seconds = 5

[policy]
# 蓝牙最高优先级（true：离席坚决锁定，鼠标移动不阻止锁屏；false：键鼠活跃时延迟锁定）
bluetooth_priority_lock = true

# 媒体/会议防打扰（false：严格安防，看视频亦锁定；true：有视频播放抑制时不锁）
respect_inhibit = false

[advanced]
# 手动解锁后等待重连检测期（秒，判定是否进入解锁豁免态）
unlock_grace_period_seconds = 6
```

> [!NOTE]
> 在图形界面中点击“保存配置”时，会执行原子覆盖并向后台守护进程触发实时参数热重载，无需重启服务。

---

## 🛠️ 常用管理命令速查

| 操作 | 命令 |
| :--- | :--- |
| **打开图形配置界面** | `wayland-bluetooth-lock-config` |
| **查看服务运行状态** | `systemctl --user status wayland-bluetooth-lock` |
| **查看实时滚动日志** | `journalctl --user -u wayland-bluetooth-lock -f` |
| **重启守护进程** | `systemctl --user restart wayland-bluetooth-lock` |
| **停止守护进程** | `systemctl --user stop wayland-bluetooth-lock` |
| **启动守护进程** | `systemctl --user start wayland-bluetooth-lock` |
| **重新编译二进制** | `make clean all` |

---

## 🧹 完整卸载

如需彻底移除程序与服务，运行项目根目录下的卸载脚本：

```bash
cd wayland-bluetooth-lock
./uninstall.sh
```

卸载脚本会自动停止并注销 systemd 用户服务、移除 GNOME Shell 扩展、清理可执行文件及桌面图标。用户的个人配置文件将保留在 `~/.config/wayland-bluetooth-lock/`，如不再需要可手动删除：
```bash
rm -rf ~/.config/wayland-bluetooth-lock
```

---

## ❓ 常见问题与排查 (FAQ)

### Q1: 列表中为什么没有看到我的手机？
1. 请先在系统的 **系统设置 -> 蓝牙** 中，将手机与电脑完成配对（Paired）。
2. 配置面板默认优先列出已配对的设备，以避免周围海量匿名蓝牙信标干扰。
3. 若未配对，可在配置面板中开启 **“包含未配对的可见设备”** 开关，或直接在输入框中手动填入手机蓝牙 MAC 地址。

### Q2: 手机息屏后，离开锁屏会不会延迟？
部分手机在长时间熄屏且锁屏后，BLE 广播间隔会从几十毫秒自适应拉长至 1 ~ 3 秒。
- 本守护进程采用纯被动监听（Passive Scanning），只要手机有广播发出即可被捕获。
- 建议将 `away_timeout_seconds`（离开判定超时）设置为 **25 ~ 35 秒**，既能兼顾离席判定的灵敏度，又能完全包容手机熄屏广播节流。

### Q3: 锁屏后电脑的蓝牙耗电量如何？
守护进程监听 GNOME 锁屏总线 `org.gnome.ScreenSaver.ActiveChanged`：
- **屏幕锁定时**：后台自动调用 BlueZ 注销广播过滤器并暂停嗅探，进程挂起至内核 `epoll`，CPU 占用与额外蓝牙功耗为 **0%**；
- **屏幕解锁亮屏后**：瞬时毫秒级自动恢复监听。

### Q4: 忘记带手机时手动输入密码解锁，会不会立刻被重新锁屏？
**不会。**
系统内置了“离席手密解锁豁免”机制：当屏幕处于离席锁定态被手动解锁且未探测到目标手机时，守护进程将进入豁免状态，不会反复死锁屏幕。直到手机重新靠近被重新感知后，系统才会自动、静默恢复人走防护。

---

## 📄 开源许可证

本项目基于 [MIT 许可证](LICENSE) 开源。
欢迎提交 Issue 与 Pull Request 共同改进！
