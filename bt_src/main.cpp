// Bluetooth audio bridge for a classic ESP32 (DevKit / Freenove car board).
// Receives I2S audio from the T-HMI and sends it to Bluetooth headphones (A2DP).
// Clock drift between the two boards is absorbed by a ring buffer that drops or repeats
// one frame at a time when it gets too full or too empty, so there is no stutter.
#include <Arduino.h>
#include "BluetoothA2DPSource.h"
#include "driver/i2s.h"
#include "name.h"

// Wire T-HMI -> this board:  BCLK->26   LRC->25   DOUT->22   GND->GND
#define I2S_BCK 26
#define I2S_WS 25
#define I2S_DIN 22

#define RING 8192            // frames (~185 ms at 44.1 kHz), must be power of 2
#define PRIME 3000           // start sending after this many frames are buffered
#define HIGH_MARK 5200       // too full  -> drop a frame
#define LOW_MARK 1200        // too empty -> repeat a frame

static uint32_t ring[RING];  // one frame = left + right int16 packed
static volatile uint32_t head = 0, tail = 0;
static bool primed = false;
BluetoothA2DPSource a2dp;

static inline uint32_t level() { return head - tail; }

void readerTask(void *) {
  static uint32_t tmp[256];
  for (;;) {
    size_t got = 0;
    i2s_read(I2S_NUM_0, tmp, sizeof tmp, &got, 50 / portTICK_PERIOD_MS);
    uint32_t n = got / 4;
    for (uint32_t i = 0; i < n; i++) {
      if (level() >= RING - 1) break;           // full: drop newest
      ring[head & (RING - 1)] = tmp[i];
      __sync_synchronize();
      head = head + 1;
    }
  }
}

int32_t getFrames(Frame *frames, int32_t count) {
  uint32_t lv = level();
  if (!primed) { if (lv >= PRIME) primed = true; }
  else if (lv < (uint32_t)count) primed = false;   // underrun: rebuffer
  if (!primed) { memset(frames, 0, count * 4); return count; }

  if (lv > HIGH_MARK) tail = tail + 1;             // drift: skip one frame
  static uint32_t last = 0;
  int32_t i = 0;
  if (lv < LOW_MARK) { memcpy(&frames[i++], &last, 4); }   // drift: repeat one frame
  for (; i < count; i++) {
    last = ring[tail & (RING - 1)];
    memcpy(&frames[i], &last, 4);
    __sync_synchronize();
    tail = tail + 1;
  }
  return count;
}

void setup() {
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
  a2dp.set_data_callback_in_frames(getFrames);
  a2dp.start(HEADPHONE_NAME);
}

void loop() { delay(1000); }
