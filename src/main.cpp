#include <gio/gio.h>
#include <glib.h>
#include <glib-unix.h>
#include <iostream>
#include <string>
#include <chrono>
#include <algorithm>
#include <csignal>
#include <cstdint>
#include <memory>
#include <vector>
#include <fstream>
#include <sstream>

enum class DaemonState {
    INITIALIZING,
    PROTECTED,           // 正常受保护态：手机在场，屏幕开
    PRE_LOCK_WARNING,    // 离开预警态：已离席，发出前摇提示
    LOCKED_AWAY,         // 离席已锁屏态：屏幕已锁
    MANUAL_OVERRIDE,     // 手动解锁豁免态：手机不在场时手动解锁，不反复锁屏，等待重连
    PAUSED               // 用户手动暂停/禁用状态
};

const char* state_to_string(DaemonState s) {
    switch (s) {
        case DaemonState::INITIALIZING: return "INITIALIZING";
        case DaemonState::PROTECTED: return "PROTECTED";
        case DaemonState::PRE_LOCK_WARNING: return "PRE_LOCK_WARNING";
        case DaemonState::LOCKED_AWAY: return "LOCKED_AWAY";
        case DaemonState::MANUAL_OVERRIDE: return "MANUAL_OVERRIDE";
        case DaemonState::PAUSED: return "PAUSED";
    }
    return "UNKNOWN";
}

struct TrustedEnvironment {
    std::string id;          // e.g. "office", "home"
    std::string name;        // e.g. "公司工位"
    bool enabled = true;
    std::string ssid;        // e.g. "Company_Office_5G"
    std::string bssid;       // e.g. "12:34:56:78:9A:BC"
    int bssid_mask = 0;      // 0 = exact, 24 = prefix 3 bytes, etc.
    std::string gateway_mac; // e.g. "AA:BB:CC:11:22:33" (optional)
};

struct Config {
    std::string target_mac = "";
    int away_timeout_sec = 25;
    int pre_lock_warning_sec = 5;
    int unlock_rssi_threshold = -80; // 2.0 近场解锁允许的最大距离信号衰减阈值 (dBm)
    bool bluetooth_priority_lock = true;
    bool respect_inhibit = false;
    bool enable_trusted_unlock = false; // 2.0 默认关闭，需用户显式配置并启用
    int unlock_grace_period_sec = 6;
    int wake_recheck_seconds = 3; // 2.0 唤醒屏幕后防脏状态重验等待时间 (秒)
    std::vector<TrustedEnvironment> trusted_envs;
};

static const gchar g_dynamic_lock_introspection_xml[] =
    "<node>"
    "  <interface name='org.zorin.DynamicLock'>"
    "    <property name='State' type='s' access='read'/>"
    "    <property name='TargetMac' type='s' access='read'/>"
    "    <property name='DeviceName' type='s' access='read'/>"
    "    <property name='Rssi' type='n' access='read'/>"
    "    <property name='Enabled' type='b' access='readwrite'/>"
    "    <property name='EnableTrustedUnlock' type='b' access='readwrite'/>"
    "    <property name='InTrustedWifi' type='b' access='read'/>"
    "    <property name='CanUnlock' type='b' access='read'/>"
    "    <property name='ActiveTrustedEnv' type='s' access='read'/>"
    "    <property name='CurrentSsid' type='s' access='read'/>"
    "    <property name='CurrentBssid' type='s' access='read'/>"
    "    <method name='ToggleEnabled'>"
    "      <arg type='b' direction='out' name='new_state'/>"
    "    </method>"
    "    <method name='SetEnabled'>"
    "      <arg type='b' direction='in' name='enable'/>"
    "    </method>"
    "    <method name='ToggleTrustedUnlock'>"
    "      <arg type='b' direction='out' name='new_state'/>"
    "    </method>"
    "    <method name='SetTrustedUnlock'>"
    "      <arg type='b' direction='in' name='enable'/>"
    "    </method>"
    "    <method name='GetCurrentWifiInfo'>"
    "      <arg type='s' direction='out' name='ssid'/>"
    "      <arg type='s' direction='out' name='bssid'/>"
    "      <arg type='y' direction='out' name='strength'/>"
    "      <arg type='s' direction='out' name='gateway_ip'/>"
    "      <arg type='s' direction='out' name='gateway_mac'/>"
    "    </method>"
    "    <method name='OpenSettings'/>"
    "    <method name='ReloadConfig'/>"
    "  </interface>"
    "</node>";

class BluetoothLockDaemon {
public:
    BluetoothLockDaemon(const std::string& config_path) : m_config_path(config_path) {
        m_loop = g_main_loop_new(nullptr, FALSE);
        m_last_wake_time = std::chrono::steady_clock::now();
        m_last_wifi_check_time = std::chrono::steady_clock::now();
        m_last_near_time = std::chrono::steady_clock::time_point::min();
    }

    ~BluetoothLockDaemon() {
        stop_discovery();
        if (m_name_owner_id > 0) g_bus_unown_name(m_name_owner_id);
        if (m_dbus_reg_id > 0 && m_session_bus) g_dbus_connection_unregister_object(m_session_bus, m_dbus_reg_id);
        if (m_bluez_sub_id > 0 && m_system_bus) g_dbus_connection_signal_unsubscribe(m_system_bus, m_bluez_sub_id);
        if (m_nm_sub_id > 0 && m_system_bus) g_dbus_connection_signal_unsubscribe(m_system_bus, m_nm_sub_id);
        if (m_sleep_sub_id > 0 && m_system_bus) g_dbus_connection_signal_unsubscribe(m_system_bus, m_sleep_sub_id);
        if (m_screensaver_sub_id > 0 && m_session_bus) g_dbus_connection_signal_unsubscribe(m_session_bus, m_screensaver_sub_id);
        if (m_timer_id > 0) g_source_remove(m_timer_id);
        if (m_node_info) g_dbus_node_info_unref(m_node_info);
        if (m_system_bus) g_object_unref(m_system_bus);
        if (m_session_bus) g_object_unref(m_session_bus);
        if (m_file_monitor) g_object_unref(m_file_monitor);
        if (m_loop) g_main_loop_unref(m_loop);
    }

    bool init() {
        load_config();
        setup_file_monitor();

        GError* error = nullptr;
        m_system_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &error);
        if (!m_system_bus) {
            std::cerr << "[ERROR] Failed to connect to System Bus: " << (error ? error->message : "unknown") << std::endl;
            if (error) g_error_free(error);
            return false;
        }

        m_session_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
        if (!m_session_bus) {
            std::cerr << "[ERROR] Failed to connect to Session Bus: " << (error ? error->message : "unknown") << std::endl;
            if (error) g_error_free(error);
            return false;
        }

        // 注册 D-Bus 服务
        register_dbus_server();

        // 订阅 BlueZ PropertiesChanged
        m_bluez_sub_id = g_dbus_connection_signal_subscribe(
            m_system_bus,
            "org.bluez",
            "org.freedesktop.DBus.Properties",
            "PropertiesChanged",
            nullptr,
            nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE,
            on_bluez_signal_thunk,
            this,
            nullptr
        );

