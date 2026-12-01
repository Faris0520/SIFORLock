#include <Arduino.h>
#include <Wire.h>
#include <string.h>
#include <esp_arduino_version.h>

#include "config.h"
#include "api_client.h"

// ========================================
// PIN CONFIGURATION
// ========================================

#define SDA_PIN       21
#define SCL_PIN       22
#define BUZZER_PIN    23

#define RFID_ADDRESS  0x28
#define I2C_FREQ      100000

// ========================================
// PASSIVE BUZZER - CORE 2.X / 3.X
// ========================================

bool buzzerReady = false;

#if ESP_ARDUINO_VERSION_MAJOR >= 3

// ESP32 Arduino Core 3.x

bool setupBuzzer() {
  return ledcAttach(BUZZER_PIN, 2000, 8);
}

void buzzerTone(uint32_t frequency) {
  ledcWriteTone(BUZZER_PIN, frequency);
}

#else

// ESP32 Arduino Core 2.x

#define BUZZER_CHANNEL 0

bool setupBuzzer() {
  double result = ledcSetup(BUZZER_CHANNEL, 2000, 8);

  if (result <= 0) return false;

  ledcAttachPin(BUZZER_PIN, BUZZER_CHANNEL);

  return true;
}

void buzzerTone(uint32_t frequency) {
  if (frequency == 0) {
    ledcWrite(BUZZER_CHANNEL, 0);
  } else {
    ledcWriteTone(BUZZER_CHANNEL, frequency);
  }
}

#endif

void buzzerBeep(
  uint32_t frequency = 2000,
  uint16_t duration = 150
) {
  if (!buzzerReady) return;

  buzzerTone(frequency);
  delay(duration);
  buzzerTone(0);
}

void buzzerSuccess() {
  buzzerBeep(2000, 100);
  delay(70);
  buzzerBeep(2600, 150);
}

void buzzerError() {
  buzzerBeep(500, 300);
}

void buzzerEnrollReady() {
  buzzerBeep(1800, 80);
  delay(60);
  buzzerBeep(1800, 80);
}

void buzzerEnrollCaptured() {
  buzzerBeep(1800, 70);
  delay(50);
  buzzerBeep(2200, 70);
  delay(50);
  buzzerBeep(2800, 120);
}

// ========================================
// SI512 / PN512 REGISTERS
// ========================================

#define CommandReg       0x01
#define ComIrqReg        0x04
#define ErrorReg         0x06
#define FIFODataReg      0x09
#define FIFOLevelReg     0x0A
#define ControlReg       0x0C
#define BitFramingReg    0x0D
#define CollReg          0x0E

#define ModeReg          0x11
#define TxModeReg        0x12
#define RxModeReg        0x13
#define TxControlReg     0x14
#define TxASKReg         0x15

#define ModWidthReg      0x24
#define RFCfgReg         0x26

#define TModeReg         0x2A
#define TPrescalerReg    0x2B
#define TReloadRegH      0x2C
#define TReloadRegL      0x2D

#define VersionReg       0x37

// ========================================
// COMMANDS
// ========================================

#define CMD_IDLE         0x00
#define CMD_TRANSCEIVE   0x0C
#define CMD_SOFTRESET    0x0F

#define PICC_REQA        0x26
#define PICC_HLTA        0x50

// ========================================
// GLOBAL VARIABLES
// ========================================

enum ReaderStatus : uint8_t {
  ST_OK,
  ST_TIMEOUT,
  ST_COLLISION,
  ST_ERROR
};

uint8_t i2cAddr = RFID_ADDRESS;

bool readerOK = false;

unsigned long lastHealthCheck = 0;

// ========================================
// I2C REGISTER ACCESS
// ========================================

bool writeReg(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(i2cAddr);

  Wire.write(reg);
  Wire.write(value);

  return Wire.endTransmission() == 0;
}

