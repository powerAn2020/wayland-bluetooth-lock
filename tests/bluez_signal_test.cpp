#include <gio/gio.h>
#include <glib.h>
#include <glib-unix.h>
#include <algorithm>
#include <chrono>
#include <csignal>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#define private public
#define main daemon_main_for_bluez_signal_test
#include "../src/main.cpp"
#undef main
#undef private

int main() {
    BluetoothLockDaemon daemon("/tmp/unused-wayland-bluetooth-lock-config");
    daemon.m_target_path_suffixes = {"dev_AA_BB_CC_DD_EE_FF"};
    daemon.m_state = DaemonState::PROTECTED;
    daemon.m_last_rssi_notify_time = std::chrono::steady_clock::now();
    daemon.m_last_notified_rssi = -65;

    for (int i = 0; i < 1000; ++i) {
        GVariantBuilder changed_properties;
        g_variant_builder_init(&changed_properties, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&changed_properties, "{sv}", "RSSI", g_variant_new_int16(-65));

        GVariantBuilder invalidated_properties;
        g_variant_builder_init(&invalidated_properties, G_VARIANT_TYPE("as"));

        GVariant* signal_fields[] = {
            g_variant_new_string("org.bluez.Device1"),
            g_variant_builder_end(&changed_properties),
            g_variant_builder_end(&invalidated_properties)
        };
        GVariant* parameters = g_variant_ref_sink(g_variant_new_tuple(signal_fields, G_N_ELEMENTS(signal_fields)));

        BluetoothLockDaemon::on_bluez_signal_thunk(
            nullptr,
            "org.bluez",
            "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF",
            "org.freedesktop.DBus.Properties",
            "PropertiesChanged",
            parameters,
            &daemon
        );

        g_variant_unref(parameters);
    }

    g_assert_cmpint(daemon.get_rssi(), ==, -65);
    return 0;
}
