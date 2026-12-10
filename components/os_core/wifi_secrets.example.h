#pragma once
// Template for the compiled-in Wi-Fi network. Copy it to wifi_secrets.h (same folder) and fill in
// the values. wifi_secrets.h is git-ignored: never commit real credentials.
//
// When wifi_secrets.h exists, the firmware adds this network to the saved list at every boot and
// switches Wi-Fi on, so the clock is set over SNTP without using the on-screen keyboard.
// The credentials end up in plain text inside the firmware image.
#define OS_WIFI_SSID     "my-network"
#define OS_WIFI_PASSWORD "my-password"