uint8_t readReg(uint8_t reg) {
  Wire.beginTransmission(i2cAddr);
  Wire.write(reg);

  if (Wire.endTransmission() != 0) {
    return 0xFF;
  }

  if (Wire.requestFrom((uint8_t)i2cAddr, (uint8_t)1) != 1) {
    return 0xFF;
  }

  return Wire.read();
}

void setBits(uint8_t reg, uint8_t mask) {
  uint8_t value = readReg(reg);

  if (value != 0xFF) {
    writeReg(reg, value | mask);
  }
}

void clearBits(uint8_t reg, uint8_t mask) {
  uint8_t value = readReg(reg);

  if (value != 0xFF) {
    writeReg(reg, value & ~mask);
  }
}

// ========================================
// ISO14443A CRC
// ========================================

void crcA(
  const uint8_t *data,
  uint8_t length,
  uint8_t *output
) {
  uint16_t crc = 0x6363;

  for (uint8_t i = 0; i < length; i++) {
    uint8_t value = data[i] ^ (uint8_t)(crc & 0xFF);

    value ^= (uint8_t)(value << 4);

    crc = (crc >> 8)
        ^ ((uint16_t)value << 8)
        ^ ((uint16_t)value << 3)
        ^ ((uint16_t)value >> 4);
  }

  output[0] = crc & 0xFF;
  output[1] = crc >> 8;
}

// ========================================
// TRANSCEIVE
// ========================================

ReaderStatus transceive(
  const uint8_t *tx,
  uint8_t txLength,
  uint8_t *rx,
  uint8_t *rxLength,
  uint8_t txLastBits
) {
  writeReg(CommandReg, CMD_IDLE);

  // Clear interrupt flags
  writeReg(ComIrqReg, 0x7F);

  // Flush FIFO
  writeReg(FIFOLevelReg, 0x80);

  // Send data
  for (uint8_t i = 0; i < txLength; i++) {
    if (!writeReg(FIFODataReg, tx[i])) {
      *rxLength = 0;
      return ST_ERROR;
    }
  }

  writeReg(BitFramingReg, txLastBits);

  // Start transceive
  writeReg(CommandReg, CMD_TRANSCEIVE);

  setBits(BitFramingReg, 0x80);

  unsigned long deadline = millis() + 60;

  bool done = false;

  while ((long)(millis() - deadline) < 0) {
    uint8_t irq = readReg(ComIrqReg);

    if (irq == 0xFF) {
      *rxLength = 0;
      return ST_ERROR;
    }

    if (irq & 0x30) {
      done = true;
      break;
    }

    if (irq & 0x01) {
      break;
    }
  }

  clearBits(BitFramingReg, 0x80);

  if (!done) {
    *rxLength = 0;
    return ST_TIMEOUT;
  }

  uint8_t error = readReg(ErrorReg);

  if (error == 0xFF || (error & 0x13)) {
    *rxLength = 0;
    return ST_ERROR;
  }

  uint8_t count = readReg(FIFOLevelReg);

  if (count == 0xFF) {
    *rxLength = 0;
    return ST_ERROR;
  }

  uint8_t capacity = *rxLength;

  if (count > 64) {
    *rxLength = 0;
    return ST_ERROR;
  }

  uint8_t received = 0;

  for (uint8_t i = 0; i < count; i++) {
    uint8_t value = readReg(FIFODataReg);

    if (value == 0xFF) {
      *rxLength = 0;
      return ST_ERROR;
    }

    if (received < capacity) {
      rx[received++] = value;
    }
  }

  *rxLength = received;

  if (error & 0x08) {
    return ST_COLLISION;
  }

  return ST_OK;
}

// ========================================
// CARD DETECTION
// ========================================

bool cardPresent(uint8_t *atqa) {
  writeReg(TxModeReg, 0x00);
  writeReg(RxModeReg, 0x00);
  writeReg(ModWidthReg, 0x26);

  clearBits(CollReg, 0x80);

  uint8_t command = PICC_REQA;
  uint8_t length = 2;

  ReaderStatus status = transceive(
    &command,
    1,
    atqa,
    &length,
    7
  );

  return (
    (status == ST_OK || status == ST_COLLISION)
    && length == 2
  );
}

