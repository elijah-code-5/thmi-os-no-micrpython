// T-HMI OS: launcher, music, video, podcasts, files, notes, maps, games, Bluetooth settings.
// Standalone: runs from the SD card, no server needed.
#include <Arduino.h>
#include <SD_MMC.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <Preferences.h>
#include <vector>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <JPEGDEC.h>
#include "AudioFileSourceFS.h"
#include "AudioGeneratorMP3.h"
#include "AudioOutputI2S.h"

// ---- T-HMI pins (from LilyGO's official pin list) ----
#define PIN_PWR_EN 10
#define PIN_PWR_ON 14
#define PIN_SD_CLK 12
#define PIN_SD_CMD 11
#define PIN_SD_D0 13
#define T_SCLK 1
#define T_MOSI 3
#define T_MISO 4
#define T_CS 2
#define T_IRQ 9

// Header pins (GPIO 21 is the OK button, so not used). Change in /config.txt on the SD card.
int PIN_BCLK = 15, PIN_LRC = 16, PIN_DOUT = 17;   // I2S audio out -> bridge board
int PIN_UART_TX = 18, PIN_UART_RX = 44;           // control link to the bridge board

const int W = 240, H = 320;
TFT_eSPI tft;
TFT_eSprite fb(&tft);     // full-screen frame buffer: everything is drawn off-screen, then pushed (no flicker)
TFT_eSprite pad(&tft);    // notes canvas
Preferences prefs;

AudioGeneratorMP3 *mp3 = nullptr;
AudioFileSourceFS *src = nullptr;
AudioOutputI2S *out = nullptr;
float vol = 0.4;
String nowPlaying = "", statusMsg = "", wifiSsid, wifiPass;
bool sdOk = false;

// colours
static inline uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) { return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3); }
const uint16_t C_BG = 0x0861, C_BAR = 0x2A6F, C_TXT = 0xFFFF, C_DIM = 0x9CF3, C_LINE = 0x2104, C_ACC = 0x04DF;

enum Screen { HOME, LIST, NOTES, MAPS, GAMES, PINBALL, RUNNER, BT, INFO, CAL };
enum Kind { K_MUSIC, K_FILES, K_VIDEO, K_FEEDS, K_EPISODES };
Screen screen = HOME;
Kind kind = K_MUSIC;
bool dirty = true;
float pushUs = 0;
void startCal();

// ---------- touch: sampled at 250 Hz on its own core, smoothed, debounced ----------
#define SPI_SETTING SPISettings(2000000, MSBFIRST, SPI_MODE0)
static int16_t bestTwoAvg(int16_t x, int16_t y, int16_t z) {
  int16_t da = abs(x - y), db = abs(x - z), dc = abs(z - y);
  if (da <= db && da <= dc) return (x + y) >> 1;
  if (db <= da && db <= dc) return (x + z) >> 1;
  return (y + z) >> 1;
}
// Touch reading copied from the MicroPythonOS driver that works on this board:
// 3-byte reads (12-bit values), pressure check (Z1 + 4096 - Z2 >= 400), 5 samples averaged, shaky readings rejected,
// raw 10..4090 mapped straight to the screen.  X channel = command 0xD0, Y channel = command 0x90.
// calibration: screen = a * raw + b (defaults below are the straight mapping; the Info screen can recalibrate)
volatile float calAx = 240.0f / 4080.0f, calBx = -10.0f * 240.0f / 4080.0f, calAy = 320.0f / 4080.0f, calBy = -10.0f * 320.0f / 4080.0f;
volatile bool calSwap = false;
volatile int tMode = 0;   // bit0 = flip X, bit1 = flip Y, bit2 = swap X/Y   (cycled with the BOOT button)
volatile int tRawX = 0, tRawY = 0, tRawZ = 0;
static int rd12(uint8_t cmd) {
  uint8_t tx[3] = {cmd, 0, 0}, rx[3] = {0, 0, 0};
  SPI.transferBytes(tx, rx, 3);
  return (((int)rx[1] << 8) | rx[2]) >> 3;
}
bool readTouchRaw(int &rx, int &ry) {
  SPI.beginTransaction(SPISettings(1000000, MSBFIRST, SPI_MODE0));
  digitalWrite(T_CS, LOW);
  int z1 = rd12(0xB0), z2 = rd12(0xC0);
  int z = z1 + (4096 - z2);
  tRawZ = z;
  int px[5], py[5], n = 0;
  if (z >= 400) {
    uint32_t end = micros() + 5000;
    while (micros() < end && n < 5) {
      int x = rd12(0xD0); if (x < 10) continue;
      int y = rd12(0x90); if (y > 4090) continue;
      px[n] = x; py[n] = y; n++;
    }
  }
  digitalWrite(T_CS, HIGH);
  SPI.endTransaction();
  if (n == 0) return false;
  int mx = 0, my = 0;
  for (int i = 0; i < n; i++) { mx += px[i]; my += py[i]; }
  mx /= n; my /= n;
  long dev = 0;
  for (int i = 0; i < n; i++) dev += (long)(px[i] - mx) * (px[i] - mx) + (long)(py[i] - my) * (py[i] - my);
  if (dev / n >= 2500) return false;      // shaky = not a clean touch
  rx = mx; ry = my;
  return true;
}
volatile bool tDown = false;
volatile float tX = 0, tY = 0;
void touchTask(void *) {
  bool d = false; int missed = 0; float fx = 0, fy = 0;
  for (;;) {
    int rx, ry;
    if (readTouchRaw(rx, ry)) {
      missed = 0; tRawX = rx; tRawY = ry;
      float h = calSwap ? ry : rx, v = calSwap ? rx : ry;
      float x = constrain(calAx * h + calBx, 0.0f, 239.0f), y = constrain(calAy * v + calBy, 0.0f, 319.0f);
      int m = tMode;
      if (m & 4) { float nx = y / 319.0f * 239.0f, ny = x / 239.0f * 319.0f; x = nx; y = ny; }
      if (m & 1) x = 239 - x;
      if (m & 2) y = 319 - y;
      if (!d) { d = true; fx = x; fy = y; }
      else {
        float dist = fabsf(x - fx) + fabsf(y - fy);
        if (dist > 2.5f) { float a = dist > 10 ? 0.9f : 0.6f; fx += (x - fx) * a; fy += (y - fy) * a; }   // ignore tiny jitter, follow real movement quickly
      }
      tX = fx; tY = fy; tDown = true;
    } else if (d && ++missed >= 5) { d = false; tDown = false; }   // 20 ms of no contact = finger lifted (bridges flickery light taps)
    vTaskDelay(4 / portTICK_PERIOD_MS);
  }
}

// ---------- gestures (tap / drag / flick) ----------
bool isDown = false, tapped = false, dragging = false, justDown = false;
float pressX = 0, pressY = 0, curX = 0, curY = 0, tapX = 0, tapY = 0, dragDy = 0, dragDx = 0;
void pollInput() {
  static bool prev = false, fired = false; static float lx = 0, ly = 0; static uint32_t downMs = 0;
  static float hxs[16], hys[16]; static int hn = 0;
  bool d = tDown; float x = tX, y = tY;
  tapped = false; justDown = false; dragDy = 0; dragDx = 0;
  if (d && !prev) { pressX = x; pressY = y; dragging = false; justDown = true; lx = x; ly = y; downMs = millis(); fired = false; hn = 0; }
  if (d) {
    if (!dragging && (fabsf(y - pressY) > 14 || fabsf(x - pressX) > 14)) dragging = true;
    if (dragging) { dragDy = y - ly; dragDx = x - lx; }
    lx = x; ly = y; curX = x; curY = y;
    if (hn < 16) { hxs[hn] = x; hys[hn] = y; hn++; }
  }
  // tap position = average of the steady part of the contact (first and last samples are the noisiest)
  float ax = curX, ay = curY;
  if (hn > 0) {
    int a = hn >= 5 ? 1 : 0, b = hn >= 5 ? hn - 3 : hn - 1; float sx = 0, sy = 0;
    for (int i = a; i <= b; i++) { sx += hxs[i]; sy += hys[i]; }
    ax = sx / (b - a + 1); ay = sy / (b - a + 1);
  }
  // a finger that rests on a button for 0.4 s counts as a tap right away (no need to lift cleanly)
  if (d && !dragging && !fired && millis() - downMs > 400) { fired = true; tapped = true; tapX = ax; tapY = ay; }
  if (!d && prev && !dragging && !fired) { tapped = true; tapX = ax; tapY = ay; }
  if (d != prev) dirty = true;
  prev = d; isDown = d;
}
bool inside(float px, float py, int x, int y, int w, int h) { return px >= x && px < x + w && py >= y && py < y + h; }
bool held(int x, int y, int w, int h) { return isDown && !dragging && inside(pressX, pressY, x, y, w, h); }
bool tappedIn(int x, int y, int w, int h) { return tapped && inside(tapX, tapY, x, y, w, h); }

