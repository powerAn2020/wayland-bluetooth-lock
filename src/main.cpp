#include <gio/gio.h>
#include <glib.h>
#include <glib-unix.h>
#include <iostream>
#include <string>
#include <chrono>
#include <algorithm>
#include <csignal>
#include <memory>
#include <vector>

enum class DaemonState {
    INITIALIZING,
    PROTECTED,           // 正常受保护态：手机在场，屏幕开
    PRE_LOCK_WARNING,    // 离开预警态：已离席，发出前摇提示
    LOCKED_AWAY,         // 离席已锁屏态：屏幕已锁，停止扫描省电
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

struct Config {
    std::string target_mac = "";
    std::vector<std::string> target_macs;
    int away_timeout_sec = 25;
    int pre_lock_warning_sec = 5;
    bool bluetooth_priority_lock = true;
    bool respect_inhibit = false;
    int unlock_grace_period_sec = 6;
};

static const gchar g_dynamic_lock_introspection_xml[] =
    "<node>"
    "  <interface name='org.poweran.DynamicLock'>"
    "    <property name='State' type='s' access='read'/>"
    "    <property name='TargetMac' type='s' access='read'/>"
    "    <property name='DeviceName' type='s' access='read'/>"
    "    <property name='Rssi' type='n' access='read'/>"
    "    <property name='Enabled' type='b' access='readwrite'/>"
    "    <method name='ToggleEnabled'>"
    "      <arg type='b' direction='out' name='new_state'/>"
    "    </method>"
    "    <method name='SetEnabled'>"
    "      <arg type='b' direction='in' name='enable'/>"
    "    </method>"
    "    <method name='OpenSettings'/>"
    "    <method name='ReloadConfig'/>"
    "  </interface>"
    "</node>";

class BluetoothLockDaemon {
public:
    BluetoothLockDaemon(const std::string& config_path) : m_config_path(config_path) {
        m_loop = g_main_loop_new(nullptr, FALSE);
    }