// ========================================
// READ CARD UID
// Supports 4, 7 and 10 byte UID
// ========================================

bool selectCard(
  uint8_t *uid,
  uint8_t *uidLength,
  uint8_t *sak
) {
  static const uint8_t SEL[3] = {
    0x93, 0x95, 0x97
  };

  *uidLength = 0;

  for (uint8_t level = 0; level < 3; level++) {

    clearBits(CollReg, 0x80);

    // Anticollision
    uint8_t command[2] = {
      SEL[level],
      0x20
    };

    uint8_t part[5];
    uint8_t length = sizeof(part);

    if (
      transceive(
        command,
        2,
        part,
        &length,
        0
      ) != ST_OK || length != 5
    ) {
      return false;
    }

    // BCC validation
    uint8_t bcc = part[0]
                ^ part[1]
                ^ part[2]
                ^ part[3];

    if (bcc != part[4]) {
      return false;
    }

    // Select
    uint8_t select[9];

    select[0] = SEL[level];
    select[1] = 0x70;

    memcpy(&select[2], part, 5);

    crcA(select, 7, &select[7]);

    uint8_t response[3];
    length = sizeof(response);

    if (
      transceive(
        select,
        9,
        response,
        &length,
        0
      ) != ST_OK || length != 3
    ) {
      return false;
    }

    // Validate SAK CRC
    uint8_t crc[2];

    crcA(response, 1, crc);

    if (
      crc[0] != response[1] ||
      crc[1] != response[2]
    ) {
      return false;
    }

    *sak = response[0];

    if (response[0] & 0x04) {

      // Cascade tag
      if (part[0] != 0x88 || *uidLength > 7) {
        return false;
      }

      memcpy(&uid[*uidLength], &part[1], 3);

      *uidLength += 3;

    } else {

      if (*uidLength > 6) {
        return false;
      }

      memcpy(&uid[*uidLength], part, 4);

      *uidLength += 4;

      return true;
    }
  }

  return false;
}

// ========================================
// HALT CARD
// ========================================

void haltCard() {
  uint8_t command[4] = {
    PICC_HLTA,
    0x00,
    0x00,
    0x00
  };

  crcA(command, 2, &command[2]);

  uint8_t response[2];
  uint8_t length = sizeof(response);

  transceive(
    command,
    4,
    response,
    &length,
    0
  );
}

// ========================================
// CARD TYPE
// ========================================

const char* cardTypeName(uint8_t sak) {
  switch (sak & 0x7F) {

    case 0x00:
      return "MIFARE Ultralight / NTAG";

    case 0x08:
      return "MIFARE Classic 1K";

    case 0x09:
      return "MIFARE Mini";

    case 0x10:
      return "MIFARE Plus 2K";

    case 0x11:
      return "MIFARE Plus 4K";

    case 0x18:
      return "MIFARE Classic 4K";

    case 0x20:
      return "ISO14443-4 / DESFire";

    default:
      return "Unknown";
  }
}

// ========================================
// INITIALIZE RFID READER
// ========================================

