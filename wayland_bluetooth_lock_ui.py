#!/usr/bin/env python3
"""
Wayland 蓝牙动态锁配置工具 (GTK 4 + Libadwaita)
基于系统原生 Libadwaita，按需运行，平时零资源占用。
2.0 阶段：支持多可信 Wi-Fi 环境配置与一键捕获当前网络。
"""

import os
import sys
import re
import threading
import configparser
import subprocess
import gi

gi.require_version('Gtk', '4.0')
gi.require_version('Adw', '1')
gi.require_version('Gio', '2.0')
from gi.repository import Gtk, Adw, Gio, GLib, GObject, Pango


CONFIG_DIR = os.path.expanduser("~/.config/wayland-bluetooth-lock")
CONFIG_PATH = os.path.join(CONFIG_DIR, "config.ini")
DEV_CONFIG_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "config.ini")
SERVICE_NAME = "wayland-bluetooth-lock.service"


def is_valid_mac(mac_str: str) -> bool:
    """校验 MAC 地址合法性 (支持 : 或 - 分隔符，允许通配符 *)"""
    if not mac_str:
        return False
    clean = mac_str.replace(":", "").replace("-", "").replace(" ", "").upper()
    if len(clean) != 12:
        return False
    return all(c in "0123456789ABCDEF*" for c in clean)


def get_daemon_dbus_proxy():
    """获取守护进程 D-Bus 代理对象"""
    try:
        return Gio.DBusProxy.new_for_bus_sync(
            Gio.BusType.SESSION,
            Gio.DBusProxyFlags.NONE,
            None,
            "org.zorin.DynamicLock",
            "/org/zorin/DynamicLock",
            "org.zorin.DynamicLock",
            None
        )
    except Exception:
        return None


class DeviceItem(GObject.Object):
    def __init__(self, name: str, mac: str, paired: bool = True):
        super().__init__()
        self.name = name
        self.mac = mac
        self.paired = paired


def get_bluetooth_devices(include_unpaired=False, current_mac=None):
    """
    智能获取蓝牙设备列表：
    1. 默认仅列出系统中已配对 (Paired) 的设备；
    2. 自动过滤掉名字就是 MAC 地址的匿名未配对设备；
    3. 确保当前已配置的 MAC 始终包含在列表中。
    """
    devices = []
    seen_macs = set()

    try:
        res = subprocess.run(["bluetoothctl", "devices", "Paired"], capture_output=True, text=True, timeout=2)
        for line in res.stdout.strip().splitlines():
            parts = line.split(maxsplit=2)
            if len(parts) >= 3 and parts[0] == "Device":
                mac = parts[1].upper()
                name = parts[2].strip()
                seen_macs.add(mac)
                devices.append(DeviceItem(name=name, mac=mac, paired=True))
    except Exception as e:
        print(f"Warning: Failed to fetch paired devices: {e}")

    if include_unpaired:
        try:
            res_all = subprocess.run(["bluetoothctl", "devices"], capture_output=True, text=True, timeout=2)
            for line in res_all.stdout.strip().splitlines():
                parts = line.split(maxsplit=2)
                if len(parts) >= 3 and parts[0] == "Device":
                    mac = parts[1].upper()
                    name = parts[2].strip()
                    is_mac_name = name.replace('-', ':').upper() == mac
                    if mac not in seen_macs and not is_mac_name:
                        seen_macs.add(mac)
                        devices.append(DeviceItem(name=name, mac=mac, paired=False))
        except Exception as e:
            print(f"Warning: Failed to fetch all devices: {e}")

    if current_mac and current_mac.upper() not in seen_macs:
        devices.insert(0, DeviceItem(name=f"已配置设备 ({current_mac})", mac=current_mac.upper(), paired=True))

    return devices


def get_service_status():
    """检查用户服务运行状态"""
    try:
        res = subprocess.run(
            ["systemctl", "--user", "is-active", SERVICE_NAME],
            capture_output=True, text=True, timeout=2
        )
        return res.stdout.strip()
    except Exception:
        return "unknown"


