#!/usr/bin/env python3
"""
Wayland 蓝牙动态锁配置工具 (GTK 4 + Libadwaita)
基于系统原生 Libadwaita，按需运行，平时零资源占用。
"""

import os
import sys
import threading
import configparser
import subprocess
from datetime import datetime
import gi

gi.require_version('Gtk', '4.0')
gi.require_version('Adw', '1')
from gi.repository import Gtk, Adw, Gio, GLib, GObject, Gdk


CONFIG_DIR = os.path.expanduser("~/.config/wayland-bluetooth-lock")
CONFIG_PATH = os.path.join(CONFIG_DIR, "config.ini")
DEV_CONFIG_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "config.ini")
LOG_CLEARED_MARKER = os.path.join(CONFIG_DIR, ".last_cleared_log")
SERVICE_NAME = "wayland-bluetooth-lock.service"


def get_last_cleared_timestamp():
    """获取上次清理日志时记录的截断时间戳"""
    if os.path.exists(LOG_CLEARED_MARKER):
        try:
            with open(LOG_CLEARED_MARKER, "r", encoding="utf-8") as f:
                ts = f.read().strip()
                if ts:
                    return ts
        except Exception:
            pass
    return None


def set_last_cleared_timestamp(clear=True):
    """设置或清除日志清理时间戳标记（纯用户态零提权方案）"""
    os.makedirs(CONFIG_DIR, exist_ok=True)
    if clear:
        now_str = datetime.now().strftime("%Y-%m-%d %H:%M:%S")
        with open(LOG_CLEARED_MARKER, "w", encoding="utf-8") as f:
            f.write(now_str)
        return now_str
    else:
        if os.path.exists(LOG_CLEARED_MARKER):
            try:
                os.remove(LOG_CLEARED_MARKER)
            except Exception:
                pass
        return None


def fetch_service_logs(since=None, lines=500):
    """从 journalctl 查询守护进程最近运行日志"""
    cmd = ["journalctl", "--user", "-u", SERVICE_NAME, "-n", str(lines), "--no-pager"]
    if since:
        cmd.extend(["--since", since])
    try:
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=5)
        return res.stdout.strip()
    except Exception as e:
        return f"获取日志失败: {e}"