        // 订阅 NetworkManager PropertiesChanged (监听 Wi-Fi 接入/漫游/断开)
        m_nm_sub_id = g_dbus_connection_signal_subscribe(
            m_system_bus,
            "org.freedesktop.NetworkManager",
            "org.freedesktop.DBus.Properties",
            "PropertiesChanged",
            nullptr,
            nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE,
            on_nm_signal_thunk,
            this,
            nullptr
        );

        // 订阅 logind PrepareForSleep (监听休眠与唤醒防脏状态机制)
        m_sleep_sub_id = g_dbus_connection_signal_subscribe(
            m_system_bus,
            "org.freedesktop.login1",
            "org.freedesktop.login1.Manager",
            "PrepareForSleep",
            "/org/freedesktop/login1",
            nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE,
            on_prepare_for_sleep_thunk,
            this,
            nullptr
        );

        // 订阅 ScreenSaver ActiveChanged
        m_screensaver_sub_id = g_dbus_connection_signal_subscribe(
            m_session_bus,
            "org.gnome.ScreenSaver",
            "org.gnome.ScreenSaver",
            "ActiveChanged",
            "/org/gnome/ScreenSaver",
            nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE,
            on_screensaver_active_changed_thunk,
            this,
            nullptr
        );

        // 查询当前 Wi-Fi 并评估可信环境
        query_current_wifi();
        evaluate_trusted_environment();

        // 初始化检查锁屏状态
        bool is_locked = check_screen_locked();
        m_last_seen_time = std::chrono::steady_clock::now();

        if (is_locked) {
            transition_to(DaemonState::LOCKED_AWAY, "Initial state: Screen is currently locked");
        } else {
            transition_to(DaemonState::PROTECTED, "Initial state: Screen is unlocked");
            start_discovery();
        }

        // 异步查询设备别名
        query_device_name();

        // 启动主轮询定时器（每 1 秒一次心跳检查）
        m_timer_id = g_timeout_add_seconds(1, on_timer_tick_thunk, this);

        std::cout << "[INFO] Wayland Bluetooth Lock Daemon initialized successfully." << std::endl;
        std::cout << "[INFO] Target device: " << m_config.target_mac 
                  << ", Away Timeout: " << m_config.away_timeout_sec << "s"
                  << ", Priority Lock: " << (m_config.bluetooth_priority_lock ? "YES" : "NO") 
                  << ", Trusted Unlock: " << (m_config.enable_trusted_unlock ? "ENABLED" : "DISABLED") << std::endl;
        return true;
    }

    void run() {
        g_main_loop_run(m_loop);
    }

    void quit() {
        if (m_loop && g_main_loop_is_running(m_loop)) {
            g_main_loop_quit(m_loop);
        }
    }

    // D-Bus 控制方法
    bool toggle_enabled() {
        set_enabled(!m_enabled);
        return m_enabled;
    }

    void set_enabled(bool enabled) {
        if (m_enabled == enabled) return;
        m_enabled = enabled;
        std::cout << "[CONTROL] Daemon enabled state changed to: " << (m_enabled ? "ON" : "OFF") << std::endl;

        if (!m_enabled) {
            transition_to(DaemonState::PAUSED, "User paused dynamic lock");
            stop_discovery();
        } else {
            bool is_locked = check_screen_locked();
            if (is_locked) {
                transition_to(DaemonState::LOCKED_AWAY, "User resumed while locked");
            } else {
                m_last_seen_time = std::chrono::steady_clock::now();
                transition_to(DaemonState::PROTECTED, "User resumed while unlocked");
                start_discovery();
            }
        }
        notify_property_changed("Enabled", g_variant_new_boolean(m_enabled));
        notify_property_changed("State", g_variant_new_string(state_to_string(m_state)));
        update_can_unlock();
    }

    bool toggle_trusted_unlock() {
        set_trusted_unlock_enabled(!m_config.enable_trusted_unlock);
        return m_config.enable_trusted_unlock;
    }

    void set_trusted_unlock_enabled(bool enable) {
        if (m_config.enable_trusted_unlock == enable) return;
        m_config.enable_trusted_unlock = enable;
        std::cout << "[CONTROL] Trusted unlock feature changed to: " << (m_config.enable_trusted_unlock ? "ON" : "OFF") << std::endl;
        save_trusted_unlock_to_config(enable);
        notify_property_changed("EnableTrustedUnlock", g_variant_new_boolean(m_config.enable_trusted_unlock));
        evaluate_trusted_environment();

        if (m_state == DaemonState::LOCKED_AWAY) {
            if (m_config.enable_trusted_unlock && m_in_trusted_wifi) {
                start_discovery();
            } else {
                stop_discovery();
            }
        }
    }

    void open_settings() {
        std::cout << "[ACTION] Launching GUI configurator from D-Bus request..." << std::endl;
        g_spawn_command_line_async("wayland-bluetooth-lock-config", nullptr);
    }

    void reload_config() {
        std::cout << "[CONFIG] Reloading config from D-Bus request..." << std::endl;
        load_config();
        query_device_name();
        query_current_wifi();
        evaluate_trusted_environment();
        notify_property_changed("TargetMac", g_variant_new_string(m_config.target_mac.c_str()));
        notify_property_changed("DeviceName", g_variant_new_string(m_device_name.c_str()));
        notify_property_changed("EnableTrustedUnlock", g_variant_new_boolean(m_config.enable_trusted_unlock));
    }

    // D-Bus 属性读取
    const char* get_state_str() const { return state_to_string(m_state); }
    const char* get_target_mac() const { return m_config.target_mac.c_str(); }
    const char* get_device_name() const { return m_device_name.c_str(); }
    int16_t get_rssi() const { return m_rssi; }
    bool is_enabled() const { return m_enabled; }
    bool is_trusted_unlock_enabled() const { return m_config.enable_trusted_unlock; }
    bool is_in_trusted_wifi() const { return m_in_trusted_wifi; }
    bool can_unlock() const { return m_can_unlock; }
    const char* get_active_trusted_env() const { return m_active_trusted_env.c_str(); }
    const char* get_current_ssid() const { return m_current_ssid.c_str(); }
    const char* get_current_bssid() const { return m_current_bssid.c_str(); }
    uint8_t get_current_strength() const { return m_current_strength; }
    const char* get_current_gateway_ip() const { return m_current_gateway_ip.c_str(); }
    const char* get_current_gateway_mac() const { return m_current_gateway_mac.c_str(); }

    void query_current_wifi() {
        if (!m_system_bus) return;

        std::string new_ssid;
        std::string new_bssid;
        uint8_t new_strength = 0;
        std::string new_gw_ip;

        GError* error = nullptr;
        GVariant* res = g_dbus_connection_call_sync(
            m_system_bus,
            "org.freedesktop.NetworkManager",
            "/org/freedesktop/NetworkManager",
            "org.freedesktop.DBus.Properties",
            "Get",
            g_variant_new("(ss)", "org.freedesktop.NetworkManager", "ActiveConnections"),
            G_VARIANT_TYPE("(v)"),
            G_DBUS_CALL_FLAGS_NONE,
            1000,
            nullptr,
            &error
        );

        if (res) {
            GVariant* val = nullptr;
            g_variant_get(res, "(v)", &val);
            GVariantIter* iter = nullptr;
            g_variant_get(val, "ao", &iter);
            const gchar* conn_path = nullptr;

            while (g_variant_iter_loop(iter, "o", &conn_path)) {
                GError* c_err = nullptr;
                GVariant* props = g_dbus_connection_call_sync(
                    m_system_bus,
                    "org.freedesktop.NetworkManager",
                    conn_path,
                    "org.freedesktop.DBus.Properties",
                    "GetAll",
                    g_variant_new("(s)", "org.freedesktop.NetworkManager.Connection.Active"),
                    G_VARIANT_TYPE("(a{sv})"),
                    G_DBUS_CALL_FLAGS_NONE,
                    1000,
                    nullptr,
                    &c_err
                );
                if (!props) {
                    if (c_err) g_error_free(c_err);
                    continue;
                }

                GVariant* prop_dict = nullptr;
                g_variant_get(props, "(@a{sv})", &prop_dict);

                const gchar* type_str = nullptr;
                if (g_variant_lookup(prop_dict, "Type", "&s", &type_str)) {
                    if (std::string(type_str) == "802-11-wireless") {
                        const gchar* ap_path = nullptr;
                        if (g_variant_lookup(prop_dict, "SpecificObject", "&o", &ap_path) && ap_path && std::string(ap_path) != "/") {
                            GError* ap_err = nullptr;
                            GVariant* ap_res = g_dbus_connection_call_sync(
                                m_system_bus,
                                "org.freedesktop.NetworkManager",
                                ap_path,
                                "org.freedesktop.DBus.Properties",
                                "GetAll",
                                g_variant_new("(s)", "org.freedesktop.NetworkManager.AccessPoint"),
                                G_VARIANT_TYPE("(a{sv})"),
                                G_DBUS_CALL_FLAGS_NONE,
                                1000,
                                nullptr,
                                &ap_err
                            );
                            if (ap_res) {
                                GVariant* ap_dict = nullptr;
                                g_variant_get(ap_res, "(@a{sv})", &ap_dict);

                                const gchar* hw = nullptr;
                                if (g_variant_lookup(ap_dict, "HwAddress", "&s", &hw) && hw) {
                                    new_bssid = hw;
                                }

                                guchar strength = 0;
                                if (g_variant_lookup(ap_dict, "Strength", "y", &strength)) {
                                    new_strength = strength;
                                }

                                GVariant* ssid_var = g_variant_lookup_value(ap_dict, "Ssid", G_VARIANT_TYPE("ay"));
                                if (ssid_var) {
                                    gsize len = 0;
                                    const guchar* bytes = (const guchar*)g_variant_get_fixed_array(ssid_var, &len, sizeof(guchar));
                                    if (bytes && len > 0) {
                                        new_ssid = std::string(reinterpret_cast<const char*>(bytes), len);
                                    }
                                    g_variant_unref(ssid_var);
                                }
                                g_variant_unref(ap_dict);
                                g_variant_unref(ap_res);
                            }
                        }

                        const gchar* ip4_path = nullptr;
                        if (g_variant_lookup(prop_dict, "Ip4Config", "&o", &ip4_path) && ip4_path && std::string(ip4_path) != "/") {
                            GError* ip_err = nullptr;
                            GVariant* ip_res = g_dbus_connection_call_sync(
                                m_system_bus,
                                "org.freedesktop.NetworkManager",
                                ip4_path,
                                "org.freedesktop.DBus.Properties",
                                "GetAll",
                                g_variant_new("(s)", "org.freedesktop.NetworkManager.IP4Config"),
                                G_VARIANT_TYPE("(a{sv})"),
                                G_DBUS_CALL_FLAGS_NONE,
                                1000,
                                nullptr,
                                &ip_err
                            );
                            if (ip_res) {
                                GVariant* ip_dict = nullptr;
                                g_variant_get(ip_res, "(@a{sv})", &ip_dict);
                                const gchar* gw = nullptr;
                                if (g_variant_lookup(ip_dict, "Gateway", "&s", &gw) && gw) {
                                    new_gw_ip = gw;
                                }
                                g_variant_unref(ip_dict);
                                g_variant_unref(ip_res);
                            }
                        }
                    }
                }
                g_variant_unref(prop_dict);
                g_variant_unref(props);
                if (!new_ssid.empty()) break;
            }

            g_variant_iter_free(iter);
            g_variant_unref(val);
            g_variant_unref(res);
        } else if (error) {
            g_clear_error(&error);
        }

        std::string new_gw_mac = get_gateway_mac_from_arp(new_gw_ip);

        bool ssid_changed = (m_current_ssid != new_ssid);
        bool bssid_changed = (m_current_bssid != new_bssid);

        m_current_ssid = new_ssid;
        m_current_bssid = new_bssid;
        m_current_strength = new_strength;
        m_current_gateway_ip = new_gw_ip;
        m_current_gateway_mac = new_gw_mac;

        if (ssid_changed) {
            notify_property_changed("CurrentSsid", g_variant_new_string(m_current_ssid.c_str()));
        }
        if (bssid_changed) {
            notify_property_changed("CurrentBssid", g_variant_new_string(m_current_bssid.c_str()));
        }
    }

