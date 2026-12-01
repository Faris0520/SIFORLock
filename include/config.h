#pragma once

// ========================================
// WIFI CONFIGURATION
// ========================================

#define WIFI_SSID               "rizprat"
#define WIFI_PASSWORD           "12345678"

// ========================================
// SIFORLOCK REST API CONFIGURATION
// ========================================
// Contoh lokal (Laravel): "http://192.168.1.100:8000"
// Contoh produksi:        "https://siforlock.example.com"
// Jangan akhiri dengan tanda slash (/)

#define API_BASE_URL            "http://192.168.1.13:8000"
#define DOOR_SLUG               "pintu-sistem-infor"

// ========================================
// SYNC & NETWORK TIMING
// ========================================

#define SYNC_INTERVAL_MS        30000UL   // Sync daftar kartu setiap 30 detik
#define ENROLL_POLL_INTERVAL_MS 2000UL    // Cek mode tambah kartu setiap 2 detik
#define LOG_FLUSH_INTERVAL_MS   10000UL   // Coba kirim ulang log tertunda setiap 10 detik
#define WIFI_RECONNECT_MS       10000UL   // Coba reconnect WiFi setiap 10 detik
#define HTTP_TIMEOUT_MS         5000      // Timeout HTTP request (ms)

// ========================================
// RELAY / SOLENOID LOCK (OPSIONAL)
// ========================================
// Set RELAY_PIN ke nomor GPIO (mis. 26) jika sudah terpasang relay.
// Biarkan -1 jika belum menggunakan relay.

#define RELAY_PIN               -1
#define RELAY_ACTIVE_LOW        true
