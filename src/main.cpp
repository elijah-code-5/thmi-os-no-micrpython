// T-HMI standalone OS: launcher, SD music player (MP3 -> I2S), file browser, notes (saved as BMP).
// No server, no Wi-Fi needed.
#include <Arduino.h>
#include <SD_MMC.h>
#include <TFT_eSPI.h>
#include <vector>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <JPEGDEC.h>
#include "AudioFileSourceFS.h"
#include "AudioGeneratorMP3.h"
#include "AudioOutputI2S.h"

// ---- T-HMI pins ----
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

// Audio pins (header, change in /config.txt on the SD card: bclk=17 lrc=18 dout=21)
int PIN_BCLK = 17, PIN_LRC = 18, PIN_DOUT = 21;
// Touch tuning (config.txt: tswap=0/1 txinv=0/1 tyinv=0/1)
bool tSwap = false, tXInv = false, tYInv = false;

TFT_eSPI tft;
TFT_eSprite pad(&tft);
AudioGeneratorMP3 *mp3 = nullptr;
AudioFileSourceFS *src = nullptr;
AudioOutputI2S *out = nullptr;
float vol = 0.4;
String nowPlaying = "";

enum Screen { HOME, BROWSE_MUSIC, BROWSE_FILES, BROWSE_VIDEO, FEEDS, EPISODES, NOTES, INFO };
Screen screen = HOME;
String curDir = "/";
std::vector<String> names;
std::vector<bool> isDir;
std::vector<String> urls;   // for podcast feeds/episodes
String wifiSsid, wifiPass, statusMsg;
int page = 0;
const int ROWS = 7;
bool sdOk = false;
const int PADH = 250;
void openEpisodes(int idx);
void downloadEpisode(int idx);
void playVideo(const String &path);
void drawBrowser();

// ---------- touch (bit-banged XPT2046) ----------
uint16_t xfer(uint8_t cmd) {
  uint16_t v = 0;
  for (int i = 7; i >= 0; i--) { digitalWrite(T_MOSI, (cmd >> i) & 1); digitalWrite(T_SCLK, HIGH); digitalWrite(T_SCLK, LOW); }
  for (int i = 0; i < 16; i++) { digitalWrite(T_SCLK, HIGH); digitalWrite(T_SCLK, LOW); v = (v << 1) | digitalRead(T_MISO); }
  return (v >> 3) & 0x0FFF;  // 1 busy bit, 12 data bits, 3 pad bits
}
int rawX = 0, rawY = 0, rawZ = 0;
bool getTouch(int &x, int &y) {
  bool irq = digitalRead(T_IRQ) == LOW;
  digitalWrite(T_CS, LOW);
  uint32_t ax = 0, ay = 0; int n = 4;
  uint16_t z1 = xfer(0xB1);
  uint16_t z2 = xfer(0xC1);
  for (int i = 0; i < n; i++) { ax += xfer(0x91); ay += xfer(0xD1); }
  xfer(0x90);
  digitalWrite(T_CS, HIGH);
  rawX = ax / n; rawY = ay / n; rawZ = z1;
  // pressed if the IRQ line is low, or pressure/position look real (not floating 0 / 4095)
  bool valid = rawX > 100 && rawX < 4000 && rawY > 100 && rawY < 4000;
  bool pressed = irq || (z1 > 80 && valid) || (z1 + 4095 - z2 > 80 && valid);
  if (!pressed || !valid) return false;
  float rx = rawX, ry = rawY;
  if (tSwap) { float t = rx; rx = ry; ry = t; }
  float fx = constrain((rx - 200) / 3700.0, 0.0, 1.0);
  float fy = constrain((ry - 200) / 3700.0, 0.0, 1.0);
  if (tXInv) fx = 1 - fx;
  if (tYInv) fy = 1 - fy;
  x = fx * 239; y = fy * 319;
  return true;
}