    ~BluetoothLockDaemon() {
        if (m_delayed_discovery_id > 0) g_source_remove(m_delayed_discovery_id);
        stop_discovery();
        if (m_name_owner_id > 0) g_bus_unown_name(m_name_owner_id);
        if (m_dbus_reg_id > 0 && m_session_bus) g_dbus_connection_unregister_object(m_session_bus, m_dbus_reg_id);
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

        // 注册 GNOME Shell 扩展使用的 D-Bus 接口
        register_dbus_server();

        // 仅订阅 BlueZ Device1 属性变化（按信号首参数过滤）
        m_bluez_sub_id = g_dbus_connection_signal_subscribe(
            m_system_bus,
            "org.bluez",
            "org.freedesktop.DBus.Properties",
            "PropertiesChanged",
            nullptr,
            "org.bluez.Device1",
            G_DBUS_SIGNAL_FLAGS_NONE,
            on_bluez_signal_thunk,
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

        // 初始化检查锁屏状态
        bool is_locked = check_screen_locked();
        m_last_seen_time = std::chrono::steady_clock::now();

        if (is_locked) {
            transition_to(DaemonState::LOCKED_AWAY, "Initial state: Screen is currently locked");
        } else {
            m_state = DaemonState::PROTECTED;
            notify_property_changed("State", g_variant_new_string(state_to_string(m_state)));
            // 延迟 2 秒开启 BLE 扫描，避开桌面登录瞬间的信号与扩展加载风暴
            m_delayed_discovery_id = g_timeout_add_seconds(2, [](gpointer data) -> gboolean {
                auto* self = static_cast<BluetoothLockDaemon*>(data);
                self->m_delayed_discovery_id = 0;
                if (self->m_enabled && (self->m_state == DaemonState::PROTECTED || self->m_state == DaemonState::MANUAL_OVERRIDE)) {
                    self->start_discovery();
                }
                return G_SOURCE_REMOVE;
            }, this);
        }

        // 异步查询设备别名
        query_device_name();

        // 启动主轮询定时器（每 1 秒一次心跳检查）
        m_timer_id = g_timeout_add_seconds(1, on_timer_tick_thunk, this);

        std::cout << "[INFO] Wayland Bluetooth Lock Daemon initialized successfully." << std::endl;
        std::cout << "[INFO] Target device: " << m_config.target_mac 
                  << ", Away Timeout: " << m_config.away_timeout_sec << "s"
                  << ", Priority Lock: " << (m_config.bluetooth_priority_lock ? "YES" : "NO") << std::endl;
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

    // D-Bus 供 GNOME 扩展调用的方法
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
    }

    void open_settings() {
        std::cout << "[ACTION] Launching GUI configurator from D-Bus request..." << std::endl;
        g_spawn_command_line_async("wayland-bluetooth-lock-config", nullptr);
    }

    void reload_config() {
        std::cout << "[CONFIG] Reloading config from D-Bus request..." << std::endl;
        load_config();
        query_device_name();
        notify_property_changed("TargetMac", g_variant_new_string(m_config.target_mac.c_str()));
        notify_property_changed("DeviceName", g_variant_new_string(m_device_name.c_str()));
    }

    // D-Bus 属性读取
    const char* get_state_str() const {
        return state_to_string(m_state);
    }
    const char* get_target_mac() const {
        return m_config.target_mac.c_str();
    }
    const char* get_device_name() const {
        return m_device_name.c_str();
    }
    int16_t get_rssi() const {
        return m_rssi;
    }
    bool is_enabled() const {
        return m_enabled;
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
    guint m_screensaver_sub_id = 0;
    guint m_timer_id = 0;

    DaemonState m_state = DaemonState::INITIALIZING;
    bool m_enabled = true;
    int16_t m_rssi = 0;
    std::string m_device_name = "蓝牙设备";

    std::chrono::steady_clock::time_point m_last_seen_time;
    std::chrono::steady_clock::time_point m_unlock_time;
    std::chrono::steady_clock::time_point m_last_rssi_notify_time;
    int16_t m_last_notified_rssi = 0;
    guint m_delayed_discovery_id = 0;
    bool m_is_discovering = false;
    std::vector<std::string> m_target_path_suffixes;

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
            "/org/poweran/DynamicLock",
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
            "org.poweran.DynamicLock",
            G_BUS_NAME_OWNER_FLAGS_NONE,
            nullptr,
            nullptr,
            nullptr,
            nullptr
        );

        std::cout << "[DBUS] Exported org.poweran.DynamicLock on Session Bus." << std::endl;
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
            "/org/poweran/DynamicLock",
            "org.freedesktop.DBus.Properties",
            "PropertiesChanged",
            g_variant_new("(sa{sv}as)", "org.poweran.DynamicLock", &changed, &invalidated),
            nullptr
        );
    }