private:
    std::string m_config_path;
    Config m_config;
    GMainLoop* m_loop = nullptr;
    GDBusConnection* m_system_bus = nullptr;
    GDBusConnection* m_session_bus = nullptr;
    GFileMonitor* m_file_monitor = nullptr;

    GDBusNodeInfo* m_node_info = nullptr;
    guint m_dbus_reg_id = 0;
    guint m_name_owner_id = 0;

    guint m_bluez_sub_id = 0;
    guint m_nm_sub_id = 0;
    guint m_sleep_sub_id = 0;
    guint m_screensaver_sub_id = 0;
    guint m_timer_id = 0;

    DaemonState m_state = DaemonState::INITIALIZING;
    bool m_enabled = true;
    int16_t m_rssi = 0;
    std::string m_device_name = "蓝牙设备";

    // 2.0 网络可信环境状态
    bool m_wifi_dirty = false;
    std::string m_current_ssid;
    std::string m_current_bssid;
    uint8_t m_current_strength = 0;
    std::string m_current_gateway_ip;
    std::string m_current_gateway_mac;

    bool m_in_trusted_wifi = false;
    bool m_can_unlock = false;
    std::string m_active_trusted_env;

    std::chrono::steady_clock::time_point m_last_seen_time;
    std::chrono::steady_clock::time_point m_unlock_time;
    std::chrono::steady_clock::time_point m_last_wake_time;
    std::chrono::steady_clock::time_point m_last_wifi_check_time;
    std::chrono::steady_clock::time_point m_last_near_time;

    bool m_is_discovering = false;
    std::string m_target_path_suffix;

    static std::string normalize_mac(const std::string& input) {
        std::string res;
        for (char c : input) {
            if (c != ':' && c != '-' && c != ' ') {
                res.push_back(toupper(c));
            }
        }
        return res;
    }

    static bool match_bssid(const std::string& current_bssid, const std::string& target_bssid, int mask_bits) {
        if (target_bssid.empty() || current_bssid.empty()) return false;

        // 通配符匹配 (如 F8:73:1A:*:*:*)
        if (target_bssid.find('*') != std::string::npos) {
            std::string cur = normalize_mac(current_bssid);
            std::string tgt;
            for (char c : target_bssid) {
                if (c != ':' && c != '-' && c != ' ') {
                    tgt.push_back(toupper(c));
                }
            }
            if (cur.length() != 12) return false;
            for (size_t i = 0; i < tgt.length() && i < 12; ++i) {
                if (tgt[i] != '*' && tgt[i] != cur[i]) return false;
            }
            return true;
        }

        std::string cur_hex = normalize_mac(current_bssid);
        std::string tgt_hex = normalize_mac(target_bssid);

        if (cur_hex.length() != 12 || tgt_hex.length() != 12) {
            return false;
        }

        if (mask_bits <= 0 || mask_bits >= 48) {
            return cur_hex == tgt_hex;
        }

        // 若输入 1..6，按字节数换算 (如 3 字节 = 24 位)
        if (mask_bits <= 6) {
            mask_bits *= 8;
        }

        int hex_chars = mask_bits / 4;
        if (hex_chars > 12) hex_chars = 12;

        return cur_hex.substr(0, hex_chars) == tgt_hex.substr(0, hex_chars);
    }

    static std::string get_gateway_mac_from_arp(const std::string& gw_ip) {
        if (gw_ip.empty()) return "";
        std::ifstream arp_file("/proc/net/arp");
        if (!arp_file.is_open()) return "";

        std::string line;
        // 跳过标题行
        std::getline(arp_file, line);
        while (std::getline(arp_file, line)) {
            std::istringstream iss(line);
            std::string ip, hw_type, flags, mac, mask, dev;
            if (iss >> ip >> hw_type >> flags >> mac >> mask >> dev) {
                if (ip == gw_ip && mac != "00:00:00:00:00:00") {
                    return mac;
                }
            }
        }
        return "";
    }

    void evaluate_trusted_environment() {
        bool prev_in_trusted = m_in_trusted_wifi;
        std::string prev_env = m_active_trusted_env;

        m_in_trusted_wifi = false;
        m_active_trusted_env = "";

        if (m_config.enable_trusted_unlock && !m_current_ssid.empty() && !m_current_bssid.empty()) {
            for (const auto& env : m_config.trusted_envs) {
                if (!env.enabled) continue;
                if (env.ssid != m_current_ssid) continue;
                if (!match_bssid(m_current_bssid, env.bssid, env.bssid_mask)) continue;

                if (!env.gateway_mac.empty()) {
                    if (m_current_gateway_mac.empty() ||
                        normalize_mac(m_current_gateway_mac) != normalize_mac(env.gateway_mac)) {
                        std::cout << "[SECURITY] Gateway MAC mismatch for env '" << env.name 
                                  << "': current=" << m_current_gateway_mac 
                                  << ", expected=" << env.gateway_mac << std::endl;
                        continue;
                    }
                }

                m_in_trusted_wifi = true;
                m_active_trusted_env = env.name;
                break;
            }
        }

        if (prev_in_trusted != m_in_trusted_wifi) {
            std::cout << "[WIFI] InTrustedWifi changed: " << (m_in_trusted_wifi ? "YES (" + m_active_trusted_env + ")" : "NO") << std::endl;
            notify_property_changed("InTrustedWifi", g_variant_new_boolean(m_in_trusted_wifi));
        }
        if (prev_env != m_active_trusted_env) {
            notify_property_changed("ActiveTrustedEnv", g_variant_new_string(m_active_trusted_env.c_str()));
        }

        update_can_unlock();
    }

    void update_can_unlock() {
        bool can_unlock = false;
        auto now = std::chrono::steady_clock::now();

        if (m_enabled && m_config.enable_trusted_unlock && m_in_trusted_wifi) {
            // 1. 唤醒冷态重验等待期 (防合盖休眠唤醒脏状态盗刷)
            auto elapsed_wake = std::chrono::duration_cast<std::chrono::seconds>(now - m_last_wake_time).count();
            if (elapsed_wake >= m_config.wake_recheck_seconds) {
                // 2. 蓝牙在场与近场 RSSI 阈值判定 (在离席超时窗口内平滑保持)
                auto elapsed_seen = std::chrono::duration_cast<std::chrono::seconds>(now - m_last_seen_time).count();
                if (elapsed_seen <= m_config.away_timeout_sec) {
                    if (m_rssi != 0 && m_rssi >= m_config.unlock_rssi_threshold) {
                        can_unlock = true;
                    }
                }
            }
        }

        if (m_can_unlock != can_unlock) {
            m_can_unlock = can_unlock;
            std::cout << "[SECURITY] CanUnlock state changed: " << (m_can_unlock ? "TRUE (Ready to unlock)" : "FALSE") << std::endl;
            notify_property_changed("CanUnlock", g_variant_new_boolean(m_can_unlock));
        }
    }

    void register_dbus_server() {
        GError* error = nullptr;
        m_node_info = g_dbus_node_info_new_for_xml(g_dynamic_lock_introspection_xml, &error);
        if (!m_node_info) {
            std::cerr << "[ERROR] Failed to parse D-Bus XML: " << (error ? error->message : "unknown") << std::endl;
            if (error) g_error_free(error);
            return;
        }

        static const GDBusInterfaceVTable vtable = {
            on_dbus_method_call_thunk,
            on_dbus_get_property_thunk,
            on_dbus_set_property_thunk,
            { 0 }
        };

        m_dbus_reg_id = g_dbus_connection_register_object(
            m_session_bus,
            "/org/zorin/DynamicLock",
            m_node_info->interfaces[0],
            &vtable,
            this,
            nullptr,
            &error
        );

        if (m_dbus_reg_id == 0) {
            std::cerr << "[ERROR] Failed to register D-Bus object: " << (error ? error->message : "unknown") << std::endl;
            if (error) g_error_free(error);
            return;
        }

        m_name_owner_id = g_bus_own_name_on_connection(
            m_session_bus,
            "org.zorin.DynamicLock",
            G_BUS_NAME_OWNER_FLAGS_NONE,
            nullptr,
            nullptr,
            nullptr,
            nullptr
        );

        std::cout << "[DBUS] Exported org.zorin.DynamicLock on Session Bus." << std::endl;
    }

    void notify_property_changed(const char* prop_name, GVariant* value) {
        if (!m_session_bus) return;

        GVariantBuilder changed;
        g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&changed, "{sv}", prop_name, value);

        GVariantBuilder invalidated;
        g_variant_builder_init(&invalidated, G_VARIANT_TYPE("as"));

        g_dbus_connection_emit_signal(
            m_session_bus,
            nullptr,
            "/org/zorin/DynamicLock",
            "org.freedesktop.DBus.Properties",
            "PropertiesChanged",
            g_variant_new("(sa{sv}as)", "org.zorin.DynamicLock", &changed, &invalidated),
            nullptr
        );
    }

    void query_device_name() {
        if (!m_system_bus) return;
        std::string dev_path = "/org/bluez/hci0/" + m_target_path_suffix;
        GError* error = nullptr;
        GVariant* res = g_dbus_connection_call_sync(
            m_system_bus,
            "org.bluez",
            dev_path.c_str(),
            "org.freedesktop.DBus.Properties",
            "Get",
            g_variant_new("(ss)", "org.bluez.Device1", "Alias"),
            G_VARIANT_TYPE("(v)"),
            G_DBUS_CALL_FLAGS_NONE,
            500,
            nullptr,
            &error
        );

        if (res) {
            GVariant* val = nullptr;
            g_variant_get(res, "(v)", &val);
            const gchar* name = g_variant_get_string(val, nullptr);
            if (name && strlen(name) > 0) {
                m_device_name = name;
                std::cout << "[BLUETOOTH] Target device name: " << m_device_name << std::endl;
            }
            g_variant_unref(val);
            g_variant_unref(res);
        } else {
            if (error) g_clear_error(&error);
            m_device_name = m_config.target_mac;
        }

        // 尝试从 BlueZ 缓存读取当前初始 RSSI
        GVariant* rssi_res = g_dbus_connection_call_sync(
            m_system_bus,
            "org.bluez",
            dev_path.c_str(),
            "org.freedesktop.DBus.Properties",
            "Get",
            g_variant_new("(ss)", "org.bluez.Device1", "RSSI"),
            G_VARIANT_TYPE("(v)"),
            G_DBUS_CALL_FLAGS_NONE,
            500,
            nullptr,
            nullptr
        );
        if (rssi_res) {
            GVariant* val = nullptr;
            g_variant_get(rssi_res, "(v)", &val);
            if (val) {
                m_rssi = g_variant_get_int16(val);
                g_variant_unref(val);
                notify_property_changed("Rssi", g_variant_new_int16(m_rssi));
                update_can_unlock();
            }
            g_variant_unref(rssi_res);
        }
    }

    void load_config() {
        GKeyFile* keyfile = g_key_file_new();
        GError* error = nullptr;

        std::string actual_path = m_config_path;
        if (!g_file_test(actual_path.c_str(), G_FILE_TEST_EXISTS)) {
            std::string example_path = actual_path + ".example";
            if (g_file_test(example_path.c_str(), G_FILE_TEST_EXISTS)) {
                actual_path = example_path;
            }
        }

        if (g_key_file_load_from_file(keyfile, actual_path.c_str(), G_KEY_FILE_NONE, &error)) {
            char* mac = g_key_file_get_string(keyfile, "bluetooth", "target_mac", nullptr);
            if (mac) {
                m_config.target_mac = mac;
                g_free(mac);
            }

            int timeout = g_key_file_get_integer(keyfile, "bluetooth", "away_timeout_seconds", nullptr);
            if (timeout >= 10 && timeout <= 300) m_config.away_timeout_sec = timeout;

            int warning = g_key_file_get_integer(keyfile, "bluetooth", "pre_lock_warning_seconds", nullptr);
            if (warning >= 0 && warning <= 15) m_config.pre_lock_warning_sec = warning;

            int rssi_thresh = g_key_file_get_integer(keyfile, "bluetooth", "unlock_rssi_threshold", &error);
            if (!error && rssi_thresh < 0 && rssi_thresh >= -100) {
                m_config.unlock_rssi_threshold = rssi_thresh;
            } else if (error) {
                g_clear_error(&error);
            }

            gboolean prio = g_key_file_get_boolean(keyfile, "policy", "bluetooth_priority_lock", &error);
            if (!error) m_config.bluetooth_priority_lock = prio;
            g_clear_error(&error);

            gboolean inhib = g_key_file_get_boolean(keyfile, "policy", "respect_inhibit", &error);
            if (!error) m_config.respect_inhibit = inhib;
            g_clear_error(&error);

            gboolean trust_unlock = g_key_file_get_boolean(keyfile, "policy", "enable_trusted_unlock", &error);
            if (!error) {
                m_config.enable_trusted_unlock = trust_unlock;
            } else {
                m_config.enable_trusted_unlock = false;
                g_clear_error(&error);
            }

            int grace = g_key_file_get_integer(keyfile, "advanced", "unlock_grace_period_seconds", nullptr);
            if (grace >= 2 && grace <= 30) m_config.unlock_grace_period_sec = grace;

            int wake_recheck = g_key_file_get_integer(keyfile, "advanced", "wake_recheck_seconds", &error);
            if (!error && wake_recheck >= 1 && wake_recheck <= 30) {
                m_config.wake_recheck_seconds = wake_recheck;
            } else if (error) {
                g_clear_error(&error);
            }

            // 加载多可信环境配置
            m_config.trusted_envs.clear();
            gsize num_groups = 0;
            gchar** groups = g_key_file_get_groups(keyfile, &num_groups);
            if (groups) {
                for (gsize i = 0; i < num_groups; ++i) {
                    std::string gname = groups[i];
                    if (gname.rfind("trusted_env_", 0) == 0) {
                        TrustedEnvironment env;
                        env.id = gname.substr(12);

                        char* name = g_key_file_get_string(keyfile, gname.c_str(), "name", nullptr);
                        env.name = name ? name : env.id;
                        if (name) g_free(name);

                        gboolean env_enabled = g_key_file_get_boolean(keyfile, gname.c_str(), "enabled", &error);
                        if (!error) env.enabled = env_enabled;
                        else { env.enabled = true; g_clear_error(&error); }

                        char* ssid = g_key_file_get_string(keyfile, gname.c_str(), "ssid", nullptr);
                        if (ssid) {
                            env.ssid = ssid;
                            g_free(ssid);
                        }

                        char* bssid = g_key_file_get_string(keyfile, gname.c_str(), "bssid", nullptr);
                        if (bssid) {
                            env.bssid = bssid;
                            g_free(bssid);
                        }

                        int mask = g_key_file_get_integer(keyfile, gname.c_str(), "bssid_mask", &error);
                        if (!error) env.bssid_mask = mask;
                        else { env.bssid_mask = 0; g_clear_error(&error); }

                        char* gw_mac = g_key_file_get_string(keyfile, gname.c_str(), "gateway_mac", nullptr);
                        if (gw_mac) {
                            env.gateway_mac = gw_mac;
                            g_free(gw_mac);
                        }

                        if (!env.ssid.empty() && !env.bssid.empty()) {
                            m_config.trusted_envs.push_back(env);
                            std::cout << "[CONFIG] Loaded trusted env: " << env.name 
                                      << " (" << env.ssid << " / " << env.bssid 
                                      << ", mask=" << env.bssid_mask 
                                      << ", enabled=" << (env.enabled ? "YES" : "NO") << ")" << std::endl;
                        }
                    }
                }
                g_strfreev(groups);
            }

            std::cout << "[CONFIG] Loaded from " << m_config_path << std::endl;
        } else {
            std::cout << "[CONFIG] Using default configuration (Could not read " << m_config_path 
                      << ": " << (error ? error->message : "unknown") << ")" << std::endl;
            if (error) g_error_free(error);
        }
        g_key_file_free(keyfile);

        // 格式化目标 MAC 后缀
        if (m_config.target_mac.empty() || m_config.target_mac == "00:00:00:00:00:00") {
            std::cout << "[CONFIG] Notice: No target_mac configured yet." << std::endl;
            m_target_path_suffix = "dev_NONE";
        } else {
            std::string formatted_mac = m_config.target_mac;
            std::replace(formatted_mac.begin(), formatted_mac.end(), ':', '_');
            for (auto& c : formatted_mac) c = toupper(c);
            m_target_path_suffix = "dev_" + formatted_mac;
        }
    }

    void save_trusted_unlock_to_config(bool enable) {
        GKeyFile* keyfile = g_key_file_new();
        GError* error = nullptr;
        if (g_key_file_load_from_file(keyfile, m_config_path.c_str(), G_KEY_FILE_KEEP_COMMENTS, &error)) {
            g_key_file_set_boolean(keyfile, "policy", "enable_trusted_unlock", enable);
            g_key_file_save_to_file(keyfile, m_config_path.c_str(), nullptr);
        } else if (error) {
            g_clear_error(&error);
        }
        g_key_file_free(keyfile);
    }

    void setup_file_monitor() {
        GFile* file = g_file_new_for_path(m_config_path.c_str());
        GError* error = nullptr;
        m_file_monitor = g_file_monitor_file(file, G_FILE_MONITOR_NONE, nullptr, &error);
        g_object_unref(file);

        if (m_file_monitor) {
            g_signal_connect(m_file_monitor, "changed", G_CALLBACK(on_file_changed_thunk), this);
        } else if (error) {
            std::cerr << "[WARN] File monitor failed: " << error->message << std::endl;
            g_error_free(error);
        }
    }

    static void on_file_changed_thunk(GFileMonitor*, GFile*, GFile*, GFileMonitorEvent event_type, gpointer user_data) {
        if (event_type == G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT || event_type == G_FILE_MONITOR_EVENT_CREATED) {
            auto* self = static_cast<BluetoothLockDaemon*>(user_data);
            std::cout << "[CONFIG] File change detected, reloading..." << std::endl;
            self->reload_config();
        }
    }

    bool check_screen_locked() {
        if (!m_session_bus) return false;
        GError* error = nullptr;
        GVariant* res = g_dbus_connection_call_sync(
            m_session_bus,
            "org.gnome.ScreenSaver",
            "/org/gnome/ScreenSaver",
            "org.gnome.ScreenSaver",
            "GetActive",
            nullptr,
            G_VARIANT_TYPE("(b)"),
            G_DBUS_CALL_FLAGS_NONE,
            1000,
            nullptr,
            &error
        );

        if (!res) {
            if (error) g_error_free(error);
            return false;
        }

        gboolean is_active = FALSE;
        g_variant_get(res, "(b)", &is_active);
        g_variant_unref(res);
        return is_active;
    }

    bool is_session_inhibited() {
        if (!m_config.respect_inhibit || !m_session_bus) return false;
        GError* error = nullptr;
        GVariant* res = g_dbus_connection_call_sync(
            m_session_bus,
            "org.gnome.SessionManager",
            "/org/gnome/SessionManager",
            "org.gnome.SessionManager",
            "IsInhibited",
            g_variant_new("(u)", 8),
            G_VARIANT_TYPE("(b)"),
            G_DBUS_CALL_FLAGS_NONE,
            500,
            nullptr,
            &error
        );

        if (!res) {
            if (error) g_error_free(error);
            return false;
        }

        gboolean inhibited = FALSE;
        g_variant_get(res, "(b)", &inhibited);
        g_variant_unref(res);
        return inhibited;
    }

    void start_discovery() {
        if (!m_enabled || m_is_discovering || !m_system_bus) return;

        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&b, "{sv}", "Transport", g_variant_new_string("le"));
        g_variant_builder_add(&b, "{sv}", "DuplicateData", g_variant_new_boolean(TRUE));

        GError* error = nullptr;
        g_dbus_connection_call_sync(
            m_system_bus,
            "org.bluez",
            "/org/bluez/hci0",
            "org.bluez.Adapter1",
            "SetDiscoveryFilter",
            g_variant_new("(a{sv})", &b),
            nullptr,
            G_DBUS_CALL_FLAGS_NONE,
            1000,
            nullptr,
            &error
        );
        if (error) {
            std::cerr << "[WARN] SetDiscoveryFilter: " << error->message << std::endl;
            g_clear_error(&error);
        }

        g_dbus_connection_call_sync(
            m_system_bus,
            "org.bluez",
            "/org/bluez/hci0",
            "org.bluez.Adapter1",
            "StartDiscovery",
            nullptr,
            nullptr,
            G_DBUS_CALL_FLAGS_NONE,
            1000,
            nullptr,
            &error
        );
        if (error) {
            std::cerr << "[WARN] StartDiscovery: " << error->message << std::endl;
            g_clear_error(&error);
        } else {
            m_is_discovering = true;
            std::cout << "[BLUETOOTH] Passive LE scanning started." << std::endl;
        }
    }

    void stop_discovery() {
        if (!m_is_discovering || !m_system_bus) return;
        GError* error = nullptr;
        g_dbus_connection_call_sync(
            m_system_bus,
            "org.bluez",
            "/org/bluez/hci0",
            "org.bluez.Adapter1",
            "StopDiscovery",
            nullptr,
            nullptr,
            G_DBUS_CALL_FLAGS_NONE,
            1000,
            nullptr,
            &error
        );
        if (error) {
            g_clear_error(&error);
        }
        m_is_discovering = false;
        std::cout << "[BLUETOOTH] Passive LE scanning stopped (Zero power mode)." << std::endl;
    }

    void lock_screen() {
        std::cout << "[ACTION] Locking screen now via loginctl lock-session..." << std::endl;
        g_spawn_command_line_async("loginctl lock-session", nullptr);
    }

    void send_notification(const std::string& summary, const std::string& body, int expire_ms = 4000) {
        if (!m_session_bus) return;
        GVariantBuilder actions_b;
        g_variant_builder_init(&actions_b, G_VARIANT_TYPE("as"));
        GVariantBuilder hints_b;
        g_variant_builder_init(&hints_b, G_VARIANT_TYPE("a{sv}"));

        g_dbus_connection_call(
            m_session_bus,
            "org.freedesktop.Notifications",
            "/org/freedesktop/Notifications",
            "org.freedesktop.Notifications",
            "Notify",
            g_variant_new("(susssasa{sv}i)",
                "Bluetooth Lock",
                0,
                "security-high-symbolic",
                summary.c_str(),
                body.c_str(),
                &actions_b,
                &hints_b,
                expire_ms
            ),
            nullptr,
            G_DBUS_CALL_FLAGS_NONE,
            1000,
            nullptr,
            nullptr,
            nullptr
        );
    }

    void transition_to(DaemonState next_state, const std::string& reason) {
        if (m_state == next_state) return;
        std::cout << "[STATE] " << state_to_string(m_state) << " -> " << state_to_string(next_state) 
                  << " (" << reason << ")" << std::endl;
        m_state = next_state;

        notify_property_changed("State", g_variant_new_string(state_to_string(m_state)));

        if (m_state == DaemonState::PAUSED) {
            stop_discovery();
        } else if (m_state == DaemonState::LOCKED_AWAY) {
            // 在可信 Wi-Fi 环境下且开启免密解锁时保持被动扫描以捕捉归位信号，否则停止扫描省电
            if (m_config.enable_trusted_unlock && m_in_trusted_wifi) {
                start_discovery();
            } else {
                stop_discovery();
            }
        } else if (m_state == DaemonState::PROTECTED || m_state == DaemonState::MANUAL_OVERRIDE) {
            start_discovery();
        }
        update_can_unlock();
    }

    void on_device_signal(const char* object_path, GVariant* changed_props) {
        if (!object_path) return;
        std::string path_str(object_path);

        if (path_str.find(m_target_path_suffix) != std::string::npos) {
            m_last_seen_time = std::chrono::steady_clock::now();

            int16_t rssi = 0;
            if (g_variant_lookup(changed_props, "RSSI", "n", &rssi)) {
                // EMA 平滑滤波防信道抖动 (0.6 * 旧值 + 0.4 * 新值)
                if (m_rssi == 0) {
                    m_rssi = rssi;
                } else {
                    m_rssi = static_cast<int16_t>(m_rssi * 0.6f + rssi * 0.4f);
                }
                notify_property_changed("Rssi", g_variant_new_int16(m_rssi));

                // 若当前平滑 RSSI 或瞬时 RSSI 达到近场阈值，刷新近场时间戳
                if (m_rssi >= m_config.unlock_rssi_threshold || rssi >= m_config.unlock_rssi_threshold) {
                    m_last_near_time = std::chrono::steady_clock::now();
                }
            }

            if (m_state == DaemonState::PRE_LOCK_WARNING) {
                std::cout << "[SIGNAL] Device beacon returned during warning period! Restoring protection." << std::endl;
                send_notification("蓝牙设备已归位", "检测到手机信号，已撤销锁屏。", 2500);
                transition_to(DaemonState::PROTECTED, "Beacon received in warning");
            } else if (m_state == DaemonState::MANUAL_OVERRIDE) {
                std::cout << "[SIGNAL] Device beacon reconnected! Manual override ended, restoring protection." << std::endl;
                send_notification("人走锁定已恢复", "检测到您的手机已归位，已重新启动自动离开锁定保护。", 3000);
                transition_to(DaemonState::PROTECTED, "Device returned from manual override");
            }

            update_can_unlock();
        }
    }

    void on_screensaver_active_changed(bool is_active) {
        std::cout << "[SESSION] ScreenSaver ActiveChanged: " << (is_active ? "LOCKED" : "UNLOCKED") << std::endl;

        if (is_active) {
            transition_to(DaemonState::LOCKED_AWAY, "Screen locked by user or system");
        } else {
            if (!m_enabled) {
                transition_to(DaemonState::PAUSED, "Unlocked but paused");
                return;
            }

            m_unlock_time = std::chrono::steady_clock::now();
            start_discovery();

            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - m_last_seen_time).count();

            if (elapsed < m_config.away_timeout_sec) {
                transition_to(DaemonState::PROTECTED, "Unlocked and phone was recently seen");
            } else {
                std::cout << "[SESSION] Screen unlocked while phone is absent. Starting " 
                          << m_config.unlock_grace_period_sec << "s grace check..." << std::endl;
            }
        }
        update_can_unlock();
    }

    void on_prepare_for_sleep(bool start) {
        if (start) {
            // 系统即将休眠挂起：立即重置 CanUnlock，防脏状态
            std::cout << "[POWER] System preparing for sleep; resetting unlock states." << std::endl;
            m_can_unlock = false;
            m_rssi = 0;
            m_last_near_time = std::chrono::steady_clock::time_point::min();
            notify_property_changed("CanUnlock", g_variant_new_boolean(false));
            stop_discovery();
        } else {
            // 系统唤醒：记录唤醒时间戳，启动防盗刷冷却期
            std::cout << "[POWER] System resumed from sleep; initiating " 
                      << m_config.wake_recheck_seconds << "s handshake verification window." << std::endl;
            m_last_wake_time = std::chrono::steady_clock::now();
            m_last_near_time = std::chrono::steady_clock::time_point::min();
            m_can_unlock = false;
            m_rssi = 0;
            notify_property_changed("CanUnlock", g_variant_new_boolean(false));
            query_current_wifi();
            evaluate_trusted_environment();
            if (check_screen_locked()) {
                if (m_config.enable_trusted_unlock && m_in_trusted_wifi) {
                    start_discovery();
                }
            }
        }
    }

    gboolean on_timer_tick() {
        auto now = std::chrono::steady_clock::now();

        // 周期性（每 4 秒）或事件标志更新当前 Wi-Fi 信息与可信环境
        auto elapsed_wifi = std::chrono::duration_cast<std::chrono::seconds>(now - m_last_wifi_check_time).count();
        if (m_wifi_dirty || elapsed_wifi >= 4) {
            m_wifi_dirty = false;
            m_last_wifi_check_time = now;
            query_current_wifi();
            evaluate_trusted_environment();
        } else {
            update_can_unlock();
        }

        if (!m_enabled || m_state == DaemonState::LOCKED_AWAY || m_state == DaemonState::PAUSED) {
            return G_SOURCE_CONTINUE;
        }

        auto elapsed_seen = std::chrono::duration_cast<std::chrono::seconds>(now - m_last_seen_time).count();

        // 检查解锁后的冷却判定
        if (m_unlock_time.time_since_epoch().count() > 0) {
            auto elapsed_unlock = std::chrono::duration_cast<std::chrono::seconds>(now - m_unlock_time).count();
            if (elapsed_unlock >= m_config.unlock_grace_period_sec) {
                m_unlock_time = std::chrono::steady_clock::time_point{};
                if (elapsed_seen >= m_config.away_timeout_sec) {
                    transition_to(DaemonState::MANUAL_OVERRIDE, 
                        "User manually unlocked without phone in range; entering override exemption");
                    return G_SOURCE_CONTINUE;
                }
            }
        }

        if (m_state == DaemonState::MANUAL_OVERRIDE) {
            return G_SOURCE_CONTINUE;
        }

        if (m_state == DaemonState::PROTECTED) {
            if (is_session_inhibited()) {
                m_last_seen_time = now;
                return G_SOURCE_CONTINUE;
            }

            int warn_trigger = m_config.away_timeout_sec - m_config.pre_lock_warning_sec;
            if (warn_trigger < 5) warn_trigger = 5;

            if (elapsed_seen >= warn_trigger) {
                std::string msg = "未检测到手机信号，将在 " + std::to_string(m_config.pre_lock_warning_sec) + " 秒后自动锁定屏幕...";
                std::cout << "[WARN] " << msg << std::endl;
                send_notification("人走锁定预警", msg, m_config.pre_lock_warning_sec * 1000);
                transition_to(DaemonState::PRE_LOCK_WARNING, "Away timeout warning triggered");
            }
        } else if (m_state == DaemonState::PRE_LOCK_WARNING) {
            if (elapsed_seen >= m_config.away_timeout_sec) {
                transition_to(DaemonState::LOCKED_AWAY, "Away timeout reached, locking screen");
                lock_screen();
            }
        }

        return G_SOURCE_CONTINUE;
    }

    // Static Thunks for C callbacks
    static void on_bluez_signal_thunk(GDBusConnection*, const gchar*, const gchar* object_path,
                                     const gchar*, const gchar*, GVariant* parameters, gpointer user_data) {
        const gchar* iface_name = nullptr;
        GVariant* changed_props = nullptr;
        g_variant_get(parameters, "(&s@a{sv}*)", &iface_name, &changed_props);

        if (iface_name && std::string(iface_name) == "org.bluez.Device1") {
            auto* self = static_cast<BluetoothLockDaemon*>(user_data);
            self->on_device_signal(object_path, changed_props);
        }
        if (changed_props) g_variant_unref(changed_props);
    }

    static void on_nm_signal_thunk(GDBusConnection*, const gchar*, const gchar*,
                                   const gchar*, const gchar*, GVariant*, gpointer user_data) {
        auto* self = static_cast<BluetoothLockDaemon*>(user_data);
        self->m_wifi_dirty = true;
    }

    static void on_prepare_for_sleep_thunk(GDBusConnection*, const gchar*, const gchar*,
                                          const gchar*, const gchar*, GVariant* parameters, gpointer user_data) {
        gboolean start = FALSE;
        g_variant_get(parameters, "(b)", &start);
        auto* self = static_cast<BluetoothLockDaemon*>(user_data);
        self->on_prepare_for_sleep(start);
    }

    static void on_screensaver_active_changed_thunk(GDBusConnection*, const gchar*, const gchar*,
                                                   const gchar*, const gchar*, GVariant* parameters, gpointer user_data) {
        gboolean is_active = FALSE;
        g_variant_get(parameters, "(b)", &is_active);
        auto* self = static_cast<BluetoothLockDaemon*>(user_data);
        self->on_screensaver_active_changed(is_active);
    }

    static gboolean on_timer_tick_thunk(gpointer user_data) {
        auto* self = static_cast<BluetoothLockDaemon*>(user_data);
        return self->on_timer_tick();
    }

    // D-Bus VTable Thunks
    static void on_dbus_method_call_thunk(GDBusConnection*, const gchar*, const gchar*,
                                          const gchar*, const gchar* method_name,
                                          GVariant* parameters, GDBusMethodInvocation* invocation,
                                          gpointer user_data) {
        auto* self = static_cast<BluetoothLockDaemon*>(user_data);
        if (g_strcmp0(method_name, "ToggleEnabled") == 0) {
            bool state = self->toggle_enabled();
            g_dbus_method_invocation_return_value(invocation, g_variant_new("(b)", state));
        } else if (g_strcmp0(method_name, "SetEnabled") == 0) {
            gboolean enable = TRUE;
            g_variant_get(parameters, "(b)", &enable);
            self->set_enabled(enable);
            g_dbus_method_invocation_return_value(invocation, nullptr);
        } else if (g_strcmp0(method_name, "ToggleTrustedUnlock") == 0) {
            bool state = self->toggle_trusted_unlock();
            g_dbus_method_invocation_return_value(invocation, g_variant_new("(b)", state));
        } else if (g_strcmp0(method_name, "SetTrustedUnlock") == 0) {
            gboolean enable = FALSE;
            g_variant_get(parameters, "(b)", &enable);
            self->set_trusted_unlock_enabled(enable);
            g_dbus_method_invocation_return_value(invocation, nullptr);
        } else if (g_strcmp0(method_name, "GetCurrentWifiInfo") == 0) {
            self->query_current_wifi();
            g_dbus_method_invocation_return_value(
                invocation,
                g_variant_new("(ssyss)",
                    self->get_current_ssid(),
                    self->get_current_bssid(),
                    self->get_current_strength(),
                    self->get_current_gateway_ip(),
                    self->get_current_gateway_mac()
                )
            );
        } else if (g_strcmp0(method_name, "OpenSettings") == 0) {
            self->open_settings();
            g_dbus_method_invocation_return_value(invocation, nullptr);
        } else if (g_strcmp0(method_name, "ReloadConfig") == 0) {
            self->reload_config();
            g_dbus_method_invocation_return_value(invocation, nullptr);
        } else {
            g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method");
        }
    }

    static GVariant* on_dbus_get_property_thunk(GDBusConnection*, const gchar*, const gchar*,
                                                const gchar*, const gchar* property_name,
                                                GError**, gpointer user_data) {
        auto* self = static_cast<BluetoothLockDaemon*>(user_data);
        if (g_strcmp0(property_name, "State") == 0) {
            return g_variant_new_string(self->get_state_str());
        } else if (g_strcmp0(property_name, "TargetMac") == 0) {
            return g_variant_new_string(self->get_target_mac());
        } else if (g_strcmp0(property_name, "DeviceName") == 0) {
            return g_variant_new_string(self->get_device_name());
        } else if (g_strcmp0(property_name, "Rssi") == 0) {
            return g_variant_new_int16(self->get_rssi());
        } else if (g_strcmp0(property_name, "Enabled") == 0) {
            return g_variant_new_boolean(self->is_enabled());
        } else if (g_strcmp0(property_name, "EnableTrustedUnlock") == 0) {
            return g_variant_new_boolean(self->is_trusted_unlock_enabled());
        } else if (g_strcmp0(property_name, "InTrustedWifi") == 0) {
            return g_variant_new_boolean(self->is_in_trusted_wifi());
        } else if (g_strcmp0(property_name, "CanUnlock") == 0) {
            return g_variant_new_boolean(self->can_unlock());
        } else if (g_strcmp0(property_name, "ActiveTrustedEnv") == 0) {
            return g_variant_new_string(self->get_active_trusted_env());
        } else if (g_strcmp0(property_name, "CurrentSsid") == 0) {
            return g_variant_new_string(self->get_current_ssid());
        } else if (g_strcmp0(property_name, "CurrentBssid") == 0) {
            return g_variant_new_string(self->get_current_bssid());
        }
        return nullptr;
    }

    static gboolean on_dbus_set_property_thunk(GDBusConnection*, const gchar*, const gchar*,
                                                const gchar*, const gchar* property_name,
                                                GVariant* value, GError**, gpointer user_data) {
        auto* self = static_cast<BluetoothLockDaemon*>(user_data);
        if (g_strcmp0(property_name, "Enabled") == 0) {
            self->set_enabled(g_variant_get_boolean(value));
            return TRUE;
        } else if (g_strcmp0(property_name, "EnableTrustedUnlock") == 0) {
            self->set_trusted_unlock_enabled(g_variant_get_boolean(value));
            return TRUE;
        }
        return FALSE;
    }
};