bool initReader() {
  Serial.println("[INFO] Checking HW-147C...");

  Wire.beginTransmission(RFID_ADDRESS);

  if (Wire.endTransmission() != 0) {
    Serial.println("[ERROR] RFID tidak merespons I2C.");
    return false;
  }

  i2cAddr = RFID_ADDRESS;

  uint8_t version = readReg(VersionReg);

  Serial.print("[INFO] Version Register: 0x");
  Serial.println(version, HEX);

  if (version == 0x00 || version == 0xFF) {
    Serial.println("[ERROR] Chip tidak merespons register.");
    return false;
  }

  Serial.println("[OK] Chip terdeteksi.");

  // Software reset
  if (!writeReg(CommandReg, CMD_SOFTRESET)) {
    return false;
  }

  delay(50);

  // Wait for reset completion
  unsigned long start = millis();

  while (true) {
    uint8_t command = readReg(CommandReg);

    if (command == 0xFF) {
      Serial.println("[ERROR] Gagal membaca CommandReg.");
      return false;
    }

    if (!(command & 0x10)) {
      break;
    }

    if (millis() - start >= 500) {
      Serial.println("[ERROR] Reset timeout.");
      return false;
    }

    delay(1);
  }

  // Configure communication
  writeReg(TxModeReg, 0x00);
  writeReg(RxModeReg, 0x00);

  writeReg(ModWidthReg, 0x26);

  // Timer configuration
  writeReg(TModeReg, 0x80);
  writeReg(TPrescalerReg, 0xA9);
  writeReg(TReloadRegH, 0x03);
  writeReg(TReloadRegL, 0xE8);

  // 100% ASK modulation
  writeReg(TxASKReg, 0x40);

  // CRC preset
  writeReg(ModeReg, 0x3D);

  // Initiator mode for Si512 / PN512
  writeReg(ControlReg, 0x10);

  // Maximum receiver gain
  writeReg(RFCfgReg, 0x70);

  // Activate antenna
  setBits(TxControlReg, 0x03);

  delay(10);

  Serial.println("[OK] RFID reader initialized.");

  return true;
}

// ========================================
// RELAY / DOOR LOCK CONTROL (NON-BLOCKING)
// ========================================

bool doorUnlocked = false;
unsigned long doorUnlockUntilMs = 0;

void setupDoorLock() {
#if RELAY_PIN >= 0
  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, RELAY_ACTIVE_LOW ? HIGH : LOW);
  Serial.print("[OK] Relay lock initialized on GPIO ");
  Serial.println(RELAY_PIN);
#endif
}

void unlockDoor(uint16_t seconds) {
  doorUnlocked = true;
  doorUnlockUntilMs = millis() + (static_cast<unsigned long>(seconds) * 1000UL);
#if RELAY_PIN >= 0
  digitalWrite(RELAY_PIN, RELAY_ACTIVE_LOW ? LOW : HIGH);
#endif
}

void updateDoorLock() {
  if (doorUnlocked && static_cast<long>(millis() - doorUnlockUntilMs) >= 0) {
    doorUnlocked = false;
#if RELAY_PIN >= 0
    digitalWrite(RELAY_PIN, RELAY_ACTIVE_LOW ? HIGH : LOW);
#endif
    Serial.println("[LOCK] Pintu terkunci kembali.");
  }
}

// ========================================
// PRINT & FORMAT UID
// ========================================

String formatUIDHex(const uint8_t *uid, uint8_t uidLength) {
  String result;
  result.reserve(uidLength * 2);

  for (uint8_t i = 0; i < uidLength; i++) {
    char hex[3];
    snprintf(hex, sizeof(hex), "%02X", uid[i]);
    result += hex;
  }

  return result;
}

void printUID(uint8_t *uid, uint8_t uidLength) {
  Serial.print("UID: ");

  for (uint8_t i = 0; i < uidLength; i++) {
    if (uid[i] < 0x10) {
      Serial.print("0");
    }

    Serial.print(uid[i], HEX);

    if (i < uidLength - 1) {
      Serial.print(":");
    }
  }

  Serial.println();
}

// ========================================
// SETUP
// ========================================

