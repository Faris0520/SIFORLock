#pragma once

#include <Arduino.h>

// Inisialisasi cache NVS, koneksi WiFi, dan sync awal
void apiSetup();

// Dipanggil di loop() untuk reconnect WiFi, sync berkala, dan kirim ulang log tertunda
void apiLoop();

// Cek apakah UID (uppercase hex tanpa pemisah, mis. "A1B2C3D4") ada di daftar kartu aktif
bool apiIsCardAuthorized(const String &uid);

// Durasi buka kunci (detik) dari server (/sync)
uint16_t apiGetUnlockSeconds();

// Catat percobaan akses dan kirim ke POST /api/v1/doors/{slug}/logs (atau antrekan jika offline)
void apiRecordAccess(const String &uid, bool granted);

// Mode tambah kartu (enroll) dari web dashboard
bool apiIsEnrollMode();
bool apiConsumeEnrollStarted();
bool apiSubmitEnrollCard(const String &uid);

// Paksa sync sekarang (opsional)
bool apiSyncNow();

// Status koneksi WiFi & jumlah kartu ter-cache
bool apiIsWifiConnected();
size_t apiGetAuthorizedCardCount();
