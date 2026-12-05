// wifi_settings_example.h - copy this file to wifi_settings.h (same folder) and fill in your own values.
// Never share or upload your real wifi_settings.h.
#pragma once
#include <Arduino.h>
#include <IPAddress.h>

const char *WIFI_SSID = "YOUR_WIFI_NAME";
const char *WIFI_PASS = "YOUR_WIFI_PASSWORD";

// Fixed address on your network: 1 = use the addresses below, 0 = get one from the router (DHCP)
#define USE_STATIC_IP 0
IPAddress CFG_IP(192, 168, 1, 60);
IPAddress CFG_GW(192, 168, 1, 1);
IPAddress CFG_MASK(255, 255, 255, 0);
IPAddress CFG_DNS1(1, 1, 1, 1);
IPAddress CFG_DNS2(8, 8, 8, 8);

// Optional backup network (used when the main one is gone): remove the // to use it
// #define WIFI_SSID2 "YOUR_BACKUP_WIFI_NAME"
// #define WIFI_PASS2 "YOUR_BACKUP_WIFI_PASSWORD"
