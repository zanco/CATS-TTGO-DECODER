/*
  CATS_RX_T3.ino  -  CATS receiver for the LilyGO T3 V1.6.1 (433 MHz, SX1278)
  PE2BZ, November 2026

  The SX1278 runs in FSK mode with the CATS physical layer:
    2-FSK, 9600 bit/s, 4.8 kHz deviation, preamble 0x55 x4,
    sync word AB CD EF 12, then a 2-byte little-endian length L and L bytes.
  The L bytes are decoded with libCATS (deinterleave, LDPC, dewhiten, CRC, whiskers).

  Received packets are uploaded to FELINET (https://felinet.cats.radio) over
  WiFi, by a separate task on the other CPU core, so reception continues
  during an upload.

  Needs the "libCATS" Arduino library (Arduino port, in the same zip) and, if
  USE_OLED is 1, Adafruit SSD1306 + Adafruit GFX (Library Manager).
  Board: "ESP32 Dev Module" (or "TTGO LoRa32-OLED"), ESP32 core 3.x,
  Serial Monitor 115200 baud.
*/

#include <SPI.h>
#include "cats_rx.h"

// ------------------------------------------------------------ user settings
#define CATS_FREQ_HZ     430500000UL   // CATS default frequency
#define FREQ_OFFSET_HZ   0             // add your TTGO's crystal offset here (Hz)
#define RXBW_REG         0x14          // 0x14 = 20.8 kHz, 0x0C = 25 kHz, 0x05 = 15.6 kHz (single-sided)
#define AFCBW_REG        0x0B          // 0x0B = 50 kHz AFC bandwidth
#define USE_OLED         1             // 0 = serial output only
#define DUMP_RAW_ON_FAIL 1             // print raw bytes when decoding fails

// WiFi + FELINET upload
#define FELINET_UPLOAD   1             // 0 = receive only, no WiFi
#define WIFI_SSID        "your-network-name"
#define WIFI_PASS        "your-wifi-password"
#define FELINET_HOST     "felinet.cats.radio"
#define FELINET_PORT     443

// ------------------------------------------------------------ T3 V1.6.1 pins
#define LORA_SCK   5
#define LORA_MISO  19
#define LORA_MOSI  27
#define LORA_CS    18
#define LORA_RST   23
#define LED_PIN    25
#define OLED_SDA   21
#define OLED_SCL   22

#if USE_OLED
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
Adafruit_SSD1306 oled(128, 64, &Wire, -1);
#endif

extern "C" int cats_ldpc_corrected;

#if FELINET_UPLOAD
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include "felinet.h"

struct UpItem { size_t len; uint8_t data[]; };
static QueueHandle_t upQueue;
static uint8_t felinetUuid[16];
static volatile uint32_t nUpOk = 0, nUpFail = 0;

static void loadOrMakeUuid() {
  Preferences pr;
  pr.begin("cats", false);
  if (pr.getBytes("uuid", felinetUuid, 16) != 16) {
    for (int i = 0; i < 16; i += 4) {
      uint32_t r = esp_random();
      memcpy(felinetUuid + i, &r, 4);
    }
    felinetUuid[6] = (felinetUuid[6] & 0x0F) | 0x40;   // UUID version 4
    felinetUuid[8] = (felinetUuid[8] & 0x3F) | 0x80;   // variant
    pr.putBytes("uuid", felinetUuid, 16);
  }
  pr.end();
  Serial.print("FELINET uuid ");
  for (int i = 0; i < 16; i++) Serial.printf("%02x", felinetUuid[i]);
  Serial.println();
}

