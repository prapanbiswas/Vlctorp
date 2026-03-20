/*
 * VLC TOTP Transmitter — ESP32
 * ============================
 * Transmits a 6-digit TOTP code via the onboard blue LED (GPIO 2)
 * using Visible Light Communication (VLC) at 10 bps.
 *
 * Protocol:
 *   Preamble : LED ON 3s → OFF 1s
 *   Payload  : 3× [magic | totp_hi | totp_mid | totp_lo | CRC-8]
 *              encoded as Hamming(7,4) FEC → Manchester at 10 bps
 *
 * Touch GPIO 4 to trigger a transmission.
 *
 * Required libraries (Arduino Library Manager):
 *   - "TOTP library" by Luca Dentella
 *   - "sha1"         by Luca Dentella  (auto-installed with TOTP)
 *
 * Board: ESP32 Dev Module  |  Partition: Default
 */

#include <WiFi.h>
#include <time.h>
#include <TOTP.h>

// ─── USER CONFIGURATION ──────────────────────────────────────────────────────

const char* WIFI_SSID     = "YOUR_SSID";
const char* WIFI_PASSWORD = "YOUR_PASSWORD";

// Paste the byte array from the TOTP Key Generator tool here:
const uint8_t hmacKey[] = {
  0x2B, 0x7E, 0x15, 0x16, 0x28, 0xAE, 0xD2, 0xA6,
  0xAB, 0xF7, 0x15, 0x88, 0x09, 0xCF, 0x4F, 0x3C,
  0x76, 0x2E, 0x71, 0x60
};
const size_t hmacKeyLen = sizeof(hmacKey);

const long  TZ_OFFSET_SEC = 21600;   // UTC+6 (Asia/Dhaka). Change as needed.
const int   TOUCH_PIN     = 4;
const int   LED_PIN       = 2;
const int   TOUCH_THR     = 35;      // lower = more sensitive

// ─── PROTOCOL CONSTANTS ───────────────────────────────────────────────────────

#define BIT_RATE_HZ         10
#define HALF_PERIOD_MS      (1000 / BIT_RATE_HZ / 2)   // 50 ms
#define FEC_BITS_PER_PACKET 70                           // 10 nibbles × 7 bits
#define PACKET_REPEATS      3
#define INTER_PACKET_MS     600
#define PREAMBLE_ON_MS      3000
#define PREAMBLE_OFF_MS     1000
#define TOTP_WINDOW_WARN    20   // warn if < 20s left in TOTP window

// ─── CRC-8 (Dallas/Maxim, poly 0x31) ─────────────────────────────────────────

static uint8_t crc8(const uint8_t* data, size_t len) {
  uint8_t crc = 0xFF;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int b = 0; b < 8; b++)
      crc = (crc & 0x80) ? ((crc << 1) ^ 0x31) : (crc << 1);
  }
  return crc;
}

// ─── HAMMING(7,4) ENCODE ──────────────────────────────────────────────────────
// Codeword layout (bit 6 = MSB): p1 p2 d1 p4 d2 d3 d4
// d1=MSB of nibble, d4=LSB

static uint8_t hammingEncode(uint8_t nibble) {
  uint8_t d1=(nibble>>3)&1, d2=(nibble>>2)&1, d3=(nibble>>1)&1, d4=nibble&1;
  uint8_t p1=d1^d2^d4, p2=d1^d3^d4, p4=d2^d3^d4;
  return (p1<<6)|(p2<<5)|(d1<<4)|(p4<<3)|(d2<<2)|(d3<<1)|d4;
}

// ─── MANCHESTER ENCODE & TRANSMIT ─────────────────────────────────────────────
// Bit 0 → HIGH then LOW  (falling edge at midpoint)
// Bit 1 → LOW  then HIGH (rising edge at midpoint)