class LogViewerWindow(Adw.Window):
    """专用的系统日志监控与查看器窗口"""
    def __init__(self, parent):
        super().__init__()
        self.set_title("守护进程运行日志")
        self.set_default_size(780, 560)
        self.set_transient_for(parent)
        self.set_modal(False)
        self.set_icon_name("wayland-bluetooth-lock")
        self.parent_win = parent

        self.connect("close-request", self.on_close_request)

        # 初始过滤状态：若已有清理标记则默认开启仅显示清理后
        self.show_only_cleared = bool(get_last_cleared_timestamp())

        # 主纵向容器
        main_box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        self.set_content(main_box)

        # 顶栏
        header_bar = Adw.HeaderBar()
        self.window_title = Adw.WindowTitle(
            title="守护进程运行日志",
            subtitle=SERVICE_NAME
        )
        header_bar.set_title_widget(self.window_title)

        # 顶栏左侧：刷新按钮、过滤切换
        self.btn_refresh = Gtk.Button(label="刷新")
        self.btn_refresh.set_tooltip_text("刷新最新日志")
        self.btn_refresh.connect("clicked", self.on_refresh_clicked)
        header_bar.pack_start(self.btn_refresh)

        self.btn_filter_toggle = Gtk.ToggleButton(label="仅显示清理后")
        self.btn_filter_toggle.set_tooltip_text("开启时仅显示最近一次清理之后的日志，关闭则查看全部历史")
        self.btn_filter_toggle.set_active(self.show_only_cleared)
        self.btn_filter_toggle.connect("toggled", self.on_filter_toggled)
        header_bar.pack_start(self.btn_filter_toggle)

        # 顶栏右侧：复制、清空
        self.btn_copy = Gtk.Button(label="复制日志")
        self.btn_copy.set_tooltip_text("复制当前显示的日志内容到系统剪贴板")
        self.btn_copy.connect("clicked", self.on_copy_clicked)
        header_bar.pack_end(self.btn_copy)

        self.btn_clear = Gtk.Button(label="清空日志")
        self.btn_clear.set_tooltip_text("标记清空当前日志（可通过切换开关随时查看完整历史）")
        self.btn_clear.connect("clicked", self.on_clear_clicked)
        header_bar.pack_end(self.btn_clear)

        main_box.append(header_bar)

        # 滚动日志文本区
        scrolled = Gtk.ScrolledWindow()
        scrolled.set_hexpand(True)
        scrolled.set_vexpand(True)

        self.text_view = Gtk.TextView()
        self.text_view.set_monospace(True)
        self.text_view.set_editable(False)
        self.text_view.set_cursor_visible(False)
        self.text_view.set_wrap_mode(Gtk.WrapMode.NONE)
        self.text_view.set_margin_top(10)
        self.text_view.set_margin_bottom(10)
        self.text_view.set_margin_start(12)
        self.text_view.set_margin_end(12)
        self.text_buffer = self.text_view.get_buffer()

        scrolled.set_child(self.text_view)
        main_box.append(scrolled)

        # 底栏状态指示
        status_box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=10)
        status_box.set_margin_start(14)
        status_box.set_margin_end(14)
        status_box.set_margin_top(6)
        status_box.set_margin_bottom(8)

        self.spinner = Gtk.Spinner()
        self.status_label = Gtk.Label(label="正在读取系统日志...", xalign=0)
        self.status_label.set_hexpand(True)
        self.status_label.add_css_class("caption")
        self.status_label.add_css_class("dim-label")

        status_box.append(self.spinner)
        status_box.append(self.status_label)
        main_box.append(status_box)

        # 首次加载
        self.load_logs_async()

    def on_close_request(self, _):
        self.parent_win.log_viewer = None
        return False

    def on_refresh_clicked(self, _):
        self.load_logs_async()

    def on_filter_toggled(self, btn):
        self.show_only_cleared = btn.get_active()
        self.load_logs_async()

    def on_copy_clicked(self, _):
        start = self.text_buffer.get_start_iter()
        end = self.text_buffer.get_end_iter()
        text = self.text_buffer.get_text(start, end, False)
        if text and text != "（暂无新日志记录）":
            disp = Gdk.Display.get_default()
            if disp:
                disp.get_clipboard().set(text)
                self.parent_win.show_toast("日志内容已复制到剪贴板")

    def on_clear_clicked(self, _):
        set_last_cleared_timestamp(clear=True)
        self.show_only_cleared = True
        self.btn_filter_toggle.set_active(True)
        self.load_logs_async()
        self.parent_win.show_toast("日志已清空（可在顶部关闭筛选随时恢复完整历史）")

    def load_logs_async(self):
        self.spinner.start()
        self.spinner.set_visible(True)
        self.btn_refresh.set_sensitive(False)
        self.status_label.set_text("正在读取系统日志...")

        since = get_last_cleared_timestamp() if self.show_only_cleared else None

        def worker():
            return fetch_service_logs(since=since, lines=500), since

        def on_done(res, err):
            if not self.get_visible():
                return
            self.spinner.stop()
            self.spinner.set_visible(False)
            self.btn_refresh.set_sensitive(True)

            if err or res is None:
                self.text_buffer.set_text(f"读取日志失败: {err}")
                self.status_label.set_text("读取日志出错")
                return

            log_content, used_since = res
            if not log_content or log_content == "-- No entries --":
                self.text_buffer.set_text("（暂无新日志记录）")
                line_count = 0
            else:
                self.text_buffer.set_text(log_content)
                line_count = len(log_content.splitlines())

            now_str = datetime.now().strftime("%H:%M:%S")
            if used_since:
                mode_desc = f"仅显示自 {used_since} 后的日志"
            else:
                mode_desc = "显示完整历史日志 (最近 500 条)"
            self.status_label.set_text(f"共 {line_count} 行 | {mode_desc} | 刷新于 {now_str}")

            # 滚动到底部
            end_iter = self.text_buffer.get_end_iter()
            self.text_view.scroll_to_iter(end_iter, 0.0, False, 0.0, 1.0)

        self.parent_win.run_async(worker, on_done)



