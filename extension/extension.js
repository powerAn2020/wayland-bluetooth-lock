import GObject from 'gi://GObject';
import St from 'gi://St';
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import Clutter from 'gi://Clutter';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as PanelMenu from 'resource:///org/gnome/shell/ui/panelMenu.js';
import * as PopupMenu from 'resource:///org/gnome/shell/ui/popupMenu.js';
import { Extension } from 'resource:///org/gnome/shell/extensions/extension.js';

const DynamicLockInterface = `
<node>
  <interface name="org.poweran.DynamicLock">
    <property name="State" type="s" access="read"/>
    <property name="TargetMac" type="s" access="read"/>
    <property name="DeviceName" type="s" access="read"/>
    <property name="Rssi" type="n" access="read"/>
    <property name="Enabled" type="b" access="readwrite"/>
    <method name="ToggleEnabled">
      <arg type="b" direction="out" name="new_state"/>
    </method>
    <method name="SetEnabled">
      <arg type="b" direction="in" name="enable"/>
    </method>
    <method name="OpenSettings"/>
    <method name="ReloadConfig"/>
  </interface>
</node>`;

const DynamicLockProxy = Gio.DBusProxy.makeProxyWrapper(DynamicLockInterface);

const DynamicLockIndicator = GObject.registerClass(
class DynamicLockIndicator extends PanelMenu.Button {
    _init(extension) {
        super._init(0.0, 'DynamicLockIndicator');
        this._extension = extension;

        // 顶栏图标
        this._icon = new St.Icon({
            icon_name: 'security-high-symbolic',
            style_class: 'system-status-icon',
        });
        this.add_child(this._icon);

        // 构建菜单结构
        this._buildMenu();

        // 异步空闲防抖队列
        this._updateIdleId = 0;

        // 连接 D-Bus Proxy
        this._proxy = null;
        this._propChangedId = 0;
        this._nameOwnerChangedId = 0;
        this._initProxy();
    }

    _buildMenu() {
        // 标题与状态区
        this._titleItem = new PopupMenu.PopupMenuItem('🛡️ 蓝牙动态锁', { reactive: false });
        this._titleItem.label.add_style_class_name('dynamic-lock-title');
        this.menu.addMenuItem(this._titleItem);

        this._deviceItem = new PopupMenu.PopupMenuItem('📱 设备: 获取中...', { reactive: false });
        this._deviceItem.label.add_style_class_name('dynamic-lock-dim');
        this.menu.addMenuItem(this._deviceItem);

        this._stateItem = new PopupMenu.PopupMenuItem('● 状态: 初始化中', { reactive: false });
        this.menu.addMenuItem(this._stateItem);

        this._signalItem = new PopupMenu.PopupMenuItem('📶 信号: -- dBm', { reactive: false });
        this._signalItem.label.add_style_class_name('dynamic-lock-dim');
        this.menu.addMenuItem(this._signalItem);

        this.menu.addMenuItem(new PopupMenu.PopupSeparatorMenuItem());

        // 快捷启闭开关
        this._switchItem = new PopupMenu.PopupSwitchMenuItem('启用人走自动锁定', true);
        this._switchItem.connect('toggled', (item, state) => {
            if (this._proxy) {
                this._proxy.SetEnabledRemote(state, (result, error) => {
                    if (error) {
                        console.error('[DynamicLock] Failed to set enabled:', error);
                    }
                });
            }
        });
        this.menu.addMenuItem(this._switchItem);

        this.menu.addMenuItem(new PopupMenu.PopupSeparatorMenuItem());

        // 设置面板入口
        this._settingsItem = new PopupMenu.PopupMenuItem('⚙️ 打开详细设置...');
        this._settingsItem.connect('activate', () => {
            if (this._proxy) {
                this._proxy.OpenSettingsRemote((result, error) => {
                    if (error) {
                        // 兜底本地异步启动
                        GLib.spawn_command_line_async('wayland-bluetooth-lock-config');
                    }
                });
            } else {
                GLib.spawn_command_line_async('wayland-bluetooth-lock-config');
            }
        });
        this.menu.addMenuItem(this._settingsItem);

        // 重载配置按钮
        this._reloadItem = new PopupMenu.PopupMenuItem('🔄 刷新状态与配置');
        this._reloadItem.connect('activate', () => {
            if (this._proxy) {
                this._proxy.ReloadConfigRemote((result, error) => {
                    this._updateUI();
                });
            }
        });
        this.menu.addMenuItem(this._reloadItem);
    }

    _initProxy() {
        try {
            this._proxy = new DynamicLockProxy(
                Gio.DBus.session,
                'org.poweran.DynamicLock',
                '/org/poweran/DynamicLock',
                (proxy, error) => {
                    if (error) {
                        console.warn('[DynamicLock] D-Bus proxy init error:', error);
                        this._setOfflineUI();
                    } else {
                        this._propChangedId = this._proxy.connect('g-properties-changed', () => {
                            this._queueUpdateUI();
                        });
                        this._queueUpdateUI();
                    }
                }
            );

            // 监听服务所有者在线状态（支持服务重启自动重连）
            this._nameOwnerChangedId = Gio.DBus.session.signal_subscribe(
                'org.freedesktop.DBus',
                'org.freedesktop.DBus',
                'NameOwnerChanged',
                '/org/freedesktop/DBus',
                'org.poweran.DynamicLock',
                Gio.DBusSignalFlags.NONE,
                (conn, sender, path, iface, signal, params) => {
                    const [name, oldOwner, newOwner] = params.unpack();
                    if (newOwner && newOwner.length > 0) {
                        console.log('[DynamicLock] Service connected.');
                        this._queueUpdateUI();
                    } else {
                        console.log('[DynamicLock] Service disconnected.');
                        this._setOfflineUI();
                    }
                }
            );
        } catch (e) {
            console.error('[DynamicLock] Failed to create D-Bus proxy:', e);
            this._setOfflineUI();
        }
    }

    _queueUpdateUI() {
        if (this._updateIdleId) return;
        this._updateIdleId = GLib.idle_add(GLib.PRIORITY_DEFAULT_IDLE, () => {
            this._updateIdleId = 0;
            this._updateUI();
            return GLib.SOURCE_REMOVE;
        });
    }

    _setTextIfChanged(item, newText) {
        if (item && item.label && item.label.text !== newText) {
            item.label.text = newText;
        }
    }

    _setIconIfChanged(iconName, opacity) {
        if (this._icon.icon_name !== iconName) {
            this._icon.icon_name = iconName;
        }
        if (this._icon.opacity !== opacity) {
            this._icon.opacity = opacity;
        }
    }

    _setOfflineUI() {
        this._setIconIfChanged('security-low-symbolic', 140);
        this._setTextIfChanged(this._stateItem, '⚪ 状态: 后台服务未运行');
        this._setTextIfChanged(this._deviceItem, '📱 设备: --');
        this._setTextIfChanged(this._signalItem, '📶 信号: --');
        if (this._switchItem.state !== false) {
            this._switchItem.setToggleState(false);
        }
    }

    _updateUI() {
        if (!this._proxy || !this._proxy.g_name_owner) {
            this._setOfflineUI();
            return;
        }

        const enabled = this._proxy.Enabled !== undefined ? this._proxy.Enabled : true;
        const state = this._proxy.State || 'UNKNOWN';
        const deviceName = this._proxy.DeviceName || '蓝牙设备';
        const targetMac = this._proxy.TargetMac || '';
        const rssi = this._proxy.Rssi !== undefined ? this._proxy.Rssi : 0;

        // 1. 开关状态
        if (this._switchItem.state !== enabled) {
            this._switchItem.setToggleState(enabled);
        }

        // 2. 设备与信号
        this._setTextIfChanged(this._deviceItem, `📱 设备: ${deviceName}`);
        if (rssi !== 0) {
            this._setTextIfChanged(this._signalItem, `📶 信号: ${rssi} dBm (${targetMac})`);
        } else {
            this._setTextIfChanged(this._signalItem, `📶 目标: ${targetMac}`);
        }

        // 3. 状态与图标映射
        if (!enabled || state === 'PAUSED') {
            this._setIconIfChanged('security-low-symbolic', 160);
            this._setTextIfChanged(this._stateItem, '⚪ 状态: 已手动暂停锁定');
        } else if (state === 'PROTECTED') {
            this._setIconIfChanged('security-high-symbolic', 255);
            this._setTextIfChanged(this._stateItem, '🟢 状态: 守护中 (手机在场)');
        } else if (state === 'MANUAL_OVERRIDE') {
            this._setIconIfChanged('security-medium-symbolic', 255);
            this._setTextIfChanged(this._stateItem, '🟡 状态: 手动豁免中 (等待手机重连)');
        } else if (state === 'PRE_LOCK_WARNING') {
            this._setIconIfChanged('security-high-symbolic', 255);
            this._setTextIfChanged(this._stateItem, '🔴 状态: ⚠️ 离席预警中 (即将锁屏)');
        } else if (state === 'LOCKED_AWAY') {
            this._setIconIfChanged('security-high-symbolic', 255);
            this._setTextIfChanged(this._stateItem, '🔒 状态: 离席已锁定 (休眠中)');
        } else {
            this._setIconIfChanged('security-high-symbolic', 220);
            this._setTextIfChanged(this._stateItem, `● 状态: ${state}`);
        }
    }

    destroy() {
        if (this._updateIdleId > 0) {
            GLib.Source.remove(this._updateIdleId);
            this._updateIdleId = 0;
        }
        if (this._nameOwnerChangedId > 0) {
            Gio.DBus.session.signal_unsubscribe(this._nameOwnerChangedId);
            this._nameOwnerChangedId = 0;
        }
        if (this._proxy && this._propChangedId > 0) {
            this._proxy.disconnect(this._propChangedId);
            this._propChangedId = 0;
        }
        this._proxy = null;
        super.destroy();
    }
});

export default class DynamicLockExtension extends Extension {
    enable() {
        this._indicator = new DynamicLockIndicator(this);
        Main.panel.addToStatusArea(this.uuid, this._indicator, 1);
    }

    disable() {
        if (this._indicator) {
            this._indicator.destroy();
            this._indicator = null;
        }
    }
}
