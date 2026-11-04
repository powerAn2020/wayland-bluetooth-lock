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
  <interface name="org.zorin.DynamicLock">
    <property name="State" type="s" access="read"/>
    <property name="TargetMac" type="s" access="read"/>
    <property name="DeviceName" type="s" access="read"/>
    <property name="Rssi" type="n" access="read"/>
    <property name="Enabled" type="b" access="readwrite"/>
    <property name="EnableTrustedUnlock" type="b" access="readwrite"/>
    <property name="InTrustedWifi" type="b" access="read"/>
    <property name="CanUnlock" type="b" access="read"/>
    <property name="ActiveTrustedEnv" type="s" access="read"/>
    <property name="CurrentSsid" type="s" access="read"/>
    <property name="CurrentBssid" type="s" access="read"/>
    <method name="ToggleEnabled">
      <arg type="b" direction="out" name="new_state"/>
    </method>
    <method name="SetEnabled">
      <arg type="b" direction="in" name="enable"/>
    </method>
    <method name="ToggleTrustedUnlock">
      <arg type="b" direction="out" name="new_state"/>
    </method>
    <method name="SetTrustedUnlock">
      <arg type="b" direction="in" name="enable"/>
    </method>
    <method name="GetCurrentWifiInfo">
      <arg type="s" direction="out" name="ssid"/>
      <arg type="s" direction="out" name="bssid"/>
      <arg type="y" direction="out" name="strength"/>
      <arg type="s" direction="out" name="gateway_ip"/>
      <arg type="s" direction="out" name="gateway_mac"/>
    </method>
    <method name="OpenSettings"/>
    <method name="ReloadConfig"/>
  </interface>