class DeviceItem(GObject.Object):
    def __init__(self, name: str, mac: str, paired: bool = True):
        super().__init__()
        self.name = name
        self.mac = mac
        self.paired = paired


def get_bluetooth_devices(include_unpaired=False, current_mac=None):
    """
    智能获取蓝牙设备列表：
    1. 默认仅列出系统中已配对 (Paired) 的设备，杜绝周围大量匿名 BLE 信标刷屏；
    2. 自动过滤掉名字就是 MAC 地址的匿名未配对设备（如 C3-51-8D-8B-FD-59）；
    3. 确保当前已配置的 MAC 始终包含在列表中。
    """
    devices = []
    seen_macs = set()

    # 1. 查询真正已配对的设备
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

    # 2. 如果用户主动开启了“显示未配对设备”，才查询其余设备并过滤纯 MAC 匿名信标
    if include_unpaired:
        try:
            res_all = subprocess.run(["bluetoothctl", "devices"], capture_output=True, text=True, timeout=2)
            for line in res_all.stdout.strip().splitlines():
                parts = line.split(maxsplit=2)
                if len(parts) >= 3 and parts[0] == "Device":
                    mac = parts[1].upper()
                    name = parts[2].strip()
                    # 过滤纯 MAC 地址命名的临时广播设备（形如 C3-51-8D-8B-FD-59）
                    is_mac_name = name.replace('-', ':').upper() == mac
                    if mac not in seen_macs and not is_mac_name:
                        seen_macs.add(mac)
                        devices.append(DeviceItem(name=name, mac=mac, paired=False))
        except Exception as e:
            print(f"Warning: Failed to fetch all devices: {e}")

    # 3. 兜底保障：若当前配置的 MAC 不在已配对列表中，确保将其补充进来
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