// ---------- drawing helpers (all into the frame buffer) ----------
void fbButton(int x, int y, int w, int h, const char *label, uint16_t col, bool pressed = false) {
  uint16_t c = pressed ? rgb(255, 255, 255) : col;
  fb.fillRoundRect(x, y, w, h, 8, c);
  fb.setTextColor(pressed ? TFT_BLACK : TFT_WHITE, c);
  fb.setTextDatum(MC_DATUM);
  fb.drawString(label, x + w / 2, y + h / 2, 2);
}
void fbHeader(const String &t) {
  fb.fillRect(0, 0, W, 28, C_BAR);
  fb.setTextColor(C_TXT, C_BAR); fb.setTextDatum(ML_DATUM);
  String s = t; if (s.length() > 28) s = s.substring(0, 27) + "~";
  fb.drawString(s, 8, 14, 2);
}
String shorten(const String &s, int n) { return s.length() > (unsigned)n ? s.substring(0, n - 1) + "~" : s; }

// ---------- config ----------
void loadConfig() {
  File f = SD_MMC.open("/config.txt");
  if (!f) return;
  while (f.available()) {
    String l = f.readStringUntil('\n'); l.trim();
    int e = l.indexOf('='); if (e < 0) continue;
    String k = l.substring(0, e), v = l.substring(e + 1);
    if (k == "bclk") PIN_BCLK = v.toInt();
    else if (k == "lrc") PIN_LRC = v.toInt();
    else if (k == "dout") PIN_DOUT = v.toInt();
    else if (k == "uart_tx") PIN_UART_TX = v.toInt();
    else if (k == "uart_rx") PIN_UART_RX = v.toInt();
    else if (k == "ssid") wifiSsid = v;
    else if (k == "pass") wifiPass = v;
    else if (k == "volume") vol = constrain(v.toFloat(), 0.0, 1.0);
  }
  f.close();
}

// ---------- audio (decoded on core 0 so video / games never stall it) ----------
SemaphoreHandle_t amx;
volatile bool trackEnded = false;
void audioTask(void *) {
  for (;;) {
    xSemaphoreTake(amx, portMAX_DELAY);
    if (mp3 && mp3->isRunning()) { if (!mp3->loop()) { mp3->stop(); trackEnded = true; } }
    xSemaphoreGive(amx);
    vTaskDelay(1);
  }
}
void stopAudio() {
  xSemaphoreTake(amx, portMAX_DELAY);
  if (mp3) { mp3->stop(); delete mp3; mp3 = nullptr; }
  if (src) { delete src; src = nullptr; }
  nowPlaying = "";
  xSemaphoreGive(amx);
}
void playFile(const String &path) {
  stopAudio();
  if (!out) { out = new AudioOutputI2S(); out->SetPinout(PIN_BCLK, PIN_LRC, PIN_DOUT); }
  out->SetGain(vol);
  src = new AudioFileSourceFS(SD_MMC, path.c_str());
  xSemaphoreTake(amx, portMAX_DELAY);
  mp3 = new AudioGeneratorMP3();
  bool ok = mp3->begin(src, out);
  xSemaphoreGive(amx);
  if (ok) nowPlaying = path.substring(path.lastIndexOf('/') + 1);
  else stopAudio();
}
void setVolume(float v) { vol = constrain(v, 0.0f, 1.0f); if (out) out->SetGain(vol); }

// ---------- Bluetooth bridge link (UART to the second ESP32) ----------
String btState = "", btName = "";
std::vector<String> btDevs;
uint32_t btLastMsg = 0, btLastPing = 0;
int btVol = 60;
void btSend(const String &s) { Serial1.print(s); Serial1.print('\n'); }
void btPoll() {
  static String line;
  while (Serial1.available()) {
    char c = Serial1.read();
    if (c == '\r') continue;
    if (c != '\n') { if (line.length() < 80) line += c; continue; }
    btLastMsg = millis(); dirty = true;
    if (line.startsWith("ST:")) {
      int a = line.indexOf(':', 3);
      btState = line.substring(3, a < 0 ? line.length() : a);
      btName = a < 0 ? "" : line.substring(a + 1);
    } else if (line.startsWith("DEV:")) {
      String n = line.substring(4);
      bool have = false; for (auto &d : btDevs) if (d == n) have = true;
      if (!have && btDevs.size() < 12) btDevs.push_back(n);
    }
    line = "";
  }
  if (millis() - btLastPing > 2500) { btLastPing = millis(); btSend("PING"); }
}
bool btLinked() { return btLastMsg && millis() - btLastMsg < 6000; }

// ---------- lists: smooth pixel scrolling with momentum ----------
std::vector<String> names, urls;
std::vector<bool> isDir;
String curDir = "/";
float scrollY = 0, scrollV = 0;
const int LISTY = 28, LISTH = 240, ROWH = 34;
void openEpisodes(int idx);
void downloadEpisode(int idx);
void playVideo(const String &path);

void loadDir(const String &path) {
  names.clear(); isDir.clear(); urls.clear(); scrollY = 0; scrollV = 0; curDir = path;
  if (path != "/") { names.push_back(".."); isDir.push_back(true); }
  File d = SD_MMC.open(path);
  if (!d || !d.isDirectory()) return;
  for (File f = d.openNextFile(); f && names.size() < 400; f = d.openNextFile()) {
    String n = f.name();
    if (n.startsWith(".")) continue;
    String l = n; l.toLowerCase();
    if (kind == K_MUSIC && !f.isDirectory() && !l.endsWith(".mp3")) continue;
    if (kind == K_VIDEO && !f.isDirectory() && !l.endsWith(".avi")) continue;
    names.push_back(n); isDir.push_back(f.isDirectory());
  }
}
void openList(Kind k, const String &dir) { kind = k; screen = LIST; statusMsg = ""; loadDir(dir); dirty = true; }