class TrustedEnvCard(Adw.ExpanderRow):
    """单项可信网络环境卡片组件 (ExpanderRow)"""
    def __init__(self, env_id: str, name: str, ssid: str, bssid: str, mask: int, gw_mac: str, enabled: bool, on_delete_cb):
        super().__init__()
        self.env_id = env_id
        self.on_delete_cb = on_delete_cb

        self.set_show_enable_switch(True)
        self.set_enable_expansion(enabled)

        # 内部输入组件
        self.name_entry = Adw.EntryRow(title="环境备注名称")
        self.name_entry.set_text(name or env_id)
        self.name_entry.connect("changed", self._on_field_changed)
        self.add_row(self.name_entry)

        self.ssid_entry = Adw.EntryRow(title="Wi-Fi 名称 (SSID) *必填")
        self.ssid_entry.set_text(ssid)
        self.ssid_entry.connect("changed", self._on_field_changed)
        self.add_row(self.ssid_entry)

        self.bssid_entry = Adw.EntryRow(title="路由器 MAC (BSSID) *必填")
        self.bssid_entry.set_text(bssid)
        self.bssid_entry.connect("changed", self._on_field_changed)
        self.add_row(self.bssid_entry)

        self.mask_spin = Adw.SpinRow.new_with_range(0, 48, 8)
        self.mask_spin.set_title("BSSID 掩码位数")
        self.mask_spin.set_subtitle("0 为完全精确匹配；24 匹配前3字节厂商前缀 (适合企业多 AP 漫游)")
        self.mask_spin.set_value(mask)
        self.mask_spin.connect("notify::value", self._on_field_changed)
        self.add_row(self.mask_spin)

        self.gw_mac_entry = Adw.EntryRow(title="网关 MAC 地址 (可选)")
        self.gw_mac_entry.set_subtitle("校验局域网网关硬件指纹，有效防范便携热点冒充伪造")
        self.gw_mac_entry.set_text(gw_mac)
        self.add_row(self.gw_mac_entry)

        # 删除按钮行
        del_row = Adw.ActionRow()
        btn_del = Gtk.Button(label="删除此环境")
        btn_del.add_css_class("destructive-action")
        btn_del.set_valign(Gtk.Align.CENTER)
        btn_del.connect("clicked", lambda _: self.on_delete_cb(self))
        del_row.add_suffix(btn_del)
        self.add_row(del_row)

        self._update_headers()

    def _on_field_changed(self, *_):
        self._update_headers()

    def _update_headers(self):
        name = self.name_entry.get_text().strip() or "未命名环境"
        ssid = self.ssid_entry.get_text().strip() or "未填 SSID"
        bssid = self.bssid_entry.get_text().strip() or "未填 BSSID"
        mask = int(self.mask_spin.get_value())
        mask_str = f"/{mask}" if mask > 0 else "精确匹配"

        self.set_title(name)
        self.set_subtitle(f"SSID: {ssid}  ·  BSSID: {bssid} ({mask_str})")

    def get_data(self):
        return {
            "id": self.env_id,
            "name": self.name_entry.get_text().strip(),
            "ssid": self.ssid_entry.get_text().strip(),
            "bssid": self.bssid_entry.get_text().strip().upper(),
            "mask": int(self.mask_spin.get_value()),
            "gw_mac": self.gw_mac_entry.get_text().strip().upper(),
            "enabled": self.get_enable_expansion()
        }


