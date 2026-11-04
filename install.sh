#!/usr/bin/env bash
set -e

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN_DIR="$HOME/.local/bin"
CONFIG_DIR="$HOME/.config/wayland-bluetooth-lock"
SYSTEMD_USER_DIR="$HOME/.config/systemd/user"
DESKTOP_DIR="$HOME/.local/share/applications"
EXTENSION_UUID="dynamic-lock@zorin.org"
EXTENSION_TARGET_DIR="$HOME/.local/share/gnome-shell/extensions/$EXTENSION_UUID"

echo "=========================================================="
echo "  🚀 安装 Wayland 蓝牙低功耗人走自动锁定 (C++ 原生版 + GNOME 扩展)"
echo "=========================================================="

echo "[1/6] 编译 C++17 原生高能效守护进程..."
cd "$PROJECT_DIR"
make clean all

echo "[2/6] 部署可执行文件到 $BIN_DIR..."
mkdir -p "$BIN_DIR"
install -m 755 "$PROJECT_DIR/bin/wayland-bluetooth-lock" "$BIN_DIR/wayland-bluetooth-lock"
install -m 755 "$PROJECT_DIR/wayland_bluetooth_lock_ui.py" "$BIN_DIR/wayland-bluetooth-lock-config"

echo "[3/6] 初始化用户配置..."
mkdir -p "$CONFIG_DIR"
if [ ! -f "$CONFIG_DIR/config.ini" ]; then
    if [ -f "$PROJECT_DIR/config.ini" ]; then
        cp "$PROJECT_DIR/config.ini" "$CONFIG_DIR/config.ini"
    else
        cp "$PROJECT_DIR/config.ini.example" "$CONFIG_DIR/config.ini"
    fi
    echo "  已创建默认配置: $CONFIG_DIR/config.ini"
else
    echo "  保留现有配置: $CONFIG_DIR/config.ini"
fi

echo "[4/6] 注册桌面启动图标与应用矢量图标..."
mkdir -p "$DESKTOP_DIR"
cp "$PROJECT_DIR/wayland-bluetooth-lock.desktop" "$DESKTOP_DIR/"

ICON_DIR="$HOME/.local/share/icons/hicolor"
mkdir -p "$ICON_DIR/scalable/apps" "$ICON_DIR/symbolic/apps"
cp "$PROJECT_DIR/icons/wayland-bluetooth-lock.svg" "$ICON_DIR/scalable/apps/"
cp "$PROJECT_DIR/icons/wayland-bluetooth-lock-symbolic.svg" "$ICON_DIR/symbolic/apps/"
if which gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -f -t "$ICON_DIR" || true
fi

if which update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "$DESKTOP_DIR" || true
fi

echo "[5/6] 配置并启动 systemd --user 服务..."
mkdir -p "$SYSTEMD_USER_DIR"
cp "$PROJECT_DIR/wayland-bluetooth-lock.service" "$SYSTEMD_USER_DIR/"
systemctl --user daemon-reload
systemctl --user enable --now wayland-bluetooth-lock.service

echo "[6/6] 安装并启用 GNOME Shell 扩展..."
mkdir -p "$EXTENSION_TARGET_DIR"
cp -r "$PROJECT_DIR/extension/"* "$EXTENSION_TARGET_DIR/"
if which gnome-extensions >/dev/null 2>&1; then
    gnome-extensions enable "$EXTENSION_UUID" 2>/dev/null || true
    echo "  已启用扩展: $EXTENSION_UUID"
fi

echo ""
echo "=========================================================="
echo "  ✅ 安装完成！服务与 GNOME 扩展已就绪。"
echo "=========================================================="
echo "  - 查看服务状态: systemctl --user status wayland-bluetooth-lock"
echo "  - 查看实时日志: journalctl --user -u wayland-bluetooth-lock -f"
echo "  - 打开图形配置: wayland-bluetooth-lock-config"
echo "  - GNOME 顶栏扩展: dynamic-lock@zorin.org"
echo "    (注: 若顶栏未即刻显示图标，请在 Wayland 下注销重登或 Alt+F2 输入 r 重启 Shell)"
echo "=========================================================="