int main(int argc, char* argv[]) {
    std::string config_path = "config.ini";

    // 优先读取 XDG 标准用户配置 (~/.config/wayland-bluetooth-lock/config.ini)
    const char* config_dir = g_get_user_config_dir();
    if (config_dir) {
        std::string user_cfg = std::string(config_dir) + "/wayland-bluetooth-lock/config.ini";
        if (g_file_test(user_cfg.c_str(), G_FILE_TEST_EXISTS)) {
            config_path = user_cfg;
        }
    }

    if (argc > 1) {
        config_path = argv[1];
    }

    BluetoothLockDaemon daemon(config_path);

    auto on_unix_signal = [](gpointer user_data) -> gboolean {
        auto* d = static_cast<BluetoothLockDaemon*>(user_data);
        std::cout << "\n[INFO] Received termination signal, shutting down cleanly..." << std::endl;
        if (d) {
            d->quit();
        }
        return G_SOURCE_REMOVE;
    };

    g_unix_signal_add(SIGTERM, on_unix_signal, &daemon);
    g_unix_signal_add(SIGINT, on_unix_signal, &daemon);

    if (!daemon.init()) {
        std::cerr << "[FATAL] Initialization failed." << std::endl;
        return 1;
    }

    daemon.run();
    return 0;
}