    void query_device_name() {
        if (!m_system_bus) return;
        if (m_target_path_suffixes.empty() || (m_target_path_suffixes.size() == 1 && m_target_path_suffixes[0] == "dev_NONE")) {
            m_device_name = "未配置目标设备";
            return;
        }

        std::string all_names = "";
        for (const auto& suffix : m_target_path_suffixes) {
            std::string dev_path = "/org/bluez/hci0/" + suffix;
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

            std::string single_name = "";
            if (res) {
                GVariant* val = nullptr;
                g_variant_get(res, "(v)", &val);
                const gchar* name = g_variant_get_string(val, nullptr);
                if (name && strlen(name) > 0) {
                    single_name = name;
                }
                g_variant_unref(val);
                g_variant_unref(res);
            } else {
                if (error) g_clear_error(&error);
            }

            if (single_name.empty()) {
                if (suffix.rfind("dev_", 0) == 0) {
                    std::string mac = suffix.substr(4);
                    std::replace(mac.begin(), mac.end(), '_', ':');
                    single_name = mac;
                } else {
                    single_name = suffix;
                }
            }

            if (!all_names.empty()) all_names += ", ";
            all_names += single_name;
        }

        if (!all_names.empty()) {
            m_device_name = all_names;
            std::cout << "[BLUETOOTH] Target device(s): " << m_device_name << std::endl;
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

            gboolean prio = g_key_file_get_boolean(keyfile, "policy", "bluetooth_priority_lock", &error);
            if (!error) m_config.bluetooth_priority_lock = prio;
            g_clear_error(&error);

            gboolean inhib = g_key_file_get_boolean(keyfile, "policy", "respect_inhibit", &error);
            if (!error) m_config.respect_inhibit = inhib;
            g_clear_error(&error);

            int grace = g_key_file_get_integer(keyfile, "advanced", "unlock_grace_period_seconds", nullptr);
            if (grace >= 2 && grace <= 30) m_config.unlock_grace_period_sec = grace;

            std::cout << "[CONFIG] Loaded from " << m_config_path << std::endl;
        } else {
            std::cout << "[CONFIG] Using default configuration (Could not read " << m_config_path 
                      << ": " << (error ? error->message : "unknown") << ")" << std::endl;
            if (error) g_error_free(error);
        }
        g_key_file_free(keyfile);

        // 格式化目标 MAC 列表，例如 AA:BB:CC:DD:EE:FF -> dev_AA_BB_CC_DD_EE_FF
        m_config.target_macs.clear();
        m_target_path_suffixes.clear();

        std::string raw = m_config.target_mac;
        std::string cur = "";
        for (char c : raw) {
            if (c == ',' || c == ';' || isspace(c)) {
                if (!cur.empty()) {
                    if (cur != "00:00:00:00:00:00") {
                        m_config.target_macs.push_back(cur);
                    }
                    cur.clear();
                }
            } else {
                cur += toupper(c);
            }
        }
        if (!cur.empty() && cur != "00:00:00:00:00:00") {
            m_config.target_macs.push_back(cur);
        }

        for (const auto& mac : m_config.target_macs) {
            std::string formatted_mac = mac;
            std::replace(formatted_mac.begin(), formatted_mac.end(), ':', '_');
            for (auto& c : formatted_mac) c = toupper(c);
            m_target_path_suffixes.push_back("dev_" + formatted_mac);
        }

        if (m_target_path_suffixes.empty()) {
            std::cout << "[CONFIG] Notice: No target_mac configured yet. Please configure via GUI or config.ini." << std::endl;
            m_target_path_suffixes.push_back("dev_NONE");
        }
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
            g_variant_new("(u)", 8), // 8 = Inhibit idle / screensaver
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

        // 设置被动 LE 过滤
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&b, "{sv}", "Transport", g_variant_new_string("le"));
        g_variant_builder_add(&b, "{sv}", "DuplicateData", g_variant_new_boolean(FALSE));

