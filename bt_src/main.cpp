// Bluetooth audio bridge for a classic ESP32 (DevKit / Freenove car board).
// Receives I2S audio from the T-HMI, sends it to Bluetooth headphones (A2DP).
// The T-HMI's Bluetooth screen talks to this board over a 2-wire serial link:
//   T-HMI -> bridge: PING, SCAN-less FORGET, SET:<name>, VOL:<0-100>
//   bridge -> T-HMI: ST:<scanning|connecting|connected>:<name>, DEV:<name>
// Clock drift between the two boards is absorbed by a ring buffer (drops/repeats one frame).
#include <Arduino.h>
#include <Preferences.h>
#include "BluetoothA2DPSource.h"
#include "driver/i2s.h"
#include "name.h"

// Wire T-HMI -> this board:
//   audio:  T-HMI BCLK -> 26, LRC -> 25, DATA -> 22
//   serial: T-HMI TX -> 18 (bridge RX), T-HMI RX <- 19 (bridge TX)
//   plus GND <-> GND
#define I2S_BCK 26
#define I2S_WS 25
#define I2S_DIN 22
#define UART_RX 18
#define UART_TX 19

#define RING 8192
#define PRIME 3000
#define HIGH_MARK 5200
#define LOW_MARK 1200

static uint32_t ring[RING];
static volatile uint32_t head = 0, tail = 0;
static bool primed = false;
BluetoothA2DPSource a2dp;
Preferences prefs;
String savedName;
volatile uint32_t lastUart = 0;   // last time the T-HMI said something
volatile bool uartSeen = false;
static inline uint32_t level() { return head - tail; }

void readerTask(void *) {
  static uint32_t tmp[256];
  for (;;) {
    size_t got = 0;
    i2s_read(I2S_NUM_0, tmp, sizeof tmp, &got, 50 / portTICK_PERIOD_MS);
    uint32_t n = got / 4;
    for (uint32_t i = 0; i < n; i++) {
      if (level() >= RING - 1) break;
      ring[head & (RING - 1)] = tmp[i];
      __sync_synchronize();
      head = head + 1;
    }
  }
}

int32_t getFrames(Frame *frames, int32_t count) {
  uint32_t lv = level();
  if (!primed) { if (lv >= PRIME) primed = true; }
  else if (lv < (uint32_t)count) primed = false;
  if (!primed) { memset(frames, 0, count * 4); return count; }
  if (lv > HIGH_MARK) tail = tail + 1;
  static uint32_t last = 0;
  int32_t i = 0;
  if (lv < LOW_MARK) { memcpy(&frames[i++], &last, 4); }
  for (; i < count; i++) {
    last = ring[tail & (RING - 1)];
    memcpy(&frames[i], &last, 4);
    __sync_synchronize();
    tail = tail + 1;
  }
  return count;
}

// called for every device found while searching; true = connect to it
bool onFound(const char *ssid, esp_bd_addr_t addr, int rssi) {
  if (!ssid || !ssid[0]) return false;
  Serial.printf("found: %s (%d dBm)\n", ssid, rssi);
  Serial2.print("DEV:"); Serial2.print(ssid); Serial2.print('\n');
  if (savedName.length()) return savedName == ssid;
  // Nothing chosen yet. If the T-HMI isn't talking to us (no serial wires), pair with the first headphones found.
  if (!uartSeen && millis() > 12000) {
    savedName = ssid; prefs.putString("bt", savedName);
    Serial.printf("auto-pairing with %s\n", ssid);
    return true;
  }
  return false;
}

void sendStatus() {
  const char *st = a2dp.is_connected() ? "connected" : (savedName.length() ? "connecting" : "scanning");
  Serial2.print("ST:"); Serial2.print(st); Serial2.print(':'); Serial2.print(savedName); Serial2.print('\n');
}

void handleLine(String l) {
  l.trim();
  uartSeen = true; lastUart = millis();
  if (l == "PING") sendStatus();
  else if (l == "FORGET") { prefs.putString("bt", ""); delay(100); ESP.restart(); }
  else if (l.startsWith("SET:")) { prefs.putString("bt", l.substring(4)); delay(100); ESP.restart(); }
  else if (l.startsWith("VOL:")) { int v = constrain(l.substring(4).toInt(), 0, 100); a2dp.set_volume(v * 127 / 100); }
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(115200, SERIAL_8N1, UART_RX, UART_TX);
  prefs.begin("bridge", false);
  savedName = prefs.getString("bt", HEADPHONE_NAME);
  if (savedName == "MyHeadphones") savedName = prefs.getString("bt", "");   // placeholder = not configured

  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_SLAVE | I2S_MODE_RX);
  cfg.sample_rate = 44100;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = 256;
  i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);
  i2s_pin_config_t pins = {};
  pins.mck_io_num = I2S_PIN_NO_CHANGE;
  pins.bck_io_num = I2S_BCK;
  pins.ws_io_num = I2S_WS;
  pins.data_out_num = I2S_PIN_NO_CHANGE;
  pins.data_in_num = I2S_DIN;
  i2s_set_pin(I2S_NUM_0, &pins);
  xTaskCreatePinnedToCore(readerTask, "i2sin", 4096, NULL, 5, NULL, 1);

  a2dp.set_auto_reconnect(true);
  a2dp.set_ssid_callback(onFound);
  a2dp.set_data_callback_in_frames(getFrames);
  a2dp.start("bridge");
  a2dp.set_volume(76);
  Serial.printf("bridge up, saved name: '%s'\n", savedName.c_str());
}

void loop() {
  static String line; static uint32_t lastLog = 0;
  if (millis() - lastLog > 5000) { lastLog = millis(); Serial.printf("connected=%d name='%s' uart=%d buffer=%u\n", a2dp.is_connected(), savedName.c_str(), uartSeen, (unsigned)level()); }
  while (Serial2.available()) {
    char c = Serial2.read();
    if (c == '\n') { handleLine(line); line = ""; } else if (line.length() < 80) line += c;
  }
  delay(5);
}