// ---------- Wi-Fi + podcasts ----------
bool wifiUp() {
  if (WiFi.status() == WL_CONNECTED) return true;
  if (!wifiSsid.length()) { statusMsg = "Add ssid= and pass= to config.txt"; return false; }
  WiFi.mode(WIFI_STA); WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  for (int i = 0; i < 30 && WiFi.status() != WL_CONNECTED; i++) delay(500);
  if (WiFi.status() != WL_CONNECTED) { statusMsg = "Wi-Fi failed"; return false; }
  return true;
}
WiFiClientSecure secureClient;
WiFiClient plainClient;
bool httpOpen(HTTPClient &http, const String &url) {
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  http.setTimeout(15000);
  http.setUserAgent("Mozilla/5.0 T-HMI");
  if (url.startsWith("https")) { secureClient.setInsecure(); if (!http.begin(secureClient, url)) return false; }
  else if (!http.begin(plainClient, url)) return false;
  return http.GET() == 200;
}
String xmlText(String t) { t.replace("<![CDATA[", ""); t.replace("]]>", ""); t.replace("&amp;", "&"); t.trim(); return t; }
void showBusy(const String &msg) {
  tft.fillRect(0, 268, W, 52, C_BG); tft.setTextColor(TFT_CYAN, C_BG); tft.setTextDatum(ML_DATUM);
  tft.drawString(shorten(msg, 30), 6, 294, 2);
}
void loadFeeds() {
  names.clear(); urls.clear(); isDir.clear(); scrollY = 0;
  if (!SD_MMC.exists("/podcasts.txt")) {
    File w = SD_MMC.open("/podcasts.txt", FILE_WRITE);
    if (w) { w.println("TWiT (audio)|https://feeds.twit.tv/twit.xml"); w.close(); }
  }
  File f = SD_MMC.open("/podcasts.txt");
  while (f && f.available()) {
    String l = f.readStringUntil('\n'); l.trim();
    int b = l.indexOf('|'); if (b < 0) continue;
    names.push_back(l.substring(0, b)); urls.push_back(l.substring(b + 1)); isDir.push_back(false);
  }
  if (f) f.close();
}
void openFeeds() { kind = K_FEEDS; screen = LIST; statusMsg = ""; loadFeeds(); dirty = true; }
void openEpisodes(int idx) {
  showBusy("Loading feed...");
  if (!wifiUp()) { dirty = true; return; }
  HTTPClient http;
  if (!httpOpen(http, urls[idx])) { statusMsg = "Feed download failed"; http.end(); dirty = true; return; }
  String xml; xml.reserve(130000);
  WiFiClient *st = http.getStreamPtr(); uint32_t t0 = millis();
  while ((http.connected() || st->available()) && xml.length() < 120000 && millis() - t0 < 20000) {
    while (st->available() && xml.length() < 120000) xml += (char)st->read();
    delay(1);
  }
  http.end();
  names.clear(); urls.clear(); isDir.clear(); scrollY = 0;
  int pos = 0;
  while (names.size() < 20) {
    int a = xml.indexOf("<item>", pos); if (a < 0) break;
    int b = xml.indexOf("</item>", a); if (b < 0) b = xml.length();
    String item = xml.substring(a, b); pos = b;
    int t1 = item.indexOf("<title>"), t2 = item.indexOf("</title>");
    int e = item.indexOf("<enclosure"); if (t1 < 0 || t2 < 0 || e < 0) continue;
    int u1 = item.indexOf("url=\"", e); if (u1 < 0) continue; u1 += 5;
    int u2 = item.indexOf("\"", u1);
    names.push_back(xmlText(item.substring(t1 + 7, t2))); urls.push_back(xmlText(item.substring(u1, u2))); isDir.push_back(false);
  }
  kind = K_EPISODES; statusMsg = names.empty() ? "No episodes found" : "Tap an episode to download";
  dirty = true;
}
void downloadEpisode(int idx) {
  String clean = "";
  for (char c : names[idx]) if (isalnum((unsigned char)c) || c == ' ' || c == '-') clean += c;
  clean = clean.substring(0, 40); clean.trim();
  String url = urls[idx]; String ext = url.indexOf(".mp4") > 0 ? ".mp4" : ".mp3";
  SD_MMC.mkdir("/music"); SD_MMC.mkdir("/music/podcasts");
  String path = "/music/podcasts/" + clean + ext;
  if (SD_MMC.exists(path)) { statusMsg = "Already downloaded"; dirty = true; return; }
  showBusy("Starting download...");
  HTTPClient http;
  if (!httpOpen(http, url)) { statusMsg = "Download failed"; http.end(); dirty = true; return; }
  int total = http.getSize(); File f = SD_MMC.open(path, FILE_WRITE);
  if (!f) { statusMsg = "Can't write file"; http.end(); dirty = true; return; }
  WiFiClient *st = http.getStreamPtr(); static uint8_t buf[4096]; int got = 0; uint32_t last = millis(), lastRx = millis();
  while ((http.connected() || st->available()) && (total < 0 || got < total)) {
    int n = st->readBytes(buf, min((int)sizeof buf, max(st->available(), 1)));
    if (n > 0) { f.write(buf, n); got += n; lastRx = millis(); }
    if (millis() - lastRx > 15000) break;
    if (millis() - last > 500) { last = millis(); showBusy(String(got / 1048576) + " MB" + (total > 0 ? " / " + String(total / 1048576) + " MB" : "")); }
  }
  f.close(); http.end();
  statusMsg = (total > 0 && got < total) ? "Incomplete, try again" : (ext == ".mp4" ? "Saved (mp4 can't play here)" : "Saved to Music > podcasts");
  dirty = true;
}

// ---------- video: MJPEG .avi (+ same-name .mp3 for sound) ----------
JPEGDEC jpg;
int jpgDraw(JPEGDRAW *d) { tft.pushImage(d->x, d->y, d->iWidth, d->iHeight, d->pPixels); return 1; }
void playVideo(const String &path) {
  File f = SD_MMC.open(path);
  if (!f) { dirty = true; return; }
  uint8_t hdr[8192]; int hn = f.read(hdr, sizeof hdr);
  uint32_t usPerFrame = 66666; int moviAt = -1;
  for (int i = 0; i < hn - 8; i++) {
    if (!memcmp(hdr + i, "avih", 4)) memcpy(&usPerFrame, hdr + i + 8, 4);
    if (!memcmp(hdr + i, "movi", 4)) { moviAt = i + 4; break; }
  }
  if (moviAt < 0 || usPerFrame == 0) { f.close(); statusMsg = "Not an MJPEG avi"; dirty = true; return; }
  uint8_t *vb = (uint8_t *)ps_malloc(120000);
  if (!vb) { f.close(); return; }
  String snd = path.substring(0, path.length() - 4) + ".mp3";
  if (SD_MMC.exists(snd)) playFile(snd);
  tft.setRotation(1); tft.fillScreen(TFT_BLACK); tft.setSwapBytes(false);
  f.seek(moviAt);
  uint32_t next = micros(); bool quit = false; uint32_t t0 = millis();
  while (f.available() && !quit) {
    uint8_t ch[8]; if (f.read(ch, 8) != 8) break;
    uint32_t sz; memcpy(&sz, ch + 4, 4);
    if (!memcmp(ch, "LIST", 4)) { f.seek(f.position() + 4); continue; }
    if (!memcmp(ch, "idx1", 4)) break;
    if (ch[2] == 'd' && ch[3] == 'c' && sz <= 120000) {
      f.read(vb, sz);
      if (jpg.openRAM(vb, sz, jpgDraw)) { jpg.setPixelType(RGB565_BIG_ENDIAN); jpg.decode((320 - jpg.getWidth()) / 2, (240 - jpg.getHeight()) / 2, 0); jpg.close(); }
      if (sz & 1) f.seek(f.position() + 1);
      next += usPerFrame;
      while ((int32_t)(next - micros()) > 0) delay(1);
      if (tDown && millis() - t0 > 800) quit = true;
    } else f.seek(f.position() + sz + (sz & 1));
  }
  f.close(); free(vb); stopAudio();
  tft.setRotation(0);
  while (tDown) delay(10);
  delay(150); dirty = true;
}

// ---------- screen: lists ----------
void listUpdateDraw() {
  int n = names.size();
  float maxScroll = max(0, n * ROWH - LISTH);
  if (dragging && isDown) { scrollY -= dragDy; scrollV = scrollV * 0.4f + (-dragDy) * 0.6f; }
  else if (!isDown) { scrollY += scrollV; scrollV *= 0.93f; if (fabsf(scrollV) < 0.25f) scrollV = 0; }
  if (scrollY < 0) { scrollY = 0; scrollV = 0; }
  if (scrollY > maxScroll) { scrollY = maxScroll; scrollV = 0; }
  if (scrollV != 0 || (dragging && isDown && dragDy != 0)) dirty = true;

  // taps
  if (tapped && tapY >= LISTY && tapY < LISTY + LISTH) {
    int idx = (int)((tapY - LISTY + scrollY) / ROWH);
    if (idx >= 0 && idx < n) {
      statusMsg = "";
      if (kind == K_FEEDS) openEpisodes(idx);
      else if (kind == K_EPISODES) downloadEpisode(idx);
      else {
        String full = (curDir == "/" ? "" : curDir) + "/" + names[idx];
        if (names[idx] == "..") { int p = curDir.lastIndexOf('/'); loadDir(p <= 0 ? "/" : curDir.substring(0, p)); }
        else if (isDir[idx]) loadDir(full);
        else if (kind == K_MUSIC) playFile(full);
        else if (kind == K_VIDEO) playVideo(full);
      }
    }
    dirty = true;
  }
  const int FY = LISTY + LISTH;
  if (tappedIn(3, FY + 18, 54, 30)) { stopAudio(); screen = HOME; dirty = true; return; }
  if (tappedIn(63, FY + 18, 54, 30)) { stopAudio(); dirty = true; }
  if (tappedIn(123, FY + 18, 54, 30)) { setVolume(vol - 0.1f); dirty = true; }
  if (tappedIn(183, FY + 18, 54, 30)) { setVolume(vol + 0.1f); dirty = true; }

  if (!dirty) return;
  fb.fillSprite(C_BG);
  int pressedIdx = (isDown && !dragging && pressY >= LISTY && pressY < LISTY + LISTH) ? (int)((pressY - LISTY + scrollY) / ROWH) : -1;
  fb.setTextDatum(ML_DATUM);
  for (int i = 0; i < n; i++) {
    float y = LISTY + i * ROWH - scrollY;
    if (y > FY || y + ROWH < LISTY) continue;
    if (i == pressedIdx) fb.fillRect(0, (int)y, W, ROWH, rgb(40, 70, 120));
    fb.fillRect(8, (int)y + 11, 10, 12, isDir[i] ? TFT_YELLOW : (kind == K_VIDEO ? TFT_MAGENTA : TFT_CYAN));
    fb.setTextColor(C_TXT, i == pressedIdx ? rgb(40, 70, 120) : C_BG);
    fb.drawString(shorten(names[i], 25), 26, (int)y + ROWH / 2, 2);
    fb.drawFastHLine(0, (int)y + ROWH - 1, W, C_LINE);
  }
  if (n == 0) { fb.setTextColor(C_DIM, C_BG); fb.drawString(sdOk ? "Nothing here" : "No SD card", 10, LISTY + 20, 2); }
  fb.fillRect(0, FY, W, H - FY, C_BG);
  String t = kind == K_MUSIC ? "Music" : kind == K_VIDEO ? "Videos" : kind == K_FEEDS ? "Podcasts" : kind == K_EPISODES ? "Episodes" : "Files";
  fbHeader(t + (kind == K_FILES || kind == K_MUSIC || kind == K_VIDEO ? "  " + curDir : ""));
  fb.setTextColor(statusMsg.length() ? TFT_CYAN : TFT_GREEN, C_BG); fb.setTextDatum(ML_DATUM);
  fb.drawString(statusMsg.length() ? shorten(statusMsg, 30) : (nowPlaying.length() ? "> " + shorten(nowPlaying, 27) : ""), 6, FY + 8, 2);
  fbButton(3, FY + 18, 54, 30, "Home", rgb(0, 110, 60), held(3, FY + 18, 54, 30));
  fbButton(63, FY + 18, 54, 30, "Stop", rgb(140, 30, 30), held(63, FY + 18, 54, 30));
  fbButton(123, FY + 18, 54, 30, "Vol-", rgb(70, 70, 90), held(123, FY + 18, 54, 30));
  fbButton(183, FY + 18, 54, 30, "Vol+", rgb(70, 70, 90), held(183, FY + 18, 54, 30));
  // scrollbar
  if (maxScroll > 0) { int bh = max(20, (int)(LISTH * LISTH / (float)(n * ROWH))); int by = LISTY + (int)((LISTH - bh) * scrollY / maxScroll); fb.fillRoundRect(W - 4, by, 3, bh, 1, C_DIM); }
}