        GError* error = nullptr;
        GVariant* result = g_dbus_connection_call_sync(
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
        if (result) g_variant_unref(result);
        if (error) {
            std::cerr << "[WARN] SetDiscoveryFilter: " << error->message << std::endl;
            g_clear_error(&error);
        }

        result = g_dbus_connection_call_sync(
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
        if (result) g_variant_unref(result);
        if (error) {
            std::cerr << "[WARN] StartDiscovery: " << error->message << std::endl;
            g_clear_error(&error);
        } else {
            m_is_discovering = true;
            std::cout << "[BLUETOOTH] Passive LE scanning started." << std::endl;
        }
    }

    void stop_discovery() {
        if (m_delayed_discovery_id > 0) {
            g_source_remove(m_delayed_discovery_id);
            m_delayed_discovery_id = 0;
        }
        if (!m_is_discovering || !m_system_bus) return;
        GError* error = nullptr;
        GVariant* result = g_dbus_connection_call_sync(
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
        if (result) g_variant_unref(result);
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

        if (m_state == DaemonState::LOCKED_AWAY || m_state == DaemonState::PAUSED) {
            stop_discovery();
        } else if (m_state == DaemonState::PROTECTED || m_state == DaemonState::MANUAL_OVERRIDE) {
            start_discovery();
        }
    }

    void on_device_signal(const char* object_path, GVariant* changed_props) {
        if (!object_path) return;
        std::string path_str(object_path);

        bool matched = false;
        for (const auto& suffix : m_target_path_suffixes) {
            if (path_str.find(suffix) != std::string::npos) {
                matched = true;
                break;
            }
        }

        if (matched) {
            m_last_seen_time = std::chrono::steady_clock::now();

            int16_t rssi = 0;
            if (g_variant_lookup(changed_props, "RSSI", "n", &rssi)) {
                m_rssi = rssi;
                auto now = m_last_seen_time;
                auto elapsed_rssi = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_last_rssi_notify_time).count();
                // 节流保护：至少间隔 1.5 秒，或信号差值 >= 5dBm 且间隔 >= 800ms 才对外广播 D-Bus 信号
                if (elapsed_rssi >= 1500 || (std::abs(rssi - m_last_notified_rssi) >= 5 && elapsed_rssi >= 800)) {
                    m_last_rssi_notify_time = now;
                    m_last_notified_rssi = rssi;
                    notify_property_changed("Rssi", g_variant_new_int16(rssi));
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
            } else if (m_state == DaemonState::LOCKED_AWAY && !check_screen_locked()) {
                std::cout << "[SIGNAL] Device beacon detected after screen unlock! Restoring protection." << std::endl;
                m_unlock_time = std::chrono::steady_clock::time_point{};
                transition_to(DaemonState::PROTECTED, "Device detected after unlock");
            }
        }
    }

    void on_screensaver_active_changed(bool is_active) {
        std::cout << "[SESSION] ScreenSaver ActiveChanged: " << (is_active ? "LOCKED" : "UNLOCKED") << std::endl;

        if (is_active) {
            m_unlock_time = std::chrono::steady_clock::time_point{};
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
                std::cout << "[SESSION] Screen unlocked. Waiting up to " 
                          << m_config.unlock_grace_period_sec << "s for phone beacon..." << std::endl;
            }
        }
    }

    gboolean on_timer_tick() {
        if (!m_enabled || m_state == DaemonState::PAUSED) {
            return G_SOURCE_CONTINUE;
        }

        // 仅在屏幕真正锁定且无待处理的开屏缓冲判定时跳过
        if (m_state == DaemonState::LOCKED_AWAY && m_unlock_time.time_since_epoch().count() == 0) {
            return G_SOURCE_CONTINUE;
        }

        auto now = std::chrono::steady_clock::now();
        auto elapsed_seen = std::chrono::duration_cast<std::chrono::seconds>(now - m_last_seen_time).count();

        // 检查解锁后的冷却判定
        if (m_unlock_time.time_since_epoch().count() > 0) {
            auto elapsed_unlock = std::chrono::duration_cast<std::chrono::seconds>(now - m_unlock_time).count();
            if (elapsed_unlock >= m_config.unlock_grace_period_sec) {
                m_unlock_time = std::chrono::steady_clock::time_point{}; // 重置冷却时间戳
                if (elapsed_seen >= m_config.away_timeout_sec) {
                    transition_to(DaemonState::MANUAL_OVERRIDE, 
                        "User manually unlocked without phone in range; entering override exemption");
                    return G_SOURCE_CONTINUE;
                } else {
                    transition_to(DaemonState::PROTECTED, 
                        "Phone confirmed present during grace period");
                }
            } else {
                // 还在开屏探测缓冲期内，若已捕获到手机信号，提前进入保护态
                if (elapsed_seen < m_config.away_timeout_sec) {
                    m_unlock_time = std::chrono::steady_clock::time_point{};
                    transition_to(DaemonState::PROTECTED, 
                        "Phone detected during unlock grace period");
                } else {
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
        GVariant* invalidated_props = nullptr;
        g_variant_get(parameters, "(&s@a{sv}@as)", &iface_name, &changed_props, &invalidated_props);

        if (iface_name && std::string(iface_name) == "org.bluez.Device1") {
            auto* self = static_cast<BluetoothLockDaemon*>(user_data);
            self->on_device_signal(object_path, changed_props);
        }
        if (changed_props) g_variant_unref(changed_props);
        if (invalidated_props) g_variant_unref(invalidated_props);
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