// ---------- UI helpers ----------
void button(int x, int y, int w, int h, const char *label, uint16_t col = TFT_DARKGREY) {
  tft.fillRoundRect(x, y, w, h, 6, col);
  tft.drawRoundRect(x, y, w, h, 6, TFT_WHITE);
  tft.setTextColor(TFT_WHITE, col);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(label, x + w / 2, y + h / 2, 2);
}
bool hit(int px, int py, int x, int y, int w, int h) { return px >= x && px < x + w && py >= y && py < y + h; }
void title(const char *t) {
  tft.fillScreen(TFT_BLACK);
  tft.fillRect(0, 0, 240, 24, TFT_NAVY);
  tft.setTextColor(TFT_WHITE, TFT_NAVY);
  tft.setTextDatum(ML_DATUM);
  tft.drawString(t, 6, 12, 2);
}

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
    else if (k == "tswap") tSwap = v.toInt();
    else if (k == "txinv") tXInv = v.toInt();
    else if (k == "tyinv") tYInv = v.toInt();
    else if (k == "ssid") wifiSsid = v;
    else if (k == "pass") wifiPass = v;
    else if (k == "volume") vol = constrain(v.toFloat(), 0.0, 1.0);
  }
  f.close();
}

// ---------- audio (decoded on core 0 so video never stalls it) ----------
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