// ---------- screen: notes (smoothed ink) ----------
const int PADH = 250;
float nlx = -1, nly = -1;
String noteMsg = "";
void saveNote() {
  SD_MMC.mkdir("/notes");
  int n = 1; char p[40];
  do { snprintf(p, sizeof p, "/notes/note%03d.bmp", n++); } while (SD_MMC.exists(p));
  File f = SD_MMC.open(p, FILE_WRITE);
  if (!f) { noteMsg = "Save failed"; return; }
  const int Wd = 240, Ht = PADH, rowB = Wd * 3; uint32_t size = 54 + rowB * Ht;
  uint8_t h[54] = {'B', 'M'};
  memcpy(h + 2, &size, 4); h[10] = 54; h[14] = 40;
  int32_t w = Wd, hh = Ht; memcpy(h + 18, &w, 4); memcpy(h + 22, &hh, 4); h[26] = 1; h[28] = 24;
  f.write(h, 54);
  static uint8_t row[240 * 3];
  uint16_t *px = (uint16_t *)pad.getPointer();
  for (int y = Ht - 1; y >= 0; y--) {
    for (int x = 0; x < Wd; x++) {
      uint16_t c = px[y * Wd + x]; c = (c >> 8) | (c << 8);
      row[x * 3] = (c & 31) << 3; row[x * 3 + 1] = ((c >> 5) & 63) << 2; row[x * 3 + 2] = (c >> 11) << 3;
    }
    f.write(row, rowB);
  }
  f.close(); noteMsg = String("Saved ") + (p + 7);
}
void openNotes() {
  if (!pad.created()) { pad.setColorDepth(16); pad.createSprite(W, PADH); }
  pad.fillSprite(TFT_WHITE); nlx = -1; noteMsg = ""; screen = NOTES; dirty = true;
}
void notesUpdateDraw() {
  if (isDown && curY < PADH) {
    if (nlx >= 0) { for (int o = -1; o <= 1; o++) pad.drawLine(nlx + o, nly, curX + o, curY, TFT_BLACK); }
    else pad.fillCircle(curX, curY, 1, TFT_BLACK);
    nlx = curX; nly = curY; dirty = true;
  } else nlx = -1;
  if (tappedIn(3, 258, 78, 34)) { pad.fillSprite(TFT_WHITE); noteMsg = ""; }
  if (tappedIn(81, 258, 78, 34)) { saveNote(); }
  if (tappedIn(159, 258, 78, 34)) { screen = HOME; dirty = true; return; }
  if (!dirty) return;
  pad.pushToSprite(&fb, 0, 0);
  fb.fillRect(0, PADH, W, H - PADH, C_BG);
  fbButton(3, 258, 78, 34, "Clear", rgb(70, 70, 90), held(3, 258, 78, 34));
  fbButton(81, 258, 78, 34, "Save", rgb(0, 110, 60), held(81, 258, 78, 34));
  fbButton(159, 258, 78, 34, "Home", rgb(140, 30, 30), held(159, 258, 78, 34));
  fb.setTextColor(TFT_GREEN, C_BG); fb.setTextDatum(ML_DATUM); fb.drawString(noteMsg, 6, 306, 2);
}