class MainWindow(Adw.PreferencesWindow):
    def __init__(self, app):
        super().__init__(application=app, title="蓝牙动态锁设置")
        self.set_default_size(680, 760)
        self.set_icon_name("wayland-bluetooth-lock")

        self.config = configparser.ConfigParser()
        self.load_config()

        # ==========================================
        # 页面 1：基本设置 (人走离开锁屏)
        # ==========================================
        page_basic = Adw.PreferencesPage()
        page_basic.set_title("基本设置")
        page_basic.set_icon_name("security-high-symbolic")

        # 1. 服务状态卡片
        status_group = Adw.PreferencesGroup(title="服务运行状态", description="守护进程状态监控")
        self.status_row = Adw.ActionRow(title="守护进程状态")
        self.update_status_display()

        btn_box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
        self.btn_restart = Gtk.Button(label="重启服务")
        self.btn_restart.set_valign(Gtk.Align.CENTER)
        self.btn_restart.connect("clicked", self.on_restart_service)

        self.btn_toggle = Gtk.Button(label="切换启停")
        self.btn_toggle.set_valign(Gtk.Align.CENTER)
        self.btn_toggle.connect("clicked", self.on_toggle_service)

        btn_box.append(self.btn_restart)
        btn_box.append(self.btn_toggle)
        self.status_row.add_suffix(btn_box)
        status_group.add(self.status_row)
        page_basic.add(status_group)

        # 2. 目标设备选择
        device_group = Adw.PreferencesGroup(title="目标蓝牙设备", description="离席判定绑定的手机、手环等设备")

        self.cur_target = self.config.get("bluetooth", "target_mac", fallback="").upper()
        if self.cur_target == "00:00:00:00:00:00":
            self.cur_target = ""
        self.device_store = Gio.ListStore.new(DeviceItem)

        self.device_combo = Adw.ComboRow(title="选择目标设备")
        self.device_combo.set_model(self.device_store)

        row_factory = Gtk.SignalListItemFactory()
        def setup_row(f, item):
            label = Gtk.Label(xalign=1)
            label.set_ellipsize(Pango.EllipsizeMode.END)
            item.set_child(label)
        def bind_row(f, item):
            obj = item.get_item()
            if obj:
                item.get_child().set_text(obj.name)
        row_factory.connect("setup", setup_row)
        row_factory.connect("bind", bind_row)
        self.device_combo.set_factory(row_factory)

        list_factory = Gtk.SignalListItemFactory()
        def setup_list(f, item):
            box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=3)
            box.set_margin_top(6)
            box.set_margin_bottom(6)
            box.set_margin_start(10)
            box.set_margin_end(10)

            top_box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
            name_label = Gtk.Label(xalign=0)
            name_label.set_hexpand(True)
            name_label.add_css_class("heading")

            badge = Gtk.Label(label="已配对")
            badge.add_css_class("caption")
            badge.add_css_class("dim-label")

            top_box.append(name_label)
            top_box.append(badge)

            mac_label = Gtk.Label(xalign=0)
            mac_label.add_css_class("caption")
            mac_label.add_css_class("dim-label")

            box.append(top_box)
            box.append(mac_label)
            item.set_child(box)

        def bind_list(f, item):
            obj = item.get_item()
            if not obj:
                return
            box = item.get_child()
            top_box = box.get_first_child()
            name_label = top_box.get_first_child()
            badge = name_label.get_next_sibling()
            mac_label = top_box.get_next_sibling()

            name_label.set_text(obj.name)
            mac_label.set_text(f"MAC: {obj.mac}")
            badge.set_visible(obj.paired)

        list_factory.connect("setup", setup_list)
        list_factory.connect("bind", bind_list)
        self.device_combo.set_list_factory(list_factory)

        self.device_combo.connect("notify::selected", self.on_device_combo_changed)
        device_group.add(self.device_combo)

        self.mac_entry = Adw.EntryRow(title="目标设备 MAC 地址")
        self.mac_entry.set_text(self.cur_target)
        self.mac_entry.connect("changed", self.on_mac_entry_changed)
        device_group.add(self.mac_entry)

        refresh_row = Adw.ActionRow(title="刷新设备列表", subtitle="重新检测系统蓝牙已配对与在线设备")
        btn_refresh = Gtk.Button(label="立即刷新")
        btn_refresh.set_valign(Gtk.Align.CENTER)
        btn_refresh.connect("clicked", self.on_refresh_devices_clicked)
        refresh_row.add_suffix(btn_refresh)
        device_group.add(refresh_row)

        self.unpaired_switch = Adw.SwitchRow(title="包含未配对的可见设备")
        self.unpaired_switch.set_subtitle("开启后可扫描周围未在系统中配对的广播设备（默认仅显示已配对设备）")
        self.unpaired_switch.set_active(False)
        self.unpaired_switch.connect("notify::active", self.on_unpaired_switch_changed)
        device_group.add(self.unpaired_switch)

        page_basic.add(device_group)
        self.refresh_devices_store()

        # 3. 策略与超时设置
        policy_group = Adw.PreferencesGroup(title="离开与锁屏策略", description="调整物理离开判定时长与预警")

        away_val = self.config.getint("bluetooth", "away_timeout_seconds", fallback=25)
        self.away_spin = Adw.SpinRow.new_with_range(10, 120, 5)
        self.away_spin.set_title("离开判定超时时间 (秒)")
        self.away_spin.set_subtitle("超出此时间完全检测不到手机广播，即判定为离席")
        self.away_spin.set_value(away_val)
        policy_group.add(self.away_spin)

        warn_val = self.config.getint("bluetooth", "pre_lock_warning_seconds", fallback=5)
        self.warn_spin = Adw.SpinRow.new_with_range(0, 15, 1)
        self.warn_spin.set_title("锁屏前预警倒计时 (秒)")
        self.warn_spin.set_subtitle("锁屏前在桌面弹出提示框，期间手机重新被检测到则撤销锁屏")
        self.warn_spin.set_value(warn_val)
        policy_group.add(self.warn_spin)

        rssi_thresh_val = self.config.getint("bluetooth", "unlock_rssi_threshold", fallback=-68)
        self.rssi_thresh_spin = Adw.SpinRow.new_with_range(-85, -45, 1)
        self.rssi_thresh_spin.set_title("近场解锁信号阈值 (dBm)")
        self.rssi_thresh_spin.set_subtitle("近场判定最小信号强度 (建议 -68 ~ -55，数值越大要求距离越近)")
        self.rssi_thresh_spin.set_value(rssi_thresh_val)
        policy_group.add(self.rssi_thresh_spin)

        prio_val = self.config.getboolean("policy", "bluetooth_priority_lock", fallback=True)
        self.prio_switch = Adw.SwitchRow(title="蓝牙绝对最高优先级 (离席即锁)")
        self.prio_switch.set_subtitle("开启后人走设备断开坚决锁屏，防止他人趁机接手敲击键盘鼠标")
        self.prio_switch.set_active(prio_val)
        policy_group.add(self.prio_switch)

        inhibit_val = self.config.getboolean("policy", "respect_inhibit", fallback=False)
        self.inhibit_switch = Adw.SwitchRow(title="视频会议/全屏观影防打扰")
        self.inhibit_switch.set_subtitle("关闭（推荐）：严格安防，离开时即使放视频也锁屏；开启：看视频期间放行不锁")
        self.inhibit_switch.set_active(inhibit_val)
        policy_group.add(self.inhibit_switch)

        page_basic.add(policy_group)

        # 保存按钮 1
        save_group_1 = Adw.PreferencesGroup()
        save_btn_1 = Gtk.Button(label="保存配置并即时热重载")
        save_btn_1.add_css_class("suggested-action")
        save_btn_1.add_css_class("pill")
        save_btn_1.set_halign(Gtk.Align.CENTER)
        save_btn_1.set_margin_top(12)
        save_btn_1.set_margin_bottom(12)
        save_btn_1.connect("clicked", self.on_save_config)
        save_group_1.add(save_btn_1)
        page_basic.add(save_group_1)

        self.add(page_basic)

        # ==========================================
        # 页面 2：可信环境 (2.0 Wi-Fi 认证与免密回席)
        # ==========================================
        page_env = Adw.PreferencesPage()
        page_env.set_title("可信环境")
        page_env.set_icon_name("network-wireless-symbolic")

        # 1. 免密解锁总开关
        trusted_switch_group = Adw.PreferencesGroup(title="回席免密解锁策略", description="基于可信场所网络认证的辅助免密")
        
        trust_unlock_val = self.config.getboolean("policy", "enable_trusted_unlock", fallback=False)
        self.trust_unlock_switch = Adw.SwitchRow(title="启用可信环境免密解锁")
        self.trust_unlock_switch.set_subtitle("仅在已授权的可信 Wi-Fi 环境下且手机在近场时，按 Enter 键免密解锁屏幕 (默认关闭)")
        self.trust_unlock_switch.set_active(trust_unlock_val)
        trusted_switch_group.add(self.trust_unlock_switch)

        wake_recheck_val = self.config.getint("advanced", "wake_recheck_seconds", fallback=3)
        self.wake_recheck_spin = Adw.SpinRow.new_with_range(1, 10, 1)
        self.wake_recheck_spin.set_title("休眠唤醒防盗刷等待期 (秒)")
        self.wake_recheck_spin.set_subtitle("从盒盖休眠恢复后重验安全状态的冷却等待期（防止移动至公共场合开盖盗刷）")
        self.wake_recheck_spin.set_value(wake_recheck_val)
        trusted_switch_group.add(self.wake_recheck_spin)

        page_env.add(trusted_switch_group)

        # 2. 当前网络状态与一键抓取
        current_net_group = Adw.PreferencesGroup(title="当前网络检测", description="实时侦测电脑当前连接的 Wi-Fi 访问点")
        self.current_wifi_row = Adw.ActionRow(title="当前 Wi-Fi: 检测中...")
        self.current_wifi_row.set_subtitle("正在读取接入点 BSSID 与网关硬件指纹...")

        btn_add_current = Gtk.Button(label="➕ 添加当前网络为可信环境")
        btn_add_current.add_css_class("suggested-action")
        btn_add_current.set_valign(Gtk.Align.CENTER)
        btn_add_current.connect("clicked", self.on_add_current_wifi)

        btn_refresh_wifi = Gtk.Button(icon_name="view-refresh-symbolic")
        btn_refresh_wifi.set_valign(Gtk.Align.CENTER)
        btn_refresh_wifi.set_tooltip_text("刷新当前网络状态")
        btn_refresh_wifi.connect("clicked", lambda _: self.refresh_current_wifi_display())

        wifi_actions = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
        wifi_actions.append(btn_refresh_wifi)
        wifi_actions.append(btn_add_current)

        self.current_wifi_row.add_suffix(wifi_actions)
        current_net_group.add(self.current_wifi_row)
        page_env.add(current_net_group)

        # 3. 多可信环境列表
        self.env_list_group = Adw.PreferencesGroup(title="已授权的可信环境清单", description="支持配置多个合法场所（如公司工位、家中网络）")

        self.env_cards = []
        self.empty_env_row = Adw.ActionRow(title="暂未配置任何可信环境")
        self.empty_env_row.set_subtitle("点击上方【添加当前网络】或下方【手动添加新环境】配置受信任的 Wi-Fi 场所")
        self.env_list_group.add(self.empty_env_row)

        self.load_trusted_envs_from_config()

        # 添加新环境按钮
        add_env_box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
        btn_add_manual = Gtk.Button(label="➕ 手动添加新环境")
        btn_add_manual.set_valign(Gtk.Align.CENTER)
        btn_add_manual.connect("clicked", self.on_add_manual_env)
        add_env_box.append(btn_add_manual)

        add_env_row = Adw.ActionRow(title="添加自定义网络")
        add_env_row.set_subtitle("手动录入指定场所的 SSID、BSSID 掩码或网关")
        add_env_row.add_suffix(add_env_box)
        self.env_list_group.add(add_env_row)

        page_env.add(self.env_list_group)

        # 保存按钮 2
        save_group_2 = Adw.PreferencesGroup()
        save_btn_2 = Gtk.Button(label="保存配置并即时热重载")
        save_btn_2.add_css_class("suggested-action")
        save_btn_2.add_css_class("pill")
        save_btn_2.set_halign(Gtk.Align.CENTER)
        save_btn_2.set_margin_top(12)
        save_btn_2.set_margin_bottom(12)
        save_btn_2.connect("clicked", self.on_save_config)
        save_group_2.add(save_btn_2)
        page_env.add(save_group_2)

        self.add(page_env)

        # 启动异步刷新当前网络
        self.refresh_current_wifi_display()

    def load_config(self):
        target = CONFIG_PATH if os.path.exists(CONFIG_PATH) else DEV_CONFIG_PATH
        if not os.path.exists(target):
            target = os.path.join(os.path.dirname(os.path.abspath(__file__)), "config.ini.example")
        if os.path.exists(target):
            self.config.read(target, encoding="utf-8")
        else:
            self.config["bluetooth"] = {"target_mac": "", "away_timeout_seconds": "25", "pre_lock_warning_seconds": "5", "unlock_rssi_threshold": "-68"}
            self.config["policy"] = {"bluetooth_priority_lock": "true", "respect_inhibit": "false", "enable_trusted_unlock": "false"}
            self.config["advanced"] = {"unlock_grace_period_seconds": "6", "wake_recheck_seconds": "3"}

    def load_trusted_envs_from_config(self):
        """从 config.ini 加载所有 [trusted_env_*] 段落并构建卡片"""
        for card in list(self.env_cards):
            self.env_list_group.remove(card)
        self.env_cards.clear()

        for sec in self.config.sections():
            if sec.startswith("trusted_env_"):
                env_id = sec[12:]
                name = self.config.get(sec, "name", fallback=env_id)
                ssid = self.config.get(sec, "ssid", fallback="")
                bssid = self.config.get(sec, "bssid", fallback="")
                mask = self.config.getint(sec, "bssid_mask", fallback=0)
                gw_mac = self.config.get(sec, "gateway_mac", fallback="")
                enabled = self.config.getboolean(sec, "enabled", fallback=True)

                card = TrustedEnvCard(env_id, name, ssid, bssid, mask, gw_mac, enabled, self.on_delete_env_card)
                self.env_cards.append(card)
                self.env_list_group.add(card)

        self._sync_empty_env_placeholder()

    def _sync_empty_env_placeholder(self):
        self.empty_env_row.set_visible(len(self.env_cards) == 0)

    def on_delete_env_card(self, card):
        name = card.name_entry.get_text() or card.env_id
        if card in self.env_cards:
            self.env_cards.remove(card)
            self.env_list_group.remove(card)
            self._sync_empty_env_placeholder()
            self.show_toast(f"已移除可信环境: {name}")

    def on_add_manual_env(self, _):
        import time
        new_id = f"custom_{int(time.time())}"
        card = TrustedEnvCard(new_id, "新建环境", "", "", 0, "", True, self.on_delete_env_card)
        self.env_cards.append(card)
        self.env_list_group.add(card)
        self._sync_empty_env_placeholder()
        card.set_expanded(True)
        self.show_toast("已添加新环境，请录入 Wi-Fi 信息后保存。")

    def on_add_current_wifi(self, _):
        """一键抓取当前 Wi-Fi 并创建或填入卡片"""
        info = self.fetch_current_wifi_info()
        ssid, bssid, strength, gw_ip, gw_mac = info
        if not ssid or not bssid:
            self.show_toast("未检测到当前连接的 Wi-Fi 网络")
            return

        # 检查是否已存在同 SSID/BSSID 的卡片
        for card in self.env_cards:
            d = card.get_data()
            if d["ssid"] == ssid and d["bssid"] == bssid:
                card.set_expanded(True)
                self.show_toast(f"当前网络已在列表中: {d['name']}")
                return

        import time
        new_id = f"wifi_{int(time.time())}"
        name = f"{ssid} (网络)"
        card = TrustedEnvCard(new_id, name, ssid, bssid, 0, gw_mac, True, self.on_delete_env_card)
        self.env_cards.append(card)
        self.env_list_group.add(card)
        self._sync_empty_env_placeholder()
        card.set_expanded(True)
        self.show_toast(f"已识别并添加当前网络: {ssid}，请点击下方保存。")

    def fetch_current_wifi_info(self):
        """通过 D-Bus 向守护进程查询当前 Wi-Fi 信息"""
        proxy = get_daemon_dbus_proxy()
        if proxy:
            try:
                res = proxy.call_sync("GetCurrentWifiInfo", None, Gio.DBusCallFlags.NONE, 1000, None)
                if res:
                    return res.unpack()
            except Exception as e:
                print(f"[UI] DBus GetCurrentWifiInfo error: {e}")

        # 兜底查询
        return ("", "", 0, "", "")

    def refresh_current_wifi_display(self):
        def worker():
            return self.fetch_current_wifi_info()

        def on_done(info, err):
            if err or not info:
                self.current_wifi_row.set_title("当前 Wi-Fi: 未连接或无法检测")
                self.current_wifi_row.set_subtitle("请确保无线网卡已开启并连接到路由器")
                return

            ssid, bssid, strength, gw_ip, gw_mac = info
            if ssid and bssid:
                gw_info = f" · 网关指纹: {gw_mac}" if gw_mac else ""
                self.current_wifi_row.set_title(f"当前连接: {ssid} ({strength}%)")
                self.current_wifi_row.set_subtitle(f"BSSID: {bssid}{gw_info}")
            else:
                self.current_wifi_row.set_title("当前 Wi-Fi: 未连接无线网络")
                self.current_wifi_row.set_subtitle("当前可能处于有线网络或离线状态")

        self.run_async(worker, on_done)

    def run_async(self, worker_func, on_done=None):
        def thread_target():
            res = None
            err = None
            try:
                res = worker_func()
            except Exception as e:
                err = e
            if on_done:
                GLib.idle_add(on_done, res, err)

        t = threading.Thread(target=thread_target, daemon=True)
        t.start()

    def apply_devices_store(self, devices):
        self.device_store.remove_all()
        selected_idx = 0
        for i, dev in enumerate(devices):
            self.device_store.append(dev)
            if dev.mac.upper() == self.cur_target.upper():
                selected_idx = i

        self.device_combo.set_selected(selected_idx)
        self.update_combo_subtitle(selected_idx)

    def refresh_devices_store(self, async_mode=False, on_done_cb=None):
        include_unpaired = self.unpaired_switch.get_active()
        if not async_mode:
            devices = get_bluetooth_devices(include_unpaired=include_unpaired, current_mac=self.cur_target)
            self.apply_devices_store(devices)
            if on_done_cb:
                on_done_cb()
            return

        def worker():
            return get_bluetooth_devices(include_unpaired=include_unpaired, current_mac=self.cur_target)

        def on_done(devices, err):
            if not err and devices is not None:
                self.apply_devices_store(devices)
            if on_done_cb:
                on_done_cb()

        self.run_async(worker, on_done)

    def update_combo_subtitle(self, idx):
        if idx < self.device_store.get_n_items():
            item = self.device_store.get_item(idx)
            if item:
                self.device_combo.set_subtitle(f"MAC: {item.mac}")

    def on_device_combo_changed(self, combo, _):
        idx = combo.get_selected()
        if idx < self.device_store.get_n_items():
            item = self.device_store.get_item(idx)
            if item:
                self.cur_target = item.mac
                self.mac_entry.set_text(item.mac)
                self.device_combo.set_subtitle(f"MAC: {item.mac}")

    def on_mac_entry_changed(self, entry):
        text = entry.get_text().strip().upper()
        if text:
            self.cur_target = text
            self.device_combo.set_subtitle(f"MAC: {text}")

    def on_refresh_devices_clicked(self, btn):
        btn.set_sensitive(False)
        self.show_toast("正在检测蓝牙设备...")
        def on_done():
            btn.set_sensitive(True)
            self.show_toast("设备列表已更新")
        self.refresh_devices_store(async_mode=True, on_done_cb=on_done)

    def on_unpaired_switch_changed(self, switch, _):
        self.refresh_devices_store(async_mode=True)

    def update_status_display(self, status=None):
        if status is None:
            status = get_service_status()
        if status == "active":
            self.status_row.set_subtitle("🟢 服务正在运行 (极低能耗守护)")
        elif status == "inactive":
            self.status_row.set_subtitle("⚪ 服务已停止运行")
        elif status == "failed":
            self.status_row.set_subtitle("🔴 服务发生异常退出")
        else:
            self.status_row.set_subtitle(f"🟡 服务当前状态: {status}")

    def on_restart_service(self, _):
        self.btn_restart.set_sensitive(False)
        self.btn_toggle.set_sensitive(False)
        self.status_row.set_subtitle("🟡 正在重启服务...")
        self.show_toast("正在重启后台服务...")

        def worker():
            subprocess.run(["systemctl", "--user", "restart", SERVICE_NAME], timeout=8, capture_output=True)
            import time
            for _ in range(10):
                time.sleep(0.1)
                st = get_service_status()
                if st == "active":
                    return st
            return get_service_status()

        def on_done(status, err):
            self.btn_restart.set_sensitive(True)
            self.btn_toggle.set_sensitive(True)
            if err:
                self.show_toast(f"重启服务失败: {err}")
                self.update_status_display()
            else:
                self.update_status_display(status)
                self.show_toast("服务已成功重启！")

        self.run_async(worker, on_done)

    def on_toggle_service(self, _):
        self.btn_restart.set_sensitive(False)
        self.btn_toggle.set_sensitive(False)
        self.status_row.set_subtitle("🟡 正在切换服务状态...")

        def worker():
            status = get_service_status()
            action = "stop" if status == "active" else "start"
            target_status = "inactive" if action == "stop" else "active"
            subprocess.run(["systemctl", "--user", action, SERVICE_NAME], timeout=8, capture_output=True)
            import time
            for _ in range(10):
                time.sleep(0.1)
                st = get_service_status()
                if st == target_status:
                    return st, action
            return get_service_status(), action

        def on_done(res, err):
            self.btn_restart.set_sensitive(True)
            self.btn_toggle.set_sensitive(True)
            if err:
                self.show_toast(f"服务切换失败: {err}")
                self.update_status_display()
            else:
                new_status, action = res
                self.update_status_display(new_status)
                self.show_toast(f"服务已{'启动' if action == 'start' else '停止'}")

        self.run_async(worker, on_done)

    def on_save_config(self, _):
        mac = self.mac_entry.get_text().strip().upper()
        if not mac:
            self.show_toast("错误: 目标 MAC 地址不能为空")
            return

        if not is_valid_mac(mac):
            self.show_toast("错误: 目标蓝牙 MAC 格式无效")
            return

        # 校验可信环境列表
        validated_envs = []
        for card in self.env_cards:
            d = card.get_data()
            if not d["ssid"]:
                self.show_toast(f"错误: 环境 '{d['name']}' 必须填写 Wi-Fi 名称 (SSID)")
                return
            if not d["bssid"]:
                self.show_toast(f"错误: 环境 '{d['name']}' 必须填写路由器 MAC (BSSID)")
                return
            if not is_valid_mac(d["bssid"]):
                self.show_toast(f"错误: 环境 '{d['name']}' 的 BSSID 格式无效 (如 AA:BB:CC:DD:EE:FF)")
                return
            if d["gw_mac"] and not is_valid_mac(d["gw_mac"]):
                self.show_toast(f"错误: 环境 '{d['name']}' 的网关 MAC 格式无效")
                return
            validated_envs.append(d)

        # 构造完整配置
        if not self.config.has_section("bluetooth"):
            self.config.add_section("bluetooth")
        if not self.config.has_section("policy"):
            self.config.add_section("policy")
        if not self.config.has_section("advanced"):
            self.config.add_section("advanced")

        self.config.set("bluetooth", "target_mac", mac)
        self.config.set("bluetooth", "away_timeout_seconds", str(int(self.away_spin.get_value())))
        self.config.set("bluetooth", "pre_lock_warning_seconds", str(int(self.warn_spin.get_value())))
        self.config.set("bluetooth", "unlock_rssi_threshold", str(int(self.rssi_thresh_spin.get_value())))

        self.config.set("policy", "bluetooth_priority_lock", "true" if self.prio_switch.get_active() else "false")
        self.config.set("policy", "respect_inhibit", "true" if self.inhibit_switch.get_active() else "false")
        self.config.set("policy", "enable_trusted_unlock", "true" if self.trust_unlock_switch.get_active() else "false")

        self.config.set("advanced", "wake_recheck_seconds", str(int(self.wake_recheck_spin.get_value())))

        # 清除现有可信环境段落并重新写入
        for sec in list(self.config.sections()):
            if sec.startswith("trusted_env_"):
                self.config.remove_section(sec)

        for d in validated_envs:
            sec_name = f"trusted_env_{d['id']}"
            self.config.add_section(sec_name)
            self.config.set(sec_name, "name", d["name"])
            self.config.set(sec_name, "enabled", "true" if d["enabled"] else "false")
            self.config.set(sec_name, "ssid", d["ssid"])
            self.config.set(sec_name, "bssid", d["bssid"])
            self.config.set(sec_name, "bssid_mask", str(d["mask"]))
            self.config.set(sec_name, "gateway_mac", d["gw_mac"])

        os.makedirs(CONFIG_DIR, exist_ok=True)
        # 原子写入 ~/.config
        tmp_cfg = CONFIG_PATH + ".tmp"
        with open(tmp_cfg, "w", encoding="utf-8") as f:
            self.config.write(f)
        os.replace(tmp_cfg, CONFIG_PATH)

        # 尝试通知守护进程重载
        proxy = get_daemon_dbus_proxy()
        if proxy:
            try:
                proxy.call_sync("ReloadConfig", None, Gio.DBusCallFlags.NONE, 1000, None)
            except Exception:
                pass

        self.show_toast("配置已保存！守护进程已自动热重载新参数。")

    def show_toast(self, message):
        toast = Adw.Toast(title=message, timeout=3)
        self.add_toast(toast)


class Application(Adw.Application):
    def __init__(self):
        super().__init__(
            application_id="com.zorin.WaylandBluetoothLockConfig",
            flags=Gio.ApplicationFlags.FLAGS_NONE
        )

    def do_activate(self):
        win = MainWindow(self)
        win.present()


def main():
    GLib.set_prgname("com.zorin.WaylandBluetoothLockConfig")
    GLib.set_application_name("蓝牙动态锁设置")
    app = Application()
    return app.run(sys.argv)


if __name__ == "__main__":
    sys.exit(main())
