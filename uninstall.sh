#!/usr/bin/env bash
set -e

SERVICE_NAME="wayland-bluetooth-lock.service"
BIN_DIR="$HOME/.local/bin"
SYSTEMD_USER_DIR="$HOME/.config/systemd/user"
DESKTOP_DIR="$HOME/.local/share/applications"
EXTENSION_UUID="dynamic-lock@poweran"
EXTENSION_TARGET_DIR="$HOME/.local/share/gnome-shell/extensions/$EXTENSION_UUID"

echo "=========================================================="
echo "  🧹 卸载 Wayland 蓝牙低功耗人走自动锁定"
echo "=========================================================="

echo "[1/4] 停止并禁用后台服务..."
systemctl --user stop "$SERVICE_NAME" || true
systemctl --user disable "$SERVICE_NAME" || true
rm -f "$SYSTEMD_USER_DIR/$SERVICE_NAME"
systemctl --user daemon-reload

echo "[2/4] 禁用并删除 GNOME Shell 扩展..."
if which gnome-extensions >/dev/null 2>&1; then
    gnome-extensions disable "$EXTENSION_UUID" 2>/dev/null || true
    gnome-extensions disable "dynamic-lock@zorin.org" 2>/dev/null || true
fi
rm -rf "$EXTENSION_TARGET_DIR"
rm -rf "$HOME/.local/share/gnome-shell/extensions/dynamic-lock@zorin.org"

echo "[3/4] 清理可执行程序与桌面/系统图标..."
rm -f "$BIN_DIR/wayland-bluetooth-lock"
rm -f "$BIN_DIR/wayland-bluetooth-lock-config"
rm -f "$DESKTOP_DIR/wayland-bluetooth-lock.desktop"
rm -f "$DESKTOP_DIR/com.zorin.WaylandBluetoothLockConfig.desktop"
rm -f "$HOME/.local/share/icons/hicolor/scalable/apps/wayland-bluetooth-lock.svg"
rm -f "$HOME/.local/share/icons/hicolor/scalable/apps/com.zorin.WaylandBluetoothLockConfig.svg"
rm -f "$HOME/.local/share/icons/hicolor/symbolic/apps/wayland-bluetooth-lock-symbolic.svg"
rm -f "$HOME/.local/share/icons/hicolor/symbolic/apps/com.zorin.WaylandBluetoothLockConfig-symbolic.svg"
for sz in 16 24 32 48 64 128 256 512; do
    rm -f "$HOME/.local/share/icons/hicolor/${sz}x${sz}/apps/wayland-bluetooth-lock.png"
    rm -f "$HOME/.local/share/icons/hicolor/${sz}x${sz}/apps/com.zorin.WaylandBluetoothLockConfig.png"
done
if which gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -f -t "$HOME/.local/share/icons/hicolor" || true
fi
if which update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "$DESKTOP_DIR" || true
fi

echo "[4/4] 完成！"
echo "注: 您的配置文件保留在 ~/.config/wayland-bluetooth-lock/，如需彻底清除可手动删除。"
echo "=========================================================="