void setup() {
  Serial.begin(115200);

  delay(500);

  Serial.println();
  Serial.println("================================");
  Serial.println("      ESP32 HW-147C RFID");
  Serial.println("================================");

  // Passive buzzer initialization
  buzzerReady = setupBuzzer();

  if (buzzerReady) {
    Serial.println("[OK] Passive buzzer initialized.");
  } else {
    Serial.println("[ERROR] Buzzer initialization failed.");
  }

  // Relay lock initialization (opsional)
  setupDoorLock();

  // WiFi & REST API initialization (sync whitelist + NVS cache)
  apiSetup();

  // I2C initialization
  Wire.begin(
    SDA_PIN,
    SCL_PIN,
    I2C_FREQ
  );

  Serial.println("[INFO] I2C initialized.");
  Serial.println("[INFO] SDA: GPIO 21");
  Serial.println("[INFO] SCL: GPIO 22");
  Serial.println("[INFO] I2C Address: 0x28");
  Serial.println("[INFO] Buzzer: GPIO 23");

  Serial.println();

  // RFID initialization
  readerOK = initReader();

  if (readerOK) {

    Serial.println();
    Serial.println("================================");
    Serial.println("[READY] RFID READY");
    Serial.println("Tempelkan kartu RFID...");
    Serial.println("================================");

    // Success sound
    buzzerSuccess();

  } else {

    Serial.println();
    Serial.println("[ERROR] RFID initialization failed.");

    buzzerError();
  }
}

// ========================================
// LOOP
// ========================================

void loop() {
  // Update status relay kunci & koneksi/sync REST API
  updateDoorLock();
  apiLoop();

  if (apiConsumeEnrollStarted()) {
    buzzerEnrollReady();
  }

  // Check reader health every 3 seconds
  if (millis() - lastHealthCheck >= 3000) {

    lastHealthCheck = millis();

    bool alive = false;

    uint8_t version = readReg(VersionReg);

    if (version != 0x00 && version != 0xFF) {
      alive = true;
    }

    if (!alive || !readerOK) {

      Serial.println("[INFO] Reinitializing RFID...");

      readerOK = initReader();

      if (readerOK) {
        Serial.println("[READY] RFID ready.");
        buzzerBeep(2000, 100);
      }
    }
  }

  if (!readerOK) {
    delay(100);
    return;
  }

  // Detect card
  uint8_t atqa[2];

  if (!cardPresent(atqa)) {
    delay(30);
    return;
  }

  // Read UID
  uint8_t uid[10];
  uint8_t uidLength = 0;
  uint8_t sak = 0;

  if (!selectCard(uid, &uidLength, &sak)) {
    delay(30);
    return;
  }

  // Display card information
  Serial.println();
  Serial.println("================================");
  Serial.println("[KARTU TERDETEKSI]");

  printUID(uid, uidLength);

  Serial.print("UID Length: ");
  Serial.print(uidLength);
  Serial.println(" bytes");

  Serial.print("ATQA: ");

  for (uint8_t i = 0; i < 2; i++) {
    if (atqa[i] < 0x10) {
      Serial.print("0");
    }

    Serial.print(atqa[i], HEX);

    if (i == 0) Serial.print(" ");
  }

  Serial.println();

  Serial.print("SAK: 0x");
  Serial.println(sak, HEX);

  Serial.print("Card Type: ");
  Serial.println(cardTypeName(sak));

  String uidHex = formatUIDHex(uid, uidLength);

  Serial.print("UID (API): ");
  Serial.println(uidHex);

  if (apiIsEnrollMode()) {
    Serial.println("[ENROLL] Mengirim UID kartu ke server...");
    Serial.println("================================");

    if (apiSubmitEnrollCard(uidHex)) {
      buzzerEnrollCaptured();
    } else {
      buzzerError();
    }

    haltCard();
    delay(500);
    return;
  }

  bool granted = apiIsCardAuthorized(uidHex);

  if (granted) {
    uint16_t unlockSec = apiGetUnlockSeconds();
    Serial.print("[AKSES] DIIZINKAN (buka ");
    Serial.print(unlockSec);
    Serial.println(" detik).");
    Serial.println("================================");

    unlockDoor(unlockSec);
    buzzerSuccess();
  } else {
    Serial.println("[AKSES] DITOLAK (kartu tidak terdaftar / tidak aktif).");
    Serial.println("================================");

    buzzerError();
  }

  // Kirim log akses ke REST API (atau antrekan jika sedang offline)
  apiRecordAccess(uidHex, granted);

  // Halt card
  haltCard();

  delay(300);
}