static void uploadTask(void*) {
  static const char* alpn[] = { "h2", nullptr };
  for (;;) {
    UpItem* it = nullptr;
    if (xQueueReceive(upQueue, &it, portMAX_DELAY) != pdTRUE || !it) continue;

    if (WiFi.status() != WL_CONNECTED) {
      WiFi.reconnect();
      uint32_t t = millis();
      while (WiFi.status() != WL_CONNECTED && millis() - t < 10000) delay(200);
    }
    char msg[80] = "WiFi not connected";
    bool ok = false;
    if (WiFi.status() == WL_CONNECTED) {
      WiFiClientSecure cl;
      cl.setInsecure();                  // no certificate check (see README)
      cl.setAlpnProtocols(alpn);         // ask for HTTP/2
      cl.setTimeout(10);
      if (cl.connect(FELINET_HOST, FELINET_PORT)) {
        ok = felinet_push(cl, FELINET_HOST, it->data, it->len, felinetUuid, msg, sizeof msg);
        cl.stop();
      } else {
        snprintf(msg, sizeof msg, "TLS connect to %s failed", FELINET_HOST);
      }
    }
    if (ok) nUpOk++; else nUpFail++;
    Serial.printf("  FELINET upload (%u bytes): %s\n", (unsigned)it->len, msg);
    free(it);
  }
}

static void queueUpload(const uint8_t* semi, size_t len) {
  UpItem* it = (UpItem*)malloc(sizeof(UpItem) + len);
  if (!it) return;
  it->len = len;
  memcpy(it->data, semi, len);
  if (xQueueSend(upQueue, &it, 0) != pdTRUE) free(it);   // queue full: drop
}
#endif

// ------------------------------------------------------------ SX1278 registers (FSK)
#define REG_FIFO           0x00
#define REG_OPMODE         0x01
#define REG_BITRATE_MSB    0x02
#define REG_BITRATE_LSB    0x03
#define REG_FDEV_MSB       0x04
#define REG_FDEV_LSB       0x05
#define REG_FRF_MSB        0x06
#define REG_FRF_MID        0x07
#define REG_FRF_LSB        0x08
#define REG_LNA            0x0C
#define REG_RXCONFIG       0x0D
#define REG_RSSICONFIG     0x0E
#define REG_RSSIVALUE      0x11
#define REG_RXBW           0x12
#define REG_AFCBW          0x13
#define REG_AFCFEI         0x1A
#define REG_AFC_MSB        0x1B
#define REG_AFC_LSB        0x1C
#define REG_PREAMBLEDETECT 0x1F
#define REG_SYNCCONFIG     0x27
#define REG_SYNCVALUE1     0x28
#define REG_PACKETCONFIG1  0x30
#define REG_PACKETCONFIG2  0x31
#define REG_PAYLOADLENGTH  0x32
#define REG_FIFOTHRESH     0x35
#define REG_IRQFLAGS1      0x3E
#define REG_IRQFLAGS2      0x3F
#define REG_VERSION        0x42
#define REG_BITRATEFRAC    0x5D

#define MODE_SLEEP  0x08   // FSK, LowFrequencyModeOn, sleep
#define MODE_STDBY  0x09
#define MODE_RX     0x0D

#define FXOSC  32000000.0
#define FSTEP  (FXOSC / 524288.0)   // 61.035 Hz

SPISettings spiSet(8000000, MSBFIRST, SPI_MODE0);

static uint8_t rd(uint8_t a) {
  SPI.beginTransaction(spiSet);
  digitalWrite(LORA_CS, LOW);
  SPI.transfer(a & 0x7F);
  uint8_t v = SPI.transfer(0);
  digitalWrite(LORA_CS, HIGH);
  SPI.endTransaction();
  return v;
}

static void wr(uint8_t a, uint8_t v) {
  SPI.beginTransaction(spiSet);
  digitalWrite(LORA_CS, LOW);
  SPI.transfer(a | 0x80);
  SPI.transfer(v);
  digitalWrite(LORA_CS, HIGH);
  SPI.endTransaction();
}

static void setMode(uint8_t m) {
  wr(REG_OPMODE, m);
  uint32_t t = millis();
  while (!(rd(REG_IRQFLAGS1) & 0x80) && millis() - t < 10) { }   // ModeReady
}

static void restartRx() {
  setMode(MODE_STDBY);
  wr(REG_IRQFLAGS2, 0x10);          // writing FifoOverrun clears the FIFO
  setMode(MODE_RX);
}