static void txBit(bool bitVal) {
  if (bitVal) {
    digitalWrite(LED_PIN, LOW);  delay(HALF_PERIOD_MS);
    digitalWrite(LED_PIN, HIGH); delay(HALF_PERIOD_MS);
  } else {
    digitalWrite(LED_PIN, HIGH); delay(HALF_PERIOD_MS);
    digitalWrite(LED_PIN, LOW);  delay(HALF_PERIOD_MS);
  }
}

// ─── TRANSMIT ONE PACKET ──────────────────────────────────────────────────────

static void txPacket(uint32_t totpVal) {
  // Build 5-byte payload
  uint8_t payload[5];
  payload[0] = 0xA5;                      // magic
  payload[1] = (totpVal >> 16) & 0xFF;
  payload[2] = (totpVal >>  8) & 0xFF;
  payload[3] =  totpVal        & 0xFF;
  payload[4] = crc8(payload, 4);          // CRC

  // Encode each nibble as Hamming(7,4) and transmit via Manchester
  for (int byteIdx = 0; byteIdx < 5; byteIdx++) {
    for (int shift = 4; shift >= 0; shift -= 4) {
      uint8_t nibble = (payload[byteIdx] >> shift) & 0x0F;
      uint8_t codeword = hammingEncode(nibble);
      for (int bitPos = 6; bitPos >= 0; bitPos--) {
        txBit((codeword >> bitPos) & 1);
      }
    }
  }
}

// ─── SETUP ────────────────────────────────────────────────────────────────────

void setup() {
  Serial.begin(115200);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);

  // Connect to Wi-Fi for NTP time sync
  Serial.printf("Connecting to %s", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries++ < 40) {
    delay(500); Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    configTime(TZ_OFFSET_SEC, 0, "pool.ntp.org", "time.google.com");
    Serial.println("Syncing NTP...");
    time_t now = 0;
    int wait = 0;
    while (now < 1000000000L && wait++ < 20) { time(&now); delay(500); }
    Serial.printf("Local time: %s", ctime(&now));
  } else {
    Serial.println("Wi-Fi failed — time may be wrong");
  }

  // Go fully offline — radio silence
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  btStop();
  Serial.println("Radio OFF. Touch GPIO4 to transmit.");
}

// ─── LOOP ─────────────────────────────────────────────────────────────────────

void loop() {
  // Wait for capacitive touch
  if (touchRead(TOUCH_PIN) >= TOUCH_THR) {
    delay(20);
    return;
  }

  // Debounce
  delay(50);
  if (touchRead(TOUCH_PIN) >= TOUCH_THR) return;

  // Get TOTP (subtract TZ offset to get UTC epoch)
  time_t now;
  time(&now);
  uint32_t utcEpoch = (uint32_t)(now - TZ_OFFSET_SEC);
  uint32_t windowRemaining = 30 - (utcEpoch % 30);

  TOTP totp((uint8_t*)hmacKey, hmacKeyLen);
  char* totpStr = totp.getCode(utcEpoch);
  uint32_t totpVal = atoi(totpStr);

  Serial.printf("TOTP: %06lu  (window: %us remaining)\n", totpVal, windowRemaining);

  if (windowRemaining < TOTP_WINDOW_WARN) {
    Serial.println("WARNING: Short window — transmission may span two TOTP periods");
  }

  // Preamble
  Serial.println("TX: Preamble...");
  digitalWrite(LED_PIN, HIGH); delay(PREAMBLE_ON_MS);
  digitalWrite(LED_PIN, LOW);  delay(PREAMBLE_OFF_MS);

  // 3 packet passes
  for (int p = 0; p < PACKET_REPEATS; p++) {
    Serial.printf("TX: Pass %d/%d\n", p+1, PACKET_REPEATS);
    txPacket(totpVal);
    if (p < PACKET_REPEATS - 1) {
      digitalWrite(LED_PIN, LOW);
      delay(INTER_PACKET_MS);
    }
  }

  digitalWrite(LED_PIN, LOW);
  Serial.println("TX: Done.\n");

  // Wait for finger lift
  while (touchRead(TOUCH_PIN) < TOUCH_THR) delay(20);
}