// ---------- screen: offline maps (slippy tiles /maps/z/x/y.jpg, 256x256 baseline JPEG) ----------
struct Tile { int z = -1, x = 0, y = 0; uint32_t used = 0; uint16_t *px = nullptr; };
Tile tiles[12];
JPEGDEC jpgT;
uint16_t *tileDst = nullptr;
int tileDraw(JPEGDRAW *d) {
  for (int j = 0; j < d->iHeight; j++) {
    int yy = d->y + j; if (yy < 0 || yy >= 256) continue;
    for (int i = 0; i < d->iWidth; i++) { int xx = d->x + i; if (xx >= 0 && xx < 256) tileDst[yy * 256 + xx] = d->pPixels[j * d->iWidth + i]; }
  }
  return 1;
}
int mapZ = 0; float mapCX = 0, mapCY = 0; bool mapReady = false, mapNone = false;
bool mapLoadedOne = false;
Tile *tileGet(int z, int x, int y) {
  for (auto &t : tiles) if (t.z == z && t.x == x && t.y == y) { t.used = millis(); return &t; }
  if (mapLoadedOne) return nullptr;     // decode at most one new tile per frame: keeps dragging smooth
  Tile *v = &tiles[0];
  for (auto &t : tiles) if (t.used < v->used) v = &t;
  if (!v->px) v->px = (uint16_t *)ps_malloc(256 * 256 * 2);
  if (!v->px) return nullptr;
  v->z = z; v->x = x; v->y = y; v->used = millis();
  memset(v->px, 0x30, 256 * 256 * 2);
  String p = "/maps/" + String(z) + "/" + String(x) + "/" + String(y) + ".jpg";
  File f = SD_MMC.open(p);
  if (f) {
    size_t sz = f.size(); uint8_t *buf = (uint8_t *)ps_malloc(sz);
    if (buf) {
      f.read(buf, sz); tileDst = v->px;
      if (jpgT.openRAM(buf, sz, tileDraw)) { jpgT.setPixelType(RGB565_LITTLE_ENDIAN); jpgT.decode(0, 0, 0); jpgT.close(); }
      free(buf);
    }
    f.close();
  }
  mapLoadedOne = true;
  return v;
}
bool mapZoomExists(int z) { return SD_MMC.exists("/maps/" + String(z)); }
void mapInit() {
  for (auto &t : tiles) t.z = -1;
  mapNone = true; mapReady = true;
  if (!SD_MMC.exists("/maps")) return;
  for (int z = 0; z <= 19; z++) {
    if (!mapZoomExists(z)) continue;
    int minX = 1 << 30, maxX = -1, minY = 1 << 30, maxY = -1;
    File d = SD_MMC.open("/maps/" + String(z));
    for (File xf = d.openNextFile(); xf; xf = d.openNextFile()) {
      if (!xf.isDirectory()) continue;
      int xv = String(xf.name()).toInt(); minX = min(minX, xv); maxX = max(maxX, xv);
      if (minY == (1 << 30)) {
        for (File yf = xf.openNextFile(); yf; yf = xf.openNextFile()) { int yv = String(yf.name()).toInt(); minY = min(minY, yv); maxY = max(maxY, yv); }
      }
    }
    if (maxX >= 0 && maxY >= 0) { mapZ = z; mapCX = (minX + maxX + 1) * 128.0f; mapCY = (minY + maxY + 1) * 128.0f; mapNone = false; return; }
  }
}
void mapsUpdateDraw() {
  if (!mapReady) mapInit();
  static float vx = 0, vy = 0;
  if (dragging && isDown) { mapCX -= dragDx; mapCY -= dragDy; vx = vx * 0.4f + (-dragDx) * 0.6f; vy = vy * 0.4f + (-dragDy) * 0.6f; }
  else if (!isDown) { mapCX += vx; mapCY += vy; vx *= 0.92f; vy *= 0.92f; if (fabsf(vx) < 0.25f) vx = 0; if (fabsf(vy) < 0.25f) vy = 0; }
  if (vx != 0 || vy != 0 || (dragging && isDown)) dirty = true;
  const int FY = 268;
  if (tappedIn(3, FY + 18, 54, 30)) { screen = HOME; dirty = true; return; }
  if (tappedIn(63, FY + 18, 54, 30) && mapZ > 0 && mapZoomExists(mapZ - 1)) { mapZ--; mapCX /= 2; mapCY /= 2; dirty = true; }
  if (tappedIn(123, FY + 18, 54, 30) && mapZoomExists(mapZ + 1)) { mapZ++; mapCX *= 2; mapCY *= 2; dirty = true; }
  if (!dirty) return;
  mapLoadedOne = false;
  bool missing = false;
  if (!mapNone) {
    int wx0 = (int)floorf(mapCX - 120), wy0 = (int)floorf(mapCY - 120);
    fb.setSwapBytes(true);
    fb.fillSprite(C_BG);
    for (int ty = wy0 >> 8; ty <= (wy0 + 239) >> 8; ty++)
      for (int tx = wx0 >> 8; tx <= (wx0 + 239) >> 8; tx++) {
        if (tx < 0 || ty < 0) continue;
        Tile *t = tileGet(mapZ, tx, ty);
        if (!t) { missing = true; continue; }
        fb.pushImage(tx * 256 - wx0, ty * 256 - wy0 + LISTY, 256, 256, t->px);
      }
    fb.setSwapBytes(false);
    if (missing) dirty = true;
  } else fb.fillSprite(C_BG);
  fb.fillRect(0, 0, W, 28, C_BAR); fb.fillRect(0, FY, W, H - FY, C_BG);
  fbHeader(String("Maps   zoom ") + mapZ);
  fb.setTextColor(C_DIM, C_BG); fb.setTextDatum(ML_DATUM);
  if (mapNone) {
    fb.setTextColor(C_TXT, C_BG); fb.setTextDatum(TL_DATUM);
    fb.drawString("No map found.", 10, 50, 2);
    fb.setTextColor(C_DIM, C_BG);
    fb.drawString("Put map tiles on the SD card:", 10, 80, 2);
    fb.drawString("/maps/Z/X/Y.jpg", 10, 100, 2);
    fb.drawString("(256x256 baseline JPEG,", 10, 124, 2);
    fb.drawString("standard slippy-map tiles)", 10, 144, 2);
  } else {
    fb.drawFastHLine(W / 2 - 6, LISTY + 120, 12, TFT_RED); fb.drawFastVLine(W / 2, LISTY + 114, 12, TFT_RED);
    fb.drawString("drag to move", 6, FY + 8, 2);
  }
  fbButton(3, FY + 18, 54, 30, "Home", rgb(0, 110, 60), held(3, FY + 18, 54, 30));
  fbButton(63, FY + 18, 54, 30, "Zoom-", rgb(70, 70, 90), held(63, FY + 18, 54, 30));
  fbButton(123, FY + 18, 54, 30, "Zoom+", rgb(70, 70, 90), held(123, FY + 18, 54, 30));
}

// ---------- shared game helpers ----------
int bestPinball = 0, bestRunner = 0;
bool gameExitTapped() { return tappedIn(W - 44, 0, 44, 28); }
void gameHud(const String &title, const String &right) {
  fb.fillRect(0, 0, W, 28, C_BAR);
  fb.setTextColor(C_TXT, C_BAR); fb.setTextDatum(ML_DATUM); fb.drawString(title, 8, 14, 2);
  fb.setTextDatum(MR_DATUM); fb.drawString(right, W - 50, 14, 2);
  fb.setTextDatum(MC_DATUM); fb.setTextColor(TFT_WHITE, rgb(140, 30, 30)); fb.fillRoundRect(W - 42, 3, 38, 22, 6, rgb(140, 30, 30)); fb.drawString("X", W - 23, 14, 2);
}

// ---------- game: pinball (touch left half = left flipper, right half = right flipper) ----------
struct Ball { float x, y, vx, vy; };
Ball pb; int pbScore = 0, pbBalls = 3, pbState = 0;  // 0 ready, 1 playing, 2 over
float flL = 20, flR = 20;                            // flipper angles in degrees (rest = 20 down, active = -30 up)
const float FL_LEN = 40, FL_LX = 70, FL_RX = 170, FL_Y = 290, BALL_R = 5;
uint32_t bumperFlash[3] = {0, 0, 0};
const float BUMP[3][3] = {{80, 105, 15}, {160, 105, 15}, {120, 155, 15}};
bool collideSeg(Ball &b, float ax, float ay, float bx, float by, float r, float bounce, float kick) {
  float dx = bx - ax, dy = by - ay, t = ((b.x - ax) * dx + (b.y - ay) * dy) / (dx * dx + dy * dy);
  t = constrain(t, 0.0f, 1.0f);
  float cx = ax + t * dx, cy = ay + t * dy, nx = b.x - cx, ny = b.y - cy, d2 = nx * nx + ny * ny;
  if (d2 >= r * r) return false;
  float d = sqrtf(d2);
  if (d < 0.001f) { nx = -dy; ny = dx; d = sqrtf(nx * nx + ny * ny); }
  nx /= d; ny /= d;
  b.x = cx + nx * r; b.y = cy + ny * r;
  float vn = b.vx * nx + b.vy * ny;
  if (vn < 0) { b.vx -= (1 + bounce) * vn * nx; b.vy -= (1 + bounce) * vn * ny; }
  b.vx += nx * kick; b.vy += ny * kick;
  return true;
}
void pbReset() { pb = {120, 60, (float)(random(-20, 20)) / 10.0f, 0}; }
void pbStart() { pbScore = 0; pbBalls = 3; pbState = 0; flL = flR = 20; pbReset(); }
void pinballUpdateDraw() {
  if (gameExitTapped()) { screen = GAMES; dirty = true; return; }
  bool left = isDown && curX < W / 2 && curY > 28, right = isDown && curX >= W / 2 && curY > 28;
  float tl = left ? -30 : 20, tr = right ? -30 : 20;
  float ol = flL, orr = flR;
  flL += (tl - flL) * 0.6f; flR += (tr - flR) * 0.6f;
  bool movingL = fabsf(flL - ol) > 1.0f && left, movingR = fabsf(flR - orr) > 1.0f && right;
  if (pbState == 0 && tapped && tapY > 28) pbState = 1;
  if (pbState == 2 && tapped && tapY > 28) pbStart();
  float lrad = flL * DEG_TO_RAD, rrad = flR * DEG_TO_RAD;
  float ltx = FL_LX + FL_LEN * cosf(lrad), lty = FL_Y + FL_LEN * sinf(lrad);
  float rtx = FL_RX - FL_LEN * cosf(rrad), rty = FL_Y + FL_LEN * sinf(rrad);
  if (pbState == 1) {
    for (int s = 0; s < 4; s++) {
      pb.vy += 0.09f; pb.x += pb.vx * 0.25f; pb.y += pb.vy * 0.25f;
      if (pb.x < 6 + BALL_R) { pb.x = 6 + BALL_R; pb.vx = fabsf(pb.vx) * 0.8f; }
      if (pb.x > W - 6 - BALL_R) { pb.x = W - 6 - BALL_R; pb.vx = -fabsf(pb.vx) * 0.8f; }
      if (pb.y < 28 + BALL_R) { pb.y = 28 + BALL_R; pb.vy = fabsf(pb.vy) * 0.8f; }
      collideSeg(pb, 6, 235, FL_LX, FL_Y, BALL_R, 0.4f, 0);
      collideSeg(pb, W - 6, 235, FL_RX, FL_Y, BALL_R, 0.4f, 0);
      collideSeg(pb, FL_LX, FL_Y, ltx, lty, BALL_R, 0.3f, movingL ? 2.4f : 0);
      collideSeg(pb, FL_RX, FL_Y, rtx, rty, BALL_R, 0.3f, movingR ? 2.4f : 0);
      for (int i = 0; i < 3; i++) {
        float dx = pb.x - BUMP[i][0], dy = pb.y - BUMP[i][1], dd = sqrtf(dx * dx + dy * dy), rr = BUMP[i][2] + BALL_R;
        if (dd < rr && dd > 0.01f) {
          float nx = dx / dd, ny = dy / dd; pb.x = BUMP[i][0] + nx * rr; pb.y = BUMP[i][1] + ny * rr;
          float vn = pb.vx * nx + pb.vy * ny; if (vn < 0) { pb.vx -= 2 * vn * nx; pb.vy -= 2 * vn * ny; }
          pb.vx += nx * 2.2f; pb.vy += ny * 2.2f; pbScore += 100; bumperFlash[i] = millis();
        }
      }
      float sp = sqrtf(pb.vx * pb.vx + pb.vy * pb.vy); if (sp > 11) { pb.vx *= 11 / sp; pb.vy *= 11 / sp; }
    }
    if (pb.y > H + 12) { pbBalls--; if (pbBalls <= 0) { pbState = 2; if (pbScore > bestPinball) { bestPinball = pbScore; prefs.putInt("pin", bestPinball); } } else { pbState = 0; pbReset(); } }
  }
  fb.fillSprite(rgb(10, 14, 40));
  gameHud("Pinball", String(pbScore));
  fb.drawFastVLine(5, 28, H - 28, C_ACC); fb.drawFastVLine(W - 6, 28, H - 28, C_ACC);
  fb.drawLine(6, 235, FL_LX, FL_Y, C_ACC); fb.drawLine(W - 6, 235, FL_RX, FL_Y, C_ACC);
  for (int i = 0; i < 3; i++) {
    bool fl = millis() - bumperFlash[i] < 120;
    fb.fillCircle(BUMP[i][0], BUMP[i][1], BUMP[i][2], fl ? TFT_WHITE : rgb(200, 40, 90));
    fb.drawCircle(BUMP[i][0], BUMP[i][1], BUMP[i][2], TFT_YELLOW);
  }
  for (int o = -2; o <= 2; o++) { fb.drawLine(FL_LX, FL_Y + o, ltx, lty + o, TFT_YELLOW); fb.drawLine(FL_RX, FL_Y + o, rtx, rty + o, TFT_YELLOW); }
  fb.fillCircle(pb.x, pb.y, BALL_R, TFT_WHITE);
  fb.setTextColor(C_DIM, rgb(10, 14, 40)); fb.setTextDatum(TL_DATUM); fb.drawString(String("Balls: ") + pbBalls, 10, 34, 2);
  fb.setTextDatum(TR_DATUM); fb.drawString(String("Best: ") + bestPinball, W - 10, 34, 2);
  fb.setTextDatum(MC_DATUM); fb.setTextColor(TFT_WHITE, rgb(10, 14, 40));
  if (pbState == 0) fb.drawString("Tap to launch", W / 2, 200, 4);
  if (pbState == 2) { fb.drawString("Game over", W / 2, 190, 4); fb.drawString("Tap to play again", W / 2, 220, 2); }
}