</node>`;

const DynamicLockProxy = Gio.DBusProxy.makeProxyWrapper(DynamicLockInterface);

/**
 * 锁屏交互与回车免密放行管理器
 */
class LockScreenUnlockManager {
    constructor(extension) {
        this._extension = extension;
        this._badge = null;
        this._badgeLabel = null;
        this._stageEventId = 0;
        this._lockedChangedId = 0;

        // 监听锁屏状态变化
        if (Main.screenShield) {
            this._lockedChangedId = Main.screenShield.connect('locked-changed', () => {
                if (Main.screenShield.locked) {
                    this._ensureBadge();
                } else {
                    this._cleanupBadge();
                }
            });
        }

        // 捕获阶段按键监听 (回车敲击免密判定)
        this._stageEventId = global.stage.connect('captured-event', (stage, event) => {
            return this._handleCapturedEvent(event);
        });
    }

    get _proxy() {
        return this._extension.proxy;
    }

    get canUnlock() {
        if (!this._proxy || !this._proxy.g_name_owner) return false;
        return !!this._proxy.CanUnlock;
    }

    get activeTrustedEnv() {
        if (!this._proxy || !this._proxy.g_name_owner) return '';
        return this._proxy.ActiveTrustedEnv || '';
    }

    _handleCapturedEvent(event) {
        if (!Main.screenShield || !Main.screenShield.locked)
            return Clutter.EVENT_PROPAGATE;

        if (event.type() !== Clutter.EventType.KEY_PRESS)
            return Clutter.EVENT_PROPAGATE;

        const symbol = event.get_key_symbol();
        if (symbol === Clutter.KEY_Return || symbol === Clutter.KEY_KP_Enter) {
            if (this.canUnlock) {
                // 若用户已在密码输入框中手动键入了字符，放行让 PAM 验证
                const entryText = Main.screenShield._dialog?._authPrompt?._entry?.get_text?.() || 
                                  Main.screenShield._dialog?._authPrompt?._entry?.text || '';
                if (entryText && entryText.trim().length > 0) {
                    return Clutter.EVENT_PROPAGATE;
                }

                console.log('[DynamicLock] Enter pressed with CanUnlock=true; performing trusted unlock!');
                this.performUnlock();
                return Clutter.EVENT_STOP;
            }
        }

        return Clutter.EVENT_PROPAGATE;
    }

    performUnlock() {
        try {
            // 300ms 超时看门狗，绝不阻塞原生密码界面
            let watchdog = GLib.timeout_add(GLib.PRIORITY_DEFAULT, 300, () => {
                console.warn('[DynamicLock] Unlock watchdog: screenShield took > 300ms');
                return GLib.SOURCE_REMOVE;
            });

            if (Main.screenShield._dialog && Main.screenShield._dialog._authPrompt) {
                try {
                    Main.screenShield._dialog._authPrompt.cancel();
                } catch (e) {
                    // ignore
                }
            }

            Main.screenShield.deactivate(true);
            GLib.source_remove(watchdog);
        } catch (e) {
            console.error('[DynamicLock] Failed to deactivate screenShield:', e);
        }
    }

    _ensureBadge() {
        if (!Main.screenShield || !Main.screenShield.locked) return;
        if (!Main.screenShield._dialog || !Main.screenShield._dialog._promptBox) return;

        const promptBox = Main.screenShield._dialog._promptBox;
        if (this._badge && this._badge.get_parent() === promptBox) {
            this.updateBadge();
            return;
        }

        this._cleanupBadge();

        this._badge = new St.Button({
            style_class: 'dynamic-lock-badge',
            reactive: true,
            can_focus: false,
            x_align: Clutter.ActorAlign.CENTER,
            y_align: Clutter.ActorAlign.CENTER,
        });

        this._badgeLabel = new St.Label({
            style_class: 'dynamic-lock-badge-label',
            text: '🛡️ 蓝牙可信设备就绪 · 按 Enter 免密解锁',
        });
        this._badge.set_child(this._badgeLabel);

        this._badge.connect('clicked', () => {
            if (this.canUnlock) {
                this.performUnlock();
            }
        });

        promptBox.add_child(this._badge);
        this.updateBadge();
    }

    updateBadge() {
        if (!this._badge || !this._badgeLabel) {
            if (Main.screenShield && Main.screenShield.locked) {
                this._ensureBadge();
            }
            return;
        }

        if (this.canUnlock && Main.screenShield && Main.screenShield.locked) {
            const env = this.activeTrustedEnv;
            const envText = env ? ` (${env})` : '';
            this._badgeLabel.text = `🛡️ 蓝牙可信设备就绪${envText} · 按 Enter 免密解锁`;
            this._badge.show();
        } else {
            this._badge.hide();
        }
    }

    _cleanupBadge() {
        if (this._badge) {
            try {
                this._badge.destroy();
            } catch (e) {
                // ignore
            }
            this._badge = null;
            this._badgeLabel = null;
        }
    }

    destroy() {
        if (this._stageEventId > 0) {
            global.stage.disconnect(this._stageEventId);
            this._stageEventId = 0;
        }
        if (this._lockedChangedId > 0 && Main.screenShield) {
            Main.screenShield.disconnect(this._lockedChangedId);
            this._lockedChangedId = 0;
        }
        this._cleanupBadge();
    }
}

/**
 * 顶栏菜单指示器组件
 */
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

        // 初始刷新
        this.updateUI();
    }

    get _proxy() {
        return this._extension.proxy;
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

        // 2.0 新增：可信环境状态行
        this._envItem = new PopupMenu.PopupMenuItem('🌐 环境: 未就绪', { reactive: false });
        this._envItem.label.add_style_class_name('dynamic-lock-dim');
        this.menu.addMenuItem(this._envItem);

        this.menu.addMenuItem(new PopupMenu.PopupSeparatorMenuItem());

        // 开关 1：离开自动锁定
        this._switchItem = new PopupMenu.PopupSwitchMenuItem('人走离开自动锁定', true);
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

        // 开关 2：2.0 可信环境免密解锁
        this._trustedUnlockSwitchItem = new PopupMenu.PopupSwitchMenuItem('可信环境免密解锁', false);
        this._trustedUnlockSwitchItem.connect('toggled', (item, state) => {
            if (this._proxy) {
                this._proxy.SetTrustedUnlockRemote(state, (result, error) => {
                    if (error) {
                        console.error('[DynamicLock] Failed to set trusted unlock:', error);
                    }
                });
            }
        });
        this.menu.addMenuItem(this._trustedUnlockSwitchItem);

        this.menu.addMenuItem(new PopupMenu.PopupSeparatorMenuItem());

        // 设置面板入口
        this._settingsItem = new PopupMenu.PopupMenuItem('⚙️ 详细设置...');
        this._settingsItem.connect('activate', () => {
            if (this._proxy) {
                this._proxy.OpenSettingsRemote((result, error) => {
                    if (error) {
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
                    this.updateUI();
                });
            }
        });
        this.menu.addMenuItem(this._reloadItem);
    }

    setOfflineUI() {
        this._icon.icon_name = 'security-low-symbolic';
        this._icon.opacity = 140;
        this._stateItem.label.text = '⚪ 状态: 后台服务未运行';
        this._deviceItem.label.text = '📱 设备: --';
        this._signalItem.label.text = '📶 信号: --';
        this._envItem.label.text = '🌐 环境: 服务离线';
        this._switchItem.setToggleState(false);
        this._trustedUnlockSwitchItem.setToggleState(false);
    }

    updateUI() {
        if (!this._proxy || !this._proxy.g_name_owner) {
            this.setOfflineUI();
            return;
        }

        const enabled = this._proxy.Enabled !== undefined ? this._proxy.Enabled : true;
        const trustedUnlock = this._proxy.EnableTrustedUnlock !== undefined ? this._proxy.EnableTrustedUnlock : false;
        const inTrusted = this._proxy.InTrustedWifi !== undefined ? this._proxy.InTrustedWifi : false;
        const activeEnv = this._proxy.ActiveTrustedEnv || '';
        const currentSsid = this._proxy.CurrentSsid || '';
        const state = this._proxy.State || 'UNKNOWN';
        const deviceName = this._proxy.DeviceName || '蓝牙设备';
        const targetMac = this._proxy.TargetMac || '';
        const rssi = this._proxy.Rssi !== undefined ? this._proxy.Rssi : 0;

        // 1. 开关状态
        this._switchItem.setToggleState(enabled);
        this._trustedUnlockSwitchItem.setToggleState(trustedUnlock);

        // 2. 设备与信号
        this._deviceItem.label.text = `📱 设备: ${deviceName}`;
        if (rssi !== 0) {
            this._signalItem.label.text = `📶 信号: ${rssi} dBm (${targetMac})`;
        } else {
            this._signalItem.label.text = `📶 目标: ${targetMac}`;
        }

        // 3. 可信网络环境信息
        if (!trustedUnlock) {
            this._envItem.label.text = '🌐 环境: 免密解锁未开启';
        } else if (inTrusted) {
            this._envItem.label.text = `🌐 环境: ${activeEnv || currentSsid} (可信)`;
        } else if (currentSsid && currentSsid.length > 0) {
            this._envItem.label.text = `🌐 环境: ${currentSsid} (未信任)`;
        } else {
            this._envItem.label.text = '🌐 环境: 未连接 Wi-Fi';
        }

        // 4. 状态与图标映射
        if (!enabled || state === 'PAUSED') {
            this._icon.icon_name = 'security-low-symbolic';
            this._icon.opacity = 160;
            this._stateItem.label.text = '⚪ 状态: 已手动暂停锁定';
        } else if (state === 'PROTECTED') {
            this._icon.icon_name = 'security-high-symbolic';
            this._icon.opacity = 255;
            this._stateItem.label.text = '🟢 状态: 守护中 (手机在场)';
        } else if (state === 'MANUAL_OVERRIDE') {
            this._icon.icon_name = 'security-medium-symbolic';
            this._icon.opacity = 255;
            this._stateItem.label.text = '🟡 状态: 手动豁免中 (等待手机重连)';
        } else if (state === 'PRE_LOCK_WARNING') {
            this._icon.icon_name = 'security-high-symbolic';
            this._icon.opacity = 255;
            this._stateItem.label.text = '🔴 状态: ⚠️ 离席预警中 (即将锁屏)';
        } else if (state === 'LOCKED_AWAY') {
            this._icon.icon_name = 'security-high-symbolic';
            this._icon.opacity = 255;
            if (this._proxy.CanUnlock) {
                this._stateItem.label.text = '🔓 状态: 回席就绪 (按 Enter 解锁)';
            } else {
                this._stateItem.label.text = '🔒 状态: 离席已锁定';
            }
        } else {
            this._icon.icon_name = 'security-high-symbolic';
            this._icon.opacity = 220;
            this._stateItem.label.text = `● 状态: ${state}`;
        }
    }
});

export default class DynamicLockExtension extends Extension {
    enable() {
        this.proxy = null;
        this._propChangedId = 0;
        this._nameOwnerChangedId = 0;

        // 初始化 D-Bus Proxy
        this._initProxy();

        // 注册顶栏指示器
        this._indicator = new DynamicLockIndicator(this);
        Main.panel.addToStatusArea(this.uuid, this._indicator, 1);

        // 注册锁屏免密管理器
        this._unlockManager = new LockScreenUnlockManager(this);
    }

    _initProxy() {
        try {
            this.proxy = new DynamicLockProxy(
                Gio.DBus.session,
                'org.zorin.DynamicLock',
                '/org/zorin/DynamicLock',
                (proxy, error) => {
                    if (error) {
                        console.warn('[DynamicLock] D-Bus proxy init error:', error);
                        if (this._indicator) this._indicator.setOfflineUI();
                    } else {
                        this._propChangedId = this.proxy.connect('g-properties-changed', () => {
                            if (this._indicator) this._indicator.updateUI();
                            if (this._unlockManager) this._unlockManager.updateBadge();
                        });
                        if (this._indicator) this._indicator.updateUI();
                        if (this._unlockManager) this._unlockManager.updateBadge();
                    }
                }
            );

            // 监听服务在线状态
            this._nameOwnerChangedId = Gio.DBus.session.signal_subscribe(
                'org.freedesktop.DBus',
                'org.freedesktop.DBus',
                'NameOwnerChanged',
                '/org/freedesktop/DBus',
                'org.zorin.DynamicLock',
                Gio.DBusSignalFlags.NONE,
                (conn, sender, path, iface, signal, params) => {
                    const [name, oldOwner, newOwner] = params.unpack();
                    if (newOwner && newOwner.length > 0) {
                        console.log('[DynamicLock] Daemon service connected.');
                        if (this._indicator) this._indicator.updateUI();
                        if (this._unlockManager) this._unlockManager.updateBadge();
                    } else {
                        console.log('[DynamicLock] Daemon service disconnected.');
                        if (this._indicator) this._indicator.setOfflineUI();
                        if (this._unlockManager) this._unlockManager.updateBadge();
                    }
                }
            );
        } catch (e) {
            console.error('[DynamicLock] Failed to create D-Bus proxy:', e);
            if (this._indicator) this._indicator.setOfflineUI();
        }
    }

    disable() {
        if (this._nameOwnerChangedId > 0) {
            Gio.DBus.session.signal_unsubscribe(this._nameOwnerChangedId);
            this._nameOwnerChangedId = 0;
        }
        if (this.proxy && this._propChangedId > 0) {
            this.proxy.disconnect(this._propChangedId);
            this._propChangedId = 0;
        }
        this.proxy = null;

        if (this._unlockManager) {
            this._unlockManager.destroy();
            this._unlockManager = null;
        }

        if (this._indicator) {
            this._indicator.destroy();
            this._indicator = null;
        }
    }
}