static bool radioInit() {
  pinMode(LORA_CS, OUTPUT);
  digitalWrite(LORA_CS, HIGH);
  pinMode(LORA_RST, OUTPUT);
  digitalWrite(LORA_RST, LOW);  delay(10);
  digitalWrite(LORA_RST, HIGH); delay(10);
  SPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_CS);

  uint8_t ver = rd(REG_VERSION);
  Serial.printf("SX127x version 0x%02X\n", ver);
  if (ver != 0x12) return false;

  wr(REG_OPMODE, 0x00);  delay(5);   // sleep (needed before leaving LoRa mode)
  wr(REG_OPMODE, MODE_SLEEP); delay(5);

  // 9600 bit/s: 32 MHz / 9600 = 3333.33 -> 3333 + 5/16
  wr(REG_BITRATE_MSB, 0x0D);
  wr(REG_BITRATE_LSB, 0x05);
  wr(REG_BITRATEFRAC, 0x05);

  // deviation 4.8 kHz / 61.035 Hz = 78.6 -> 79
  wr(REG_FDEV_MSB, 0x00);
  wr(REG_FDEV_LSB, 79);

  uint32_t frf = (uint32_t)(((double)CATS_FREQ_HZ + FREQ_OFFSET_HZ) / FSTEP + 0.5);
  wr(REG_FRF_MSB, frf >> 16);
  wr(REG_FRF_MID, frf >> 8);
  wr(REG_FRF_LSB, frf);

  wr(REG_LNA, 0x20);                // max LNA gain (AGC overrides), no LF boost
  wr(REG_RXCONFIG, 0x1E);           // AFC auto, AGC auto, RX trigger on preamble detect
  wr(REG_RSSICONFIG, 0x02);         // RSSI smoothing 8 samples
  wr(REG_RXBW, RXBW_REG);
  wr(REG_AFCBW, AFCBW_REG);
  wr(REG_AFCFEI, 0x01);             // AfcAutoClearOn
  wr(REG_PREAMBLEDETECT, 0xAA);     // detector on, 2 bytes, tolerance 10

  wr(REG_SYNCCONFIG, 0x13);         // no auto restart, sync on, 4 bytes
  wr(REG_SYNCVALUE1 + 0, 0xAB);
  wr(REG_SYNCVALUE1 + 1, 0xCD);
  wr(REG_SYNCVALUE1 + 2, 0xEF);
  wr(REG_SYNCVALUE1 + 3, 0x12);

  wr(REG_PACKETCONFIG1, 0x00);      // fixed format, no DC-free, no CRC (CATS has its own)
  wr(REG_PACKETCONFIG2, 0x40);      // packet mode
  wr(REG_PAYLOADLENGTH, 0x00);      // fixed + length 0 = unlimited length mode
  wr(REG_FIFOTHRESH, 0x1F);

  setMode(MODE_STDBY);
  restartRx();
  return true;
}

// ------------------------------------------------------------ reception
static uint8_t pkt[8200];
static char    text[1200];
static uint32_t nGood = 0, nBad = 0;

static bool readByte(uint8_t* b, uint32_t timeoutMs) {
  uint32_t t = millis();
  while (rd(REG_IRQFLAGS2) & 0x40) {            // FifoEmpty
    if (millis() - t > timeoutMs) return false;
  }
  *b = rd(REG_FIFO);
  return true;
}

static void show(const char* l1, const char* l2, const char* l3, const char* l4) {
#if USE_OLED
  oled.clearDisplay();
  oled.setCursor(0, 0);  oled.println(l1);
  oled.setCursor(0, 16); oled.println(l2);
  oled.setCursor(0, 32); oled.println(l3);
  oled.setCursor(0, 48); oled.println(l4);
  oled.display();
#endif
}

void setup() {
  Serial.begin(115200);
  delay(300);
  pinMode(LED_PIN, OUTPUT);
  Serial.println("\nCATS receiver - LilyGO T3 V1.6.1 / SX1278");
#if USE_OLED
  Wire.begin(OLED_SDA, OLED_SCL);
  if (oled.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    oled.setTextColor(SSD1306_WHITE);
    oled.setTextSize(1);
  }
#endif
#if FELINET_UPLOAD
  loadOrMakeUuid();
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("WiFi: connecting to %s ...\n", WIFI_SSID);
  uint32_t tw = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - tw < 15000) delay(250);
  if (WiFi.status() == WL_CONNECTED)
    Serial.printf("WiFi: connected, IP %s\n", WiFi.localIP().toString().c_str());
  else
    Serial.println("WiFi: not connected yet (will retry on upload)");
  upQueue = xQueueCreate(8, sizeof(UpItem*));
  xTaskCreatePinnedToCore(uploadTask, "felinet", 12288, nullptr, 1, nullptr, 0);