// ---------- game: runner (auto-run platformer; tap to jump, hold to jump higher; single-touch friendly) ----------
struct Feat { float x; int type; float w; float h; bool taken; };   // 0 gap, 1 block, 2 coin
std::vector<Feat> feats;
float rScroll = 0, rSpeed = 3, rFy = 0, rVy = 0, rNextX = 0;
int rCoins = 0, rState = 0; bool rGround = true;
const float RGROUND = 250, RHX = 56;
void rGen() {
  while (rNextX < rScroll + 400) {
    int r = random(0, 100); Feat f = {rNextX, 0, 0, 0, false};
    if (r < 30) { f.type = 0; f.w = 40 + random(0, 40) + rSpeed * 6; }
    else if (r < 65) { f.type = 1; f.w = 24; f.h = 20 + 20 * random(0, 2); }
    else { f.type = 2; f.w = 14; f.h = 40 + random(0, 50); }
    feats.push_back(f);
    rNextX += f.w + 150 + random(0, 140) + rSpeed * 12;
  }
}
void runnerStart() { feats.clear(); rScroll = 0; rSpeed = 3; rFy = RGROUND; rVy = 0; rCoins = 0; rState = 0; rNextX = 380; rGround = true; rGen(); }
void runnerUpdateDraw() {
  if (gameExitTapped()) { screen = GAMES; dirty = true; return; }
  if (rState == 0 && tapped && tapY > 28) { rState = 1; }
  else if (rState == 2 && tapped && tapY > 28) { runnerStart(); }
  if (rState == 1) {
    rSpeed = min(6.5f, rSpeed + 0.0015f);
    rScroll += rSpeed;
    if (rGround && justDown && curY > 28) { rVy = -10.2f; rGround = false; }
    float g = (isDown && rVy < 0) ? 0.38f : 0.75f;
    rVy += g; float prevFy = rFy; rFy += rVy;
    float hx = rScroll + RHX;
    bool overGap = false; float floorY = RGROUND;
    for (auto &f : feats) {
      if (f.x > hx + 60) break;
      if (f.type == 0 && hx > f.x + 6 && hx < f.x + f.w - 6) overGap = true;
      if (f.type == 1 && hx + 8 > f.x && hx - 8 < f.x + f.w) {
        float top = RGROUND - f.h;
        if (prevFy <= top + 2 && rVy >= 0) floorY = min(floorY, top); else if (rFy > top + 4) { rState = 2; }
      }
      if (f.type == 2 && !f.taken && fabsf(hx - (f.x + 7)) < 16 && fabsf((rFy - 14) - (RGROUND - f.h)) < 20) { f.taken = true; rCoins++; }
    }
    if (!overGap || floorY < RGROUND) { if (rFy >= floorY) { rFy = floorY; rVy = 0; rGround = true; } else rGround = false; }
    else rGround = false;
    if (rFy > H + 30) rState = 2;
    while (!feats.empty() && feats.front().x + feats.front().w < rScroll - 40) feats.erase(feats.begin());
    rGen();
    if (rState == 2) { int sc = (int)(rScroll / 10) + rCoins * 10; if (sc > bestRunner) { bestRunner = sc; prefs.putInt("run", bestRunner); } }
  }
  int score = (int)(rScroll / 10) + rCoins * 10;
  fb.fillSprite(rgb(90, 170, 255));
  gameHud("Runner", String(score));
  for (int i = 0; i < 4; i++) { float cx = fmodf(i * 90 - rScroll * 0.2f + 1000, 360) - 60; fb.fillCircle(cx, 70 + (i % 2) * 40, 16, TFT_WHITE); fb.fillCircle(cx + 16, 76 + (i % 2) * 40, 12, TFT_WHITE); }
  fb.fillRect(0, RGROUND, W, H - RGROUND, rgb(60, 170, 60));
  fb.fillRect(0, RGROUND + 14, W, H - RGROUND, rgb(130, 80, 40));
  for (auto &f : feats) {
    float sx = f.x - rScroll;
    if (sx > W || sx + f.w < 0) continue;
    if (f.type == 0) fb.fillRect((int)sx, RGROUND, (int)f.w, H - RGROUND, rgb(90, 170, 255));
    else if (f.type == 1) { fb.fillRect((int)sx, RGROUND - f.h, (int)f.w, (int)f.h, rgb(190, 110, 40)); fb.drawRect((int)sx, RGROUND - f.h, (int)f.w, (int)f.h, TFT_BLACK); }
    else if (!f.taken) { fb.fillCircle(sx + 7, RGROUND - f.h, 7, TFT_YELLOW); fb.drawCircle(sx + 7, RGROUND - f.h, 7, rgb(200, 150, 0)); }
  }
  float hy = rFy;
  fb.fillRoundRect(RHX - 9, hy - 26, 18, 26, 4, rgb(30, 100, 220));     // hero (original character)
  fb.fillCircle(RHX, hy - 30, 9, rgb(255, 210, 160));
  fb.fillRect(RHX - 9, hy - 40, 18, 6, rgb(230, 190, 0));
  fb.fillRect(RHX + 2, hy - 32, 3, 4, TFT_BLACK);
  fb.setTextColor(TFT_BLACK, rgb(90, 170, 255)); fb.setTextDatum(TL_DATUM); fb.drawString(String("Coins ") + rCoins, 8, 34, 2);
  fb.setTextDatum(TR_DATUM); fb.drawString(String("Best ") + bestRunner, W - 8, 34, 2);
  fb.setTextDatum(MC_DATUM); fb.setTextColor(TFT_WHITE, rgb(0, 0, 0));
  if (rState == 0) { fb.setTextColor(TFT_BLACK, rgb(90, 170, 255)); fb.drawString("Tap to run, tap to jump", W / 2, 150, 2); }
  if (rState == 2) { fb.setTextColor(TFT_BLACK, rgb(90, 170, 255)); fb.drawString("Game over", W / 2, 130, 4); fb.drawString("Tap to play again", W / 2, 160, 2); }
}