// ---------- Wi-Fi + podcasts ----------
bool wifiUp() {
  if (WiFi.status() == WL_CONNECTED) return true;
  if (!wifiSsid.length()) { statusMsg = "Add ssid= and pass= to /config.txt"; return false; }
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
String xmlText(String t) {
  t.replace("<![CDATA[", ""); t.replace("]]>", ""); t.replace("&amp;", "&"); t.trim(); return t;
}
void loadFeeds() {
  names.clear(); urls.clear(); isDir.clear(); page = 0;
  if (!SD_MMC.exists("/podcasts.txt")) {
    File w = SD_MMC.open("/podcasts.txt", FILE_WRITE);
    if (w) { w.println("TWiT (audio)|https://feeds.twit.tv/twit.xml"); w.println("This Week in Tech|https://feeds.twit.tv/twit.xml"); w.close(); }
  }
  File f = SD_MMC.open("/podcasts.txt");
  while (f && f.available()) {
    String l = f.readStringUntil('\n'); l.trim();
    int b = l.indexOf('|'); if (b < 0) continue;
    names.push_back(l.substring(0, b)); urls.push_back(l.substring(b + 1)); isDir.push_back(false);
  }
  if (f) f.close();
}
void openFeeds() { screen = FEEDS; statusMsg = ""; loadFeeds(); drawBrowser(); }
void openEpisodes(int idx) {
  statusMsg = "Loading feed..."; drawBrowser();
  if (!wifiUp()) { drawBrowser(); return; }
  HTTPClient http;
  if (!httpOpen(http, urls[idx])) { statusMsg = "Feed download failed"; drawBrowser(); http.end(); return; }
  String xml; xml.reserve(130000);
  WiFiClient *st = http.getStreamPtr(); uint32_t t0 = millis();
  while ((http.connected() || st->available()) && xml.length() < 120000 && millis() - t0 < 20000) {
    while (st->available() && xml.length() < 120000) xml += (char)st->read();
    delay(1);
  }
  http.end();
  names.clear(); urls.clear(); isDir.clear(); page = 0;
  int pos = 0;
  while (names.size() < 15) {
    int a = xml.indexOf("<item>", pos); if (a < 0) break;
    int b = xml.indexOf("</item>", a); if (b < 0) b = xml.length();
    String item = xml.substring(a, b); pos = b;
    int t1 = item.indexOf("<title>"), t2 = item.indexOf("</title>");
    int e = item.indexOf("<enclosure"); if (t1 < 0 || t2 < 0 || e < 0) continue;
    int u1 = item.indexOf("url=\"", e); if (u1 < 0) continue; u1 += 5;
    int u2 = item.indexOf("\"", u1);
    names.push_back(xmlText(item.substring(t1 + 7, t2))); urls.push_back(xmlText(item.substring(u1, u2))); isDir.push_back(false);
  }
  screen = EPISODES; statusMsg = names.empty() ? "No episodes found" : "";
  drawBrowser();
}
void downloadEpisode(int idx) {
  String fn = names[idx]; String clean = "";
  for (char c : fn) if (isalnum((unsigned char)c) || c == ' ' || c == '-') clean += c;
  clean = clean.substring(0, 40); clean.trim();
  String url = urls[idx]; String ext = url.indexOf(".mp4") > 0 ? ".mp4" : ".mp3";
  SD_MMC.mkdir("/music"); SD_MMC.mkdir("/music/podcasts");
  String path = "/music/podcasts/" + clean + ext;
  if (SD_MMC.exists(path)) { statusMsg = "Already downloaded"; drawBrowser(); return; }
  statusMsg = "Starting download..."; drawBrowser();
  HTTPClient http;
  if (!httpOpen(http, url)) { statusMsg = "Download failed"; drawBrowser(); http.end(); return; }
  int total = http.getSize(); File f = SD_MMC.open(path, FILE_WRITE);
  if (!f) { statusMsg = "Can't write file"; drawBrowser(); http.end(); return; }
  WiFiClient *st = http.getStreamPtr(); static uint8_t buf[4096]; int got = 0; uint32_t last = millis(), lastRx = millis();
  while ((http.connected() || st->available()) && (total < 0 || got < total)) {
    int n = st->readBytes(buf, min((int)sizeof buf, max(st->available(), 1)));
    if (n > 0) { f.write(buf, n); got += n; lastRx = millis(); }
    if (millis() - lastRx > 15000) break;
    if (millis() - last > 500) { last = millis(); tft.fillRect(0, 222, 240, 20, TFT_BLACK); tft.setTextColor(TFT_CYAN, TFT_BLACK); tft.setTextDatum(ML_DATUM); tft.drawString(String(got / 1048576) + " MB" + (total > 0 ? " / " + String(total / 1048576) + " MB" : ""), 4, 232, 2); }
  }
  f.close(); http.end();
  statusMsg = (total > 0 && got < total) ? "Incomplete, try again" : (ext == ".mp4" ? "Saved (mp4: not playable here)" : "Saved to Music > podcasts");
  drawBrowser();
}

// ---------- video: MJPEG .avi (+ same-name .mp3 for sound) ----------
JPEGDEC jpg;
int jpgDraw(JPEGDRAW *d) { tft.pushImage(d->x, d->y, d->iWidth, d->iHeight, d->pPixels); return 1; }
void playVideo(const String &path) {
  File f = SD_MMC.open(path);
  if (!f) { drawBrowser(); return; }
  uint8_t hdr[8192]; int hn = f.read(hdr, sizeof hdr);
  uint32_t usPerFrame = 66666; int moviAt = -1;
  for (int i = 0; i < hn - 8; i++) {
    if (!memcmp(hdr + i, "avih", 4)) memcpy(&usPerFrame, hdr + i + 8, 4);
    if (!memcmp(hdr + i, "movi", 4)) { moviAt = i + 4; break; }
  }
  if (moviAt < 0 || usPerFrame == 0) { f.close(); statusMsg = "Not an MJPEG avi"; drawBrowser(); return; }
  uint8_t *fb = (uint8_t *)ps_malloc(120000);
  if (!fb) { f.close(); return; }
  String snd = path.substring(0, path.length() - 4) + ".mp3";
  if (SD_MMC.exists(snd)) playFile(snd);
  tft.setRotation(1); tft.fillScreen(TFT_BLACK); tft.setSwapBytes(false);
  f.seek(moviAt);
  uint32_t next = micros(); bool quit = false; int tx, ty;
  while (f.available() && !quit) {
    uint8_t ch[8]; if (f.read(ch, 8) != 8) break;
    uint32_t sz; memcpy(&sz, ch + 4, 4);
    if (!memcmp(ch, "LIST", 4)) { f.seek(f.position() + 4); continue; }
    if (!memcmp(ch, "idx1", 4)) break;
    if (ch[2] == 'd' && ch[3] == 'c' && sz <= 120000) {
      f.read(fb, sz);
      if (jpg.openRAM(fb, sz, jpgDraw)) { jpg.setPixelType(RGB565_BIG_ENDIAN); jpg.decode((320 - jpg.getWidth()) / 2, (240 - jpg.getHeight()) / 2, 0); jpg.close(); }
      if (sz & 1) f.seek(f.position() + 1);
      next += usPerFrame;
      while ((int32_t)(next - micros()) > 0) delay(1);
      if (getTouch(tx, ty)) quit = true;
    } else f.seek(f.position() + sz + (sz & 1));
  }
  f.close(); free(fb); stopAudio();
  tft.setRotation(0); delay(300);
  screen = BROWSE_VIDEO; drawBrowser();
}

// ---------- browser ----------
void loadDir(const String &path) {
  names.clear(); isDir.clear(); page = 0; curDir = path;
  if (path != "/" ) { names.push_back(".."); isDir.push_back(true); }
  File d = SD_MMC.open(path);
  if (!d || !d.isDirectory()) return;
  for (File f = d.openNextFile(); f && names.size() < 400; f = d.openNextFile()) {
    String n = f.name();
    if (n.startsWith(".")) continue;
    if (screen == BROWSE_MUSIC && !f.isDirectory() && !n.endsWith(".mp3") && !n.endsWith(".MP3")) continue;
    if (screen == BROWSE_VIDEO && !f.isDirectory() && !n.endsWith(".avi") && !n.endsWith(".AVI")) continue;
    names.push_back(n); isDir.push_back(f.isDirectory());
  }
}
void drawBrowser() {
  title(screen == BROWSE_MUSIC ? "Music" : screen == BROWSE_VIDEO ? "Videos" : screen == FEEDS ? "Podcasts" : screen == EPISODES ? "Episodes (tap=download)" : "Files");
  tft.setTextDatum(ML_DATUM);
  for (int i = 0; i < ROWS; i++) {
    int idx = page * ROWS + i; if (idx >= (int)names.size()) break;
    int y = 28 + i * 31;
    tft.setTextColor(isDir[idx] ? TFT_YELLOW : TFT_WHITE, TFT_BLACK);
    String s = (isDir[idx] ? "[ " : "") + names[idx] + (isDir[idx] ? " ]" : "");
    if (s.length() > 30) s = s.substring(0, 29) + "~";
    tft.drawString(s, 4, y + 14, 2);
    tft.drawFastHLine(0, y + 29, 240, 0x2104);
  }
  if (!sdOk) { tft.setTextColor(TFT_RED, TFT_BLACK); tft.drawString("No SD card", 4, 60, 2); }
  if (statusMsg.length()) { tft.setTextColor(TFT_CYAN, TFT_BLACK); tft.setTextDatum(ML_DATUM); tft.drawString(statusMsg.substring(0, 34), 4, 226, 2); }
  button(0, 250, 78, 32, "<"); button(81, 250, 78, 32, ">"); button(162, 250, 78, 32, "Stop", TFT_MAROON);
  button(0, 286, 78, 32, "Vol-"); button(81, 286, 78, 32, "Vol+"); button(162, 286, 78, 32, "Home", TFT_DARKGREEN);
  if (nowPlaying.length()) {
    tft.setTextColor(TFT_GREEN, TFT_BLACK); tft.setTextDatum(ML_DATUM);
    tft.drawString("> " + nowPlaying.substring(0, 28), 4, 240, 2);
  }
}
void openBrowser(Screen s, const String &dir) { screen = s; loadDir(dir); drawBrowser(); }
void handleBrowser(int x, int y) {
  if (y >= 250) {
    int col = x / 80;
    if (y < 284) {
      if (col == 0 && page > 0) page--;
      else if (col == 1 && (page + 1) * ROWS < (int)names.size()) page++;
      else if (col == 2) stopAudio();
    } else {
      if (col == 0) vol = max(0.0f, vol - 0.1f);
      else if (col == 1) vol = min(1.0f, vol + 0.1f);
      else { stopAudio(); screen = HOME; return; }
      if (out) out->SetGain(vol);
    }
    drawBrowser(); return;
  }
  int i = (y - 28) / 31; int idx = page * ROWS + i;
  if (y < 28 || idx >= (int)names.size()) return;
  if (screen == FEEDS) { openEpisodes(idx); return; }
  if (screen == EPISODES) { downloadEpisode(idx); return; }
  String full = (curDir == "/" ? "" : curDir) + "/" + names[idx];
  if (names[idx] == "..") {
    int p = curDir.lastIndexOf('/'); loadDir(p <= 0 ? "/" : curDir.substring(0, p));
  } else if (isDir[idx]) loadDir(full);
  else if (screen == BROWSE_MUSIC) playFile(full);
  else if (screen == BROWSE_VIDEO) { playVideo(full); return; }
  drawBrowser();
}

// ---------- notes ----------
void drawNotesBar(const char *msg = "") {
  button(0, 254, 78, 32, "Clear"); button(81, 254, 78, 32, "Save", TFT_DARKGREEN); button(162, 254, 78, 32, "Home", TFT_MAROON);
  tft.fillRect(0, 290, 240, 30, TFT_BLACK);
  tft.setTextColor(TFT_GREEN, TFT_BLACK); tft.setTextDatum(ML_DATUM); tft.drawString(msg, 4, 304, 2);
}
void openNotes() {
  screen = NOTES;
  if (!pad.created()) { pad.setColorDepth(16); pad.createSprite(240, PADH); }
  pad.fillSprite(TFT_WHITE);
  tft.fillScreen(TFT_BLACK);
  pad.pushSprite(0, 0); drawNotesBar();
}
void saveNote() {
  SD_MMC.mkdir("/notes");
  int n = 1; char p[40];
  do { snprintf(p, sizeof p, "/notes/note%03d.bmp", n++); } while (SD_MMC.exists(p));
  File f = SD_MMC.open(p, FILE_WRITE);
  if (!f) { drawNotesBar("Save failed"); return; }
  const int W = 240, H = PADH, rowB = W * 3; uint32_t size = 54 + rowB * H;
  uint8_t h[54] = {'B','M'};
  memcpy(h + 2, &size, 4); h[10] = 54; h[14] = 40;
  int32_t w = W, hh = H; memcpy(h + 18, &w, 4); memcpy(h + 22, &hh, 4); h[26] = 1; h[28] = 24;
  f.write(h, 54);
  uint8_t row[rowB];
  uint16_t *px = (uint16_t *)pad.getPointer();
  for (int y = H - 1; y >= 0; y--) {
    for (int x = 0; x < W; x++) {
      uint16_t c = px[y * W + x]; c = (c >> 8) | (c << 8); // sprite is byte-swapped
      row[x * 3] = (c & 31) << 3; row[x * 3 + 1] = ((c >> 5) & 63) << 2; row[x * 3 + 2] = (c >> 11) << 3;
    }
    f.write(row, rowB);
  }
  f.close();
  drawNotesBar(p);
}
int lx = -1, ly = -1;
void handleNotes(int x, int y, bool down) {
  if (y >= 254) {
    if (!down) return;
    lx = -1;
    if (x < 80) { pad.fillSprite(TFT_WHITE); pad.pushSprite(0, 0); }
    else if (x < 160) saveNote();
    else { screen = HOME; }
    delay(250); return;
  }
  if (y < PADH) {
    if (lx >= 0) pad.drawLine(lx, ly, x, y, TFT_BLACK); else pad.drawPixel(x, y, TFT_BLACK);
    pad.drawCircle(x, y, 1, TFT_BLACK);
    if (lx >= 0) tft.drawLine(lx, ly, x, y, TFT_BLACK);
    tft.drawCircle(x, y, 1, TFT_BLACK);
    lx = x; ly = y;
  }
}

// ---------- home / info ----------
void drawHome() {
  title("T-HMI OS");
  button(10, 40, 105, 70, "Music", TFT_PURPLE);
  button(125, 40, 105, 70, "Files", TFT_DARKCYAN);
  button(10, 120, 105, 70, "Notes", TFT_OLIVE);
  button(125, 120, 105, 70, "Info", TFT_DARKGREY);
  button(10, 200, 105, 70, "Videos", TFT_MAROON);
  button(125, 200, 105, 70, "Podcasts", TFT_DARKGREEN);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK); tft.setTextDatum(TL_DATUM);
  tft.drawString(sdOk ? "SD card OK" : "No SD card!", 10, 285, 2);
}
void drawInfo() {
  title("Info");
  tft.setTextColor(TFT_WHITE, TFT_BLACK); tft.setTextDatum(TL_DATUM);
  tft.drawString("Audio pins (I2S):", 8, 40, 2);
  tft.drawString("BCLK " + String(PIN_BCLK) + "  LRC " + String(PIN_LRC) + "  DIN " + String(PIN_DOUT), 8, 62, 2);
  tft.drawString("Edit /config.txt on SD to", 8, 95, 2);
  tft.drawString("change pins/touch flip.", 8, 115, 2);
  tft.drawString("Free heap: " + String(ESP.getFreeHeap() / 1024) + " KB", 8, 150, 2);
  tft.drawString("PSRAM: " + String(ESP.getFreePsram() / 1024) + " KB", 8, 170, 2);
  button(80, 270, 80, 36, "Home", TFT_DARKGREEN);
}
void goHome() { screen = HOME; drawHome(); }