class MainWindow(Adw.PreferencesWindow):
    def __init__(self, app):
        super().__init__(application=app, title="蓝牙动态锁设置")
        self.set_default_size(620, 720)
        self.set_icon_name("wayland-bluetooth-lock")
        self.log_viewer = None

        self.config = configparser.ConfigParser()
        self.load_config()

        # 页面与分组
        page = Adw.PreferencesPage()
        page.set_title("基本设置")
        page.set_icon_name("security-high-symbolic")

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
        page.add(status_group)

        # 2. 目标设备选择
        device_group = Adw.PreferencesGroup(title="目标蓝牙设备", description="离席判定绑定的手机、手环等设备")

        self.cur_target = self.config.get("bluetooth", "target_mac", fallback="").upper()
        if self.cur_target == "00:00:00:00:00:00":
            self.cur_target = ""
        self.device_store = Gio.ListStore.new(DeviceItem)

        self.device_combo = Adw.ComboRow(title="选择目标设备")
        self.device_combo.set_model(self.device_store)

        # 设置行内显示工厂（仅显示清晰的设备名称，不拥挤）
        row_factory = Gtk.SignalListItemFactory()
        def setup_row(f, item):
            label = Gtk.Label(xalign=1)
            label.set_ellipsize(3) # PANGO_ELLIPSIZE_END
            item.set_child(label)
        def bind_row(f, item):
            obj = item.get_item()
            if obj:
                item.get_child().set_text(obj.name)
        row_factory.connect("setup", setup_row)
        row_factory.connect("bind", bind_row)
        self.device_combo.set_factory(row_factory)

        # 设置下拉弹出列表工厂（双行设计：第1行设备名称+配对徽标，第2行完整MAC地址）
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

        # 手动输入 MAC 兜底
        self.mac_entry = Adw.EntryRow(title="目标设备 MAC 地址")
        self.mac_entry.set_text(self.cur_target)
        self.mac_entry.connect("changed", self.on_mac_entry_changed)
        device_group.add(self.mac_entry)

        # 刷新与扫描辅助行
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

        page.add(device_group)

        # 填充设备数据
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

        page.add(policy_group)

        # 4. 系统运行日志
        log_group = Adw.PreferencesGroup(title="系统运行日志", description="监控服务实时探测状态与事件记录")
        self.log_row = Adw.ActionRow(title="运行与探测日志", subtitle="查看实时蓝牙信号探测、离开超时与锁屏触发记录")

        log_btn_box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)

        self.btn_view_logs = Gtk.Button(label="查看日志")
        self.btn_view_logs.set_valign(Gtk.Align.CENTER)
        self.btn_view_logs.connect("clicked", self.on_open_logs)

        self.btn_clear_logs = Gtk.Button(label="清理日志")
        self.btn_clear_logs.set_valign(Gtk.Align.CENTER)
        self.btn_clear_logs.connect("clicked", self.on_clear_logs)

        log_btn_box.append(self.btn_view_logs)
        log_btn_box.append(self.btn_clear_logs)
        self.log_row.add_suffix(log_btn_box)
        log_group.add(self.log_row)
        page.add(log_group)

        # 5. 保存按钮
        save_group = Adw.PreferencesGroup()
        save_btn = Gtk.Button(label="保存配置并即时热重载")
        save_btn.add_css_class("suggested-action")
        save_btn.add_css_class("pill")
        save_btn.set_halign(Gtk.Align.CENTER)
        save_btn.set_margin_top(12)
        save_btn.set_margin_bottom(12)
        save_btn.connect("clicked", self.on_save_config)
        save_group.add(save_btn)
        page.add(save_group)

        self.add(page)

    def load_config(self):
        target = CONFIG_PATH if os.path.exists(CONFIG_PATH) else DEV_CONFIG_PATH
        if not os.path.exists(target):
            target = os.path.join(os.path.dirname(os.path.abspath(__file__)), "config.ini.example")
        if os.path.exists(target):
            self.config.read(target, encoding="utf-8")
        else:
            self.config["bluetooth"] = {"target_mac": "", "away_timeout_seconds": "25", "pre_lock_warning_seconds": "5"}
            self.config["policy"] = {"bluetooth_priority_lock": "true", "respect_inhibit": "false"}
            self.config["advanced"] = {"unlock_grace_period_seconds": "6"}

    def run_async(self, worker_func, on_done=None):
        """在后台线程执行耗时任务，并在主线程回调更新 UI，避免界面卡死"""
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
        """重新拉取设备并刷新下拉菜单列表"""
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
            self.status_row.set_subtitle("🟢 服务正在运行")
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

        if not self.config.has_section("bluetooth"):
            self.config.add_section("bluetooth")
        if not self.config.has_section("policy"):
            self.config.add_section("policy")
        if not self.config.has_section("advanced"):
            self.config.add_section("advanced")

        self.config.set("bluetooth", "target_mac", mac)
        self.config.set("bluetooth", "away_timeout_seconds", str(int(self.away_spin.get_value())))
        self.config.set("bluetooth", "pre_lock_warning_seconds", str(int(self.warn_spin.get_value())))
        self.config.set("policy", "bluetooth_priority_lock", "true" if self.prio_switch.get_active() else "false")
        self.config.set("policy", "respect_inhibit", "true" if self.inhibit_switch.get_active() else "false")

        os.makedirs(CONFIG_DIR, exist_ok=True)
        # 原子写入 ~/.config
        tmp_cfg = CONFIG_PATH + ".tmp"
        with open(tmp_cfg, "w", encoding="utf-8") as f:
            self.config.write(f)
        os.replace(tmp_cfg, CONFIG_PATH)

        # 同步写入 ~/Dev/
        try:
            with open(DEV_CONFIG_PATH, "w", encoding="utf-8") as f:
                self.config.write(f)
        except Exception:
            pass

        self.show_toast("配置已保存！守护进程已自动热重载新参数。")

    def on_open_logs(self, _):
        if self.log_viewer is not None:
            self.log_viewer.present()
            self.log_viewer.load_logs_async()
        else:
            self.log_viewer = LogViewerWindow(self)
            self.log_viewer.present()

    def on_clear_logs(self, _):
        set_last_cleared_timestamp(clear=True)
        self.show_toast("运行日志已清理（可在日志窗口随时查看全部历史）")
        if self.log_viewer is not None and self.log_viewer.get_visible():
            self.log_viewer.show_only_cleared = True
            self.log_viewer.btn_filter_toggle.set_active(True)
            self.log_viewer.load_logs_async()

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