#endif

  if (!radioInit()) {
    Serial.println("SX1278 not found - check board/pins");
    show("CATS RX", "SX1278 not found", "", "");
    while (true) delay(1000);
  }
  Serial.printf("Listening on %.4f MHz (offset %d Hz)\n",
                CATS_FREQ_HZ / 1e6, (int)FREQ_OFFSET_HZ);
  char f[24];
  snprintf(f, sizeof f, "%.3f MHz", CATS_FREQ_HZ / 1e6);
  show("CATS RX  PE2BZ", f, "waiting...", "");
}

void loop() {
  if (!(rd(REG_IRQFLAGS1) & 0x01)) return;      // wait for SyncAddressMatch

  uint32_t t0 = millis();
  float rssi = -rd(REG_RSSIVALUE) / 2.0f;
  int16_t afcRaw = (int16_t)((rd(REG_AFC_MSB) << 8) | rd(REG_AFC_LSB));
  int afcHz = (int)(afcRaw * FSTEP);

  uint8_t lo, hi;
  if (!readByte(&lo, 50) || !readByte(&hi, 50)) { restartRx(); return; }
  uint16_t L = lo | (hi << 8);
  if (L < 18 || L > 8191) {                     // not a plausible CATS length
    restartRx();
    return;
  }

  // read L bytes while they come in; keep this loop free of slow work
  uint16_t got = 0;
  while (got < L) {
    if (!readByte(&pkt[got], 60)) break;
    got++;
  }
  restartRx();                                  // listen again before decoding
  digitalWrite(LED_PIN, HIGH);

  Serial.printf("\n[%lu s] sync  L=%u  got=%u  RSSI %.1f dBm  AFC %+d Hz\n",
                millis() / 1000, L, got, rssi, afcHz);
  if (got < L) {
    Serial.println("  packet truncated (signal lost)");
    nBad++;
    digitalWrite(LED_PIN, LOW);
    return;
  }

  int parityErr = -1;
  size_t semiLen = 0;
  int ok = cats_rx_decode(pkt, L, text, sizeof text, &parityErr, &semiLen);
  if (ok) {
    nGood++;
    Serial.printf("  OK  (parity bits wrong %d, data bits corrected %d)\n  %s\n",
                  parityErr, cats_ldpc_corrected, text);
#if FELINET_UPLOAD
    queueUpload(pkt, semiLen);
#endif
  } else {
    nBad++;
    Serial.printf("  FAIL: %s\n", text);
#if DUMP_RAW_ON_FAIL
    // note: pkt[] was partly modified by the decoder (deinterleaved)
    Serial.print("  (decoder-modified bytes) ");
    for (uint16_t i = 0; i < L && i < 64; i++) Serial.printf("%02X", pkt[i]);
    Serial.println(L > 64 ? "..." : "");
#endif
  }

  // OLED: first line of the summary is the callsign
  char l1[32], l3[32], l4[32];
  snprintf(l1, sizeof l1, "%s", ok ? strtok(text, "\n") : "decode FAIL");
  snprintf(l3, sizeof l3, "%.1fdBm AFC%+dHz", rssi, afcHz);
#if FELINET_UPLOAD
  snprintf(l4, sizeof l4, "ok%lu bad%lu up%lu/%lu", (unsigned long)nGood, (unsigned long)nBad,
           (unsigned long)nUpOk, (unsigned long)(nUpOk + nUpFail));
#else
  snprintf(l4, sizeof l4, "ok %lu  bad %lu", (unsigned long)nGood, (unsigned long)nBad);
#endif
  char l2[32] = "";
  if (ok) {
    char* g = strtok(NULL, "\n");               // "  GPS lat lon  alt ..." if present
    if (g && strstr(g, "GPS")) {
      const char* a = strstr(g, "alt");
      snprintf(l2, sizeof l2, "%s", a ? a : g);
    }
  }
  show(l1, l2, l3, l4);
  Serial.printf("  (%lu ms)\n", millis() - t0);
  digitalWrite(LED_PIN, LOW);
}