void setup() {
  pinMode(PIN_PWR_EN, OUTPUT); digitalWrite(PIN_PWR_EN, HIGH);
  pinMode(PIN_PWR_ON, OUTPUT); digitalWrite(PIN_PWR_ON, HIGH);
  pinMode(T_SCLK, OUTPUT); pinMode(T_MOSI, OUTPUT); pinMode(T_MISO, INPUT); pinMode(T_CS, OUTPUT); pinMode(T_IRQ, INPUT_PULLUP);
  digitalWrite(T_CS, HIGH); digitalWrite(T_SCLK, LOW);
  tft.init(); tft.setRotation(0); tft.fillScreen(TFT_BLACK);
  pinMode(TFT_BL, OUTPUT); digitalWrite(TFT_BL, HIGH);
  SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_D0);
  sdOk = SD_MMC.begin("/sdcard", true);
  if (sdOk) { loadConfig(); SD_MMC.mkdir("/music"); }
  amx = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(audioTask, "audio", 8192, NULL, 2, NULL, 0);
  drawHome();
}

uint32_t lastDbg = 0;
void touchDebug() {
  if (screen != HOME || millis() - lastDbg < 250) return;
  lastDbg = millis();
  tft.fillRect(0, 300, 240, 20, TFT_BLACK);
  tft.setTextColor(TFT_YELLOW, TFT_BLACK); tft.setTextDatum(ML_DATUM);
  tft.drawString("irq" + String(digitalRead(T_IRQ)) + " z" + String(rawZ) + " x" + String(rawX) + " y" + String(rawY), 4, 310, 2);
}
bool wasDown = false;
void loop() {
  if (trackEnded) { trackEnded = false; stopAudio(); if (screen == BROWSE_MUSIC) drawBrowser(); }
  int x, y; bool down = getTouch(x, y); touchDebug();
  if (screen == NOTES) {
    if (down) handleNotes(x, y, !wasDown); else lx = -1;
    if (screen == HOME) drawHome();
  } else if (down && !wasDown) {
    if (screen == HOME) {
      if (hit(x, y, 10, 40, 105, 70)) openBrowser(BROWSE_MUSIC, "/music");
      else if (hit(x, y, 125, 40, 105, 70)) openBrowser(BROWSE_FILES, "/");
      else if (hit(x, y, 10, 120, 105, 70)) openNotes();
      else if (hit(x, y, 125, 120, 105, 70)) { screen = INFO; drawInfo(); }
      else if (hit(x, y, 10, 200, 105, 70)) { SD_MMC.mkdir("/videos"); statusMsg = ""; openBrowser(BROWSE_VIDEO, "/videos"); }
      else if (hit(x, y, 125, 200, 105, 70)) openFeeds();
    } else if (screen == INFO) { if (y > 260) goHome(); }
    else { handleBrowser(x, y); if (screen == HOME) drawHome(); }
  }
  wasDown = down;
  delay(5);
}