// ---------- screen: games menu ----------
void gamesUpdateDraw() {
  if (tappedIn(20, 50, 200, 80)) { pbStart(); screen = PINBALL; dirty = true; return; }
  if (tappedIn(20, 145, 200, 80)) { runnerStart(); screen = RUNNER; dirty = true; return; }
  if (tappedIn(60, 250, 120, 44)) { screen = HOME; dirty = true; return; }
  if (!dirty) return;
  fb.fillSprite(C_BG); fbHeader("Games");
  fbButton(20, 50, 200, 80, "Pinball", rgb(160, 30, 90), held(20, 50, 200, 80));
  fbButton(20, 145, 200, 80, "Runner", rgb(30, 100, 200), held(20, 145, 200, 80));
  fbButton(60, 250, 120, 44, "Home", rgb(0, 110, 60), held(60, 250, 120, 44));
  fb.setTextColor(C_DIM, C_BG); fb.setTextDatum(MC_DATUM);
  fb.drawString(String("Best ") + bestPinball, 120, 118, 2); fb.drawString(String("Best ") + bestRunner, 120, 213, 2);
}

// ---------- screen: Bluetooth settings (talks to the bridge ESP32 over a 2-wire serial link) ----------
void btUpdateDraw() {
  if (tappedIn(3, 270, 70, 40)) { screen = HOME; dirty = true; return; }
  if (tappedIn(85, 270, 70, 40)) { btVol = max(0, btVol - 10); btSend("VOL:" + String(btVol)); dirty = true; }
  if (tappedIn(167, 270, 70, 40)) { btVol = min(100, btVol + 10); btSend("VOL:" + String(btVol)); dirty = true; }
  if (tappedIn(10, 108, 220, 34)) { btDevs.clear(); btSend("FORGET"); btState = "scanning"; dirty = true; }
  if (tapped && tapY >= 150 && tapY < 150 + 6 * 18) {
    int i = (int)((tapY - 150) / 18);
    if (i < (int)btDevs.size()) { btSend("SET:" + btDevs[i]); btState = "connecting"; btName = btDevs[i]; btDevs.clear(); dirty = true; }
  }
  static uint32_t lastDraw = 0; if (millis() - lastDraw > 500) { dirty = true; }
  if (!dirty) return;
  lastDraw = millis();
  fb.fillSprite(C_BG); fbHeader("Bluetooth headphones");
  fb.setTextDatum(TL_DATUM);
  if (!btLinked()) {
    fb.setTextColor(TFT_ORANGE, C_BG); fb.drawString("Bridge board not found", 10, 38, 2);
    fb.setTextColor(C_DIM, C_BG);
    fb.drawString("Check the 2 serial wires and", 10, 60, 2); fb.drawString("that the bridge board is on.", 10, 78, 2);
  } else {
    bool ok = btState == "connected";
    fb.setTextColor(ok ? TFT_GREEN : TFT_YELLOW, C_BG);
    fb.drawString(ok ? "Connected" : btState == "scanning" ? "Scanning for devices..." : "Connecting...", 10, 38, 2);
    fb.setTextColor(C_TXT, C_BG); fb.drawString(shorten(btName, 28), 10, 60, 2);
    fb.setTextColor(C_DIM, C_BG); fb.drawString(String("Headphone volume ") + btVol + "%", 10, 82, 2);
  }
  fbButton(10, 108, 220, 34, "Find / pair new headphones", rgb(30, 100, 200), held(10, 108, 220, 34));
  fb.setTextColor(C_DIM, C_BG); fb.drawString("Devices found (tap to pair):", 10, 146 - 14, 2);
  for (int i = 0; i < 6 && i < (int)btDevs.size(); i++) {
    int y = 150 + i * 18;
    if (held(0, y, W, 18)) fb.fillRect(0, y, W, 18, rgb(40, 70, 120));
    fb.setTextColor(C_TXT, held(0, y, W, 18) ? rgb(40, 70, 120) : C_BG); fb.drawString(shorten(btDevs[i], 28), 14, y + 1, 2);
  }
  fbButton(3, 270, 70, 40, "Home", rgb(0, 110, 60), held(3, 270, 70, 40));
  fbButton(85, 270, 70, 40, "Vol -", rgb(70, 70, 90), held(85, 270, 70, 40));
  fbButton(167, 270, 70, 40, "Vol +", rgb(70, 70, 90), held(167, 270, 70, 40));
}

// ---------- screen: info ----------
void infoUpdateDraw() {
  if (tappedIn(80, 270, 80, 40)) { screen = HOME; dirty = true; return; }
  if (tappedIn(20, 228, 200, 34)) { startCal(); return; }
  if (!dirty) return;
  fb.fillSprite(C_BG); fbHeader("Info");
  fbButton(20, 228, 200, 34, "Recalibrate touch", rgb(30, 100, 200), held(20, 228, 200, 34));
  fb.setTextColor(C_TXT, C_BG); fb.setTextDatum(TL_DATUM);
  fb.drawString(String("Audio out (I2S): BCLK ") + PIN_BCLK + "  LRC " + PIN_LRC, 8, 40, 2);
  fb.drawString(String("               DATA ") + PIN_DOUT, 8, 58, 2);
  fb.drawString(String("Bridge serial: TX ") + PIN_UART_TX + "  RX " + PIN_UART_RX, 8, 84, 2);
  fb.drawString(String("Free RAM ") + ESP.getFreeHeap() / 1024 + " KB", 8, 116, 2);
  fb.drawString(String("Free PSRAM ") + ESP.getFreePsram() / 1024 + " KB", 8, 134, 2);
  fb.drawString(sdOk ? "SD card: OK" : "SD card: missing", 8, 160, 2);
  fb.drawString(String("Screen push: ") + (int)(pushUs / 1000) + " ms/frame", 8, 178, 2);
  fb.drawString(String("Touch raw ") + tRawX + "," + tRawY + " z" + tRawZ + (tDown ? " DOWN" : ""), 8, 132 + 80, 2);
  fb.setTextColor(C_DIM, C_BG);
  fb.drawString("Change pins in /config.txt", 8, 190, 2);
  fb.drawString("on the SD card.", 8, 206, 2);
  fbButton(80, 270, 80, 40, "Home", rgb(0, 110, 60), held(80, 270, 80, 40));
}

// ---------- screen: touch calibration (tap 4 crosses; saved in flash) ----------
const float CAL_T[4][2] = {{20, 20}, {220, 20}, {20, 300}, {220, 300}};
int calStep = 0, calPhase = 0, calCnt = 0; float calRX[4], calRY[4]; double calSX = 0, calSY = 0; uint32_t calT0 = 0; bool calFailed = false;
void startCal() { calStep = 0; calPhase = 0; calFailed = false; screen = CAL; dirty = true; }
void finishCal() {
  float dxx = (calRX[1] + calRX[3] - calRX[0] - calRX[2]) / 2, dxy = (calRY[1] + calRY[3] - calRY[0] - calRY[2]) / 2;
  bool sw = fabsf(dxy) > fabsf(dxx);
  auto Hh = [&](int i) { return sw ? calRY[i] : calRX[i]; };
  auto Vv = [&](int i) { return sw ? calRX[i] : calRY[i]; };
  float h0 = (Hh(0) + Hh(2)) / 2, h1 = (Hh(1) + Hh(3)) / 2, v0 = (Vv(0) + Vv(1)) / 2, v1 = (Vv(2) + Vv(3)) / 2;
  if (fabsf(h1 - h0) < 800 || fabsf(v1 - v0) < 800) { calFailed = true; calStep = 0; calPhase = 0; return; }
  float ax = 200.0f / (h1 - h0), bx = 20 - ax * h0, ay = 280.0f / (v1 - v0), by = 20 - ay * v0;
  calAx = ax; calBx = bx; calAy = ay; calBy = by; calSwap = sw;
  prefs.putFloat("c2ax", ax); prefs.putFloat("c2bx", bx); prefs.putFloat("c2ay", ay); prefs.putFloat("c2by", by); prefs.putBool("c2sw", sw);
  screen = HOME; dirty = true;
}
void calUpdateDraw() {
  if (calPhase == 0 && isDown) { calPhase = 1; calSX = calSY = 0; calCnt = 0; calT0 = millis(); }
  else if (calPhase == 1) {
    if (isDown) {
      calSX += tRawX; calSY += tRawY; calCnt++;
      if (millis() - calT0 > 450 && calCnt > 8) { calRX[calStep] = calSX / calCnt; calRY[calStep] = calSY / calCnt; calPhase = 2; }
    } else calPhase = 0;
  } else if (calPhase == 2 && !isDown) { calStep++; calPhase = 0; if (calStep >= 4) finishCal(); }
  fb.fillSprite(C_BG); fbHeader("Touch calibration");
  fb.setTextColor(C_TXT, C_BG); fb.setTextDatum(MC_DATUM);
  fb.drawString("Press and hold each cross", W / 2, 140, 2);
  fb.drawString("with a fingertip or stylus", W / 2, 162, 2);
  fb.drawString(String("Step ") + (min(calStep, 3) + 1) + " of 4", W / 2, 190, 2);
  if (calFailed) { fb.setTextColor(TFT_ORANGE, C_BG); fb.drawString("That didn't look right, try again", W / 2, 220, 2); }
  if (calStep < 4) {
    int cx = CAL_T[calStep][0], cy = CAL_T[calStep][1];
    uint16_t c = calPhase == 1 ? TFT_GREEN : TFT_RED;
    fb.drawFastHLine(cx - 14, cy, 29, c); fb.drawFastVLine(cx, cy - 14, 29, c); fb.drawCircle(cx, cy, 9, c);
  }
  dirty = true;
}

// ---------- home ----------
struct App { const char *label; uint16_t col; };
const App APPS[9] = {{"Music", 0x780F}, {"Videos", 0xA800}, {"Podcasts", 0x03E0}, {"Files", 0x0451}, {"Notes", 0x8400}, {"Maps", 0x0410}, {"Games", 0xC009}, {"Bluetooth", 0x021F}, {"Info", 0x4A69}};
void appRect(int i, int &x, int &y) { x = 8 + (i % 3) * 80; y = 36 + (i / 3) * 92; }
void openApp(int i) {
  statusMsg = "";
  switch (i) {
    case 0: SD_MMC.mkdir("/music"); openList(K_MUSIC, "/music"); break;
    case 1: SD_MMC.mkdir("/videos"); openList(K_VIDEO, "/videos"); break;
    case 2: openFeeds(); break;
    case 3: openList(K_FILES, "/"); break;
    case 4: openNotes(); break;
    case 5: mapReady = false; screen = MAPS; dirty = true; break;
    case 6: screen = GAMES; dirty = true; break;
    case 7: btDevs.clear(); screen = BT; dirty = true; break;
    case 8: screen = INFO; dirty = true; break;
  }
}
void homeUpdateDraw() {
  for (int i = 0; i < 9; i++) { int x, y; appRect(i, x, y); if (tappedIn(x, y, 72, 84)) { openApp(i); return; } }
  if (!dirty) return;
  fb.fillSprite(C_BG); fbHeader("T-HMI OS");
  for (int i = 0; i < 9; i++) {
    int x, y; appRect(i, x, y);
    bool p = held(x, y, 72, 84);
    uint16_t c = p ? rgb(255, 255, 255) : APPS[i].col;
    fb.fillRoundRect(x, y + (p ? 2 : 0), 72, 84, 14, c);
    fb.fillCircle(x + 36, y + 32 + (p ? 2 : 0), 16, p ? rgb(200, 200, 200) : rgb(255, 255, 255));
    fb.setTextColor(p ? TFT_BLACK : TFT_WHITE, c); fb.setTextDatum(MC_DATUM);
    fb.drawString(APPS[i].label, x + 36, y + 66 + (p ? 2 : 0), 2);
  }
  fb.setTextColor(C_DIM, C_BG); fb.setTextDatum(ML_DATUM);
  fb.drawString(sdOk ? "SD OK" : "No SD card!", 8, 312, 2);
}

// ---------- setup / loop ----------
void setup() {
  pinMode(PIN_PWR_EN, OUTPUT); digitalWrite(PIN_PWR_EN, HIGH);
  pinMode(PIN_PWR_ON, OUTPUT); digitalWrite(PIN_PWR_ON, HIGH);
  SPI.begin(T_SCLK, T_MISO, T_MOSI); pinMode(T_CS, OUTPUT); pinMode(T_IRQ, INPUT_PULLUP); digitalWrite(T_CS, HIGH);
  tft.init(); tft.setRotation(0); tft.fillScreen(TFT_BLACK);
  pinMode(TFT_BL, OUTPUT); digitalWrite(TFT_BL, HIGH);
  fb.setColorDepth(16); fb.createSprite(W, H); fb.fillSprite(C_BG);
  SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_D0);
  sdOk = SD_MMC.begin("/sdcard", true);
  if (sdOk) { loadConfig(); SD_MMC.mkdir("/music"); }
  prefs.begin("thmi", false); bestPinball = prefs.getInt("pin", 0); bestRunner = prefs.getInt("run", 0);
  Serial1.begin(115200, SERIAL_8N1, PIN_UART_RX, PIN_UART_TX);
  tMode = prefs.getInt("tmode", 0);
  pinMode(0, INPUT_PULLUP);
  if (prefs.isKey("c2ax")) { calAx = prefs.getFloat("c2ax"); calBx = prefs.getFloat("c2bx"); calAy = prefs.getFloat("c2ay"); calBy = prefs.getFloat("c2by"); calSwap = prefs.getBool("c2sw", false); }
  amx = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(audioTask, "audio", 8192, NULL, 2, NULL, 0);
  xTaskCreatePinnedToCore(touchTask, "touch", 4096, NULL, 3, NULL, 0);
}

uint32_t lastFrame = 0;
void loop() {
  uint32_t now = millis();
  if (now - lastFrame < 10) { delay(1); return; }     // up to ~100 frames per second
  lastFrame = now;
  pollInput();
  btPoll();
  static bool bootPrev = true; static uint32_t toastUntil = 0;
  bool bootNow = digitalRead(0);
  if (!bootNow && bootPrev) { tMode = (tMode + 1) & 7; prefs.putInt("tmode", tMode); toastUntil = millis() + 2500; dirty = true; }
  bootPrev = bootNow;
  if (millis() < toastUntil) dirty = true;
  if (trackEnded) { trackEnded = false; stopAudio(); dirty = true; }
  Screen before = screen;
  bool game = screen == PINBALL || screen == RUNNER;
  if (game) dirty = true;
  switch (screen) {
    case HOME: homeUpdateDraw(); break;
    case LIST: listUpdateDraw(); break;
    case NOTES: notesUpdateDraw(); break;
    case MAPS: mapsUpdateDraw(); break;
    case GAMES: gamesUpdateDraw(); break;
    case PINBALL: pinballUpdateDraw(); break;
    case RUNNER: runnerUpdateDraw(); break;
    case BT: btUpdateDraw(); break;
    case INFO: infoUpdateDraw(); break;
    case CAL: calUpdateDraw(); break;
  }
  if (screen != before) { dirty = true; return; }   // new screen: draw it next frame
  if (isDown) dirty = true;
  if (dirty && screen != CAL) {
    if (isDown) {   // cursor ring at the touch point + raw values, so you can see where the screen thinks you are touching
      fb.drawCircle((int)curX, (int)curY, 9, TFT_WHITE); fb.drawCircle((int)curX, (int)curY, 10, TFT_BLACK); fb.fillCircle((int)curX, (int)curY, 2, TFT_RED);
      fb.setTextColor(TFT_WHITE, TFT_BLACK); fb.setTextDatum(BL_DATUM);
      fb.drawString(String((int)curX) + "," + (int)curY + "  raw " + tRawX + "," + tRawY + " z" + tRawZ, 2, H - 2, 1);
    }
    if (millis() < toastUntil) {
      fb.fillRoundRect(10, 140, 220, 44, 8, TFT_BLACK); fb.drawRoundRect(10, 140, 220, 44, 8, TFT_WHITE);
      fb.setTextColor(TFT_WHITE, TFT_BLACK); fb.setTextDatum(MC_DATUM);
      fb.drawString(String("Touch mode ") + tMode + " of 7", 120, 154, 2);
      fb.drawString(String(tMode & 1 ? "flipX " : "") + (tMode & 2 ? "flipY " : "") + (tMode & 4 ? "swap" : (tMode ? "" : "normal")), 120, 172, 2);
    }
  }
  if (dirty) { uint32_t t0 = micros(); fb.pushSprite(0, 0); pushUs = pushUs * 0.9f + (micros() - t0) * 0.1f; dirty = false; }
}
