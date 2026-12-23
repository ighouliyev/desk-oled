// Desk OLED: the agent's face on the owner's desk.
// ESP8266 + 0.96" SSD1306 (128x64). Animated eyes react to what the agent on
// homebox is doing (Claude Code hooks -> status.json -> https://<your-host>/status,
// Bearer token), and the bottom line shows what it is doing right now.
//
// States from the server: listening | working | idle (+ ts of the change).
// Wi-Fi: WiFiManager portal "OLED-setup" opens when the saved network is not found.
#include <ESP8266WiFi.h>
#include <WiFiClientSecureBearSSL.h>
#include <WiFiManager.h>
#include <Wire.h>
#include <U8g2lib.h>
#include <time.h>
#include "certs.h"
#include "mood.h"
#include "secrets.h"  // STATUS_HOST, STATUS_PATH, STATUS_TOKEN (generated at build time, not in git)

U8G2_SSD1306_128X64_NONAME_F_HW_I2C *oled = nullptr;

// ---------- display ----------
static const uint8_t PAIRS[][2] = {{14, 12}, {12, 14}, {4, 5}, {5, 4}};

void initDisplay() {
  // The SSD1306 needs a moment after power-up/reset before it ACKs on I2C;
  // probing too early left the display "not found" and the sketch idle.
  for (int attempt = 0; attempt < 5 && !oled; attempt++) {
    delay(200);
    probeDisplay();
  }
}

void probeDisplay() {
  for (auto &p : PAIRS) {
    Wire.begin(p[0], p[1]);
    for (uint8_t a : {0x3C, 0x3D}) {
      Wire.beginTransmission(a);
      if (Wire.endTransmission() == 0) {
        oled = new U8G2_SSD1306_128X64_NONAME_F_HW_I2C(U8G2_R0, U8X8_PIN_NONE, p[1], p[0]);
        oled->setI2CAddress(a * 2);
        oled->begin();
        oled->enableUTF8Print();
        return;
      }
    }
  }
}

void centered(const char *s, int y) {
  oled->setCursor((128 - oled->getUTF8Width(s)) / 2, y);
  oled->print(s);
}

void message(const char *l1, const char *l2 = "", const char *l3 = "") {
  if (!oled) return;
  oled->clearBuffer();
  oled->setFont(u8g2_font_6x13_t_cyrillic);
  centered(l1, 18);
  centered(l2, 38);
  centered(l3, 58);
  oled->sendBuffer();
}

// ---------- agent status ----------
String state = "offline", text = "нет связи с homebox";
long stateTs = 0;
unsigned long lastPoll = 0, lastOk = 0, happyUntil = 0;
char lastErr[80] = "";
unsigned long lastWifiUp = 0;
int lastRssi = 0;
BearSSL::X509List *anchors;
BearSSL::WiFiClientSecure tls;
BearSSL::Session tlsSession;

// Event playback: the server keeps the last few agent events; states shorter
// than the poll interval are replayed, each for at least MIN_SHOW_MS.
const int QMAX = 8;
Event queue[QMAX];
int qn = 0;
uint64_t lastSeen = 0;
unsigned long shownAt = 0;
const unsigned long MIN_SHOW_MS = 1500;

// Last events with their time, for the "what I did" page (double press).
const int HMAX = 8;
Event hist[HMAX];
int hn = 0;
void remember(const Event &e) {
  if (hn == HMAX) { for (int i = 1; i < hn; i++) hist[i - 1] = hist[i]; hn--; }
  hist[hn++] = e;
}

void showEvent(const Event &e) {
  if (state == "working" && e.state == "idle") happyUntil = millis() + 3500;
  state = e.state; text = e.text; stateTs = (long)(e.ms / 1000);
  shownAt = millis();
}

void playQueue() {
  if (qn == 0 || millis() - shownAt < MIN_SHOW_MS) return;
  showEvent(queue[0]);
  for (int i = 1; i < qn; i++) queue[i - 1] = queue[i];
  qn--;
}

// body: lines "ms|state|text", oldest first
bool takeEvents(const String &body) {
  bool any = false, first = lastSeen == 0;
  Event last;
  int pos = 0;
  while (pos < (int)body.length()) {
    int nl = body.indexOf('\n', pos);
    if (nl < 0) nl = body.length();
    String line = body.substring(pos, nl);
    pos = nl + 1;
    int a = line.indexOf('|'), b = line.indexOf('|', a + 1);
    if (a <= 0 || b <= a) continue;
    Event e{strtoull(line.substring(0, a).c_str(), nullptr, 10), line.substring(a + 1, b), line.substring(b + 1)};
    any = true;
    if (e.ms <= lastSeen) continue;
    lastSeen = e.ms;
    remember(e);
    if (first) { last = e; continue; }        // after boot: no replay, just the newest
    if (qn == QMAX) { for (int i = 1; i < qn; i++) queue[i - 1] = queue[i]; qn--; }
    queue[qn++] = e;
  }
  if (first && last.ms) showEvent(last);
  return any;
}

// Raw HTTPS/1.0 GET on a fresh connection (HTTPClient keep-alive misbehaved).
int httpsGet(const char *path, String &body) {
  int code = -1;
  tls.setTimeout(4000);
  IPAddress ip;
  if (!WiFi.hostByName(STATUS_HOST, ip)) return -3;             // DNS failed
  if (!tls.connect(STATUS_HOST, 443)) {
    tls.stop();                                                 // frees the TLS buffers
    tlsSession = BearSSL::Session();                            // a stale session must not block the next try
    return -2;
  }
  tls.print(String("GET ") + path + " HTTP/1.0\r\nHost: " + STATUS_HOST +
            "\r\nAuthorization: Bearer " + STATUS_TOKEN + "\r\nUser-Agent: desk-oled\r\nConnection: close\r\n\r\n");
  String status = tls.readStringUntil('\n');            // HTTP/1.1 200 OK
  int sp = status.indexOf(' ');
  if (sp > 0) code = status.substring(sp + 1).toInt();
  while (tls.connected() || tls.available()) {          // skip headers
    String h = tls.readStringUntil('\n');
    if (h == "\r" || h.length() == 0) break;
  }
  unsigned long t0 = millis();
  while ((tls.connected() || tls.available()) && body.length() < 3500 && millis() - t0 < 4000) {
    while (tls.available() && body.length() < 3500) body += (char)tls.read();
    delay(1);
  }
  tls.stop();
  return code;
}

void poll() {
  lastPoll = millis();
  if (WiFi.status() != WL_CONNECTED) {
    snprintf(lastErr, sizeof lastErr, "нет Wi-Fi");
    static unsigned long w = 0;
    if (millis() - w > 10000) { w = millis(); Serial.printf("[poll] wifi down status=%d\n", WiFi.status()); }
    // Auto-reconnect alone can sit forever after an AP kicked the station:
    // re-associate by hand every 30 s, and reboot if the network stays away.
    static unsigned long downSince = 0, lastKick = 0;
    if (!downSince || millis() - lastWifiUp < 3000) { downSince = millis(); lastKick = millis(); }
    if (millis() - lastKick > 30000) { lastKick = millis(); Serial.println("[poll] wifi kick"); WiFi.disconnect(); WiFi.begin(); }
    if (millis() - downSince > 300000) { Serial.println("[poll] wifi down 5 min: restart"); ESP.restart(); }
    if (millis() - lastOk > 30000) {
      state = "offline";
      // The signal seen just before the drop tells a weak spot from an AP problem.
      text = String("нет Wi-Fi (сигнал был ") + lastRssi + " dBm)";
    }
    return;
  }
  lastWifiUp = millis();
  lastRssi = WiFi.RSSI();
  if (time(nullptr) < 1700000000) { snprintf(lastErr, sizeof lastErr, "нет времени NTP"); return; }
  String body;
  int code = httpsGet(EVENTS_PATH, body);
  bool ok = false;
  if (code == 200) {
    if (takeEvents(body)) {
      lastOk = millis();
      ok = true;
    } else {
      snprintf(lastErr, sizeof lastErr, "bad body len %u", body.length());
    }
  } else {
    char err[64] = "";
    tls.getLastSSLError(err, sizeof err);
    if (code == -3) snprintf(lastErr, sizeof lastErr, "DNS не отвечает");
    else if (code == -2) snprintf(lastErr, sizeof lastErr, "нет соединения %s", err[0] && strncmp(err, "Unknown", 7) ? err : "");
    else snprintf(lastErr, sizeof lastErr, "http %d %s", code, err);
  }
  // Self-healing: a long run of failures with Wi-Fi "connected" means the
  // network stack is wedged (seen after the office AP re-associated).
  static int fails = 0;
  fails = ok ? 0 : fails + 1;
  if (fails == 20) { Serial.println("[poll] 20 fails: Wi-Fi reconnect"); WiFi.disconnect(); WiFi.begin(); }
  if (fails >= 90) { Serial.println("[poll] 90 fails: restart"); ESP.restart(); }
  if (!ok) Serial.printf("[poll] FAIL %s heap=%u wifi=%d\n", lastErr, ESP.getFreeHeap(), WiFi.status());
  static unsigned long hb = 0;
  if (millis() - hb > 15000) { hb = millis(); Serial.printf("[hb] ok=%d heap=%u state=%s\n", ok, ESP.getFreeHeap(), state.c_str()); }
  if (millis() - lastOk > 30000) { state = "offline"; text = String("нет связи: ") + lastErr; }
}

// ---------- eyes ----------
// Each eye is a rounded box; mood changes its height, a lid cut or an arc.
float lookX = 0, lookY = 0, tLookX = 0, tLookY = 0;
unsigned long nextBlink = 0, blinkStart = 0, nextGlance = 0;
int spin = 0;

unsigned long reactUntil = 0, reactStart = 0;
Mood reactMood = NEUTRAL;
String reactText;
int reactVariant = 0;

Mood currentMood() {
  long age = time(nullptr) - stateTs;
  if (millis() < reactUntil) return reactMood;
  if (state == "offline") return SAD;
  if (millis() < happyUntil) return HAPPY;
  if (state == "listening") return WIDE;
  if (state == "working") return FOCUS;
  if (age > 1800) return ASLEEP;
  if (age > 600) return SLEEPY;
  return NEUTRAL;
}

// u8g2 hangs if a rounded box is smaller than twice its radius: clamp it.
void rbox(int x, int y, int w, int h, int r) {
  if (w < 1 || h < 1) return;
  r = min(r, min(w, h) / 2 - 1);
  if (r < 1) oled->drawBox(x, y, w, h); else oled->drawRBox(x, y, w, h, r);
}

void drawEye(int cx, int cy, int w, int h, Mood m, bool left) {
  if (h < 2) h = 2;
  int x = cx - w / 2, y = cy - h / 2;
  oled->setDrawColor(1);
  rbox(x, y, w, h, 8);
  oled->setDrawColor(0);
  if (m == HAPPY) {                       // ^ ^ : cut the lower part with a bigger dark box
    rbox(x - 2, y + h / 3, w + 4, h, 8);
  } else if (m == FOCUS) {                // squint: upper lid
    oled->drawBox(x, y, w, h / 3);
  } else if (m == SAD) {                  // drooping outer corners
    for (int i = 0; i < h / 2; i++) {
      int len = (h / 2 - i) * 2;
      if (left) oled->drawHLine(x, y + i, len); else oled->drawHLine(x + w - len, y + i, len);
    }
  } else if (m == SLEEPY) {               // heavy lids
    oled->drawBox(x, y, w, h / 2);
  } else if (m == ANGRY) {                // brows slanting to the nose
    for (int i = 0; i < h / 2; i++) {
      int len = (h / 2 - i) * 2;
      if (left) oled->drawHLine(x + w - len, y + i, len); else oled->drawHLine(x, y + i, len);
    }
  } else if (m == TICKLE) {               // > <  squeezed shut
    oled->drawBox(x - 1, y - 1, w + 2, h + 2);
    oled->setDrawColor(1);
    int mx = cx, my = cy;
    if (left) { oled->drawLine(x + 4, my - 7, x + w - 4, my); oled->drawLine(x + w - 4, my, x + 4, my + 7);
                oled->drawLine(x + 4, my - 6, x + w - 5, my); oled->drawLine(x + w - 5, my, x + 4, my + 6); }
    else      { oled->drawLine(x + w - 4, my - 7, x + 4, my); oled->drawLine(x + 4, my, x + w - 4, my + 7);
                oled->drawLine(x + w - 4, my - 6, x + 5, my); oled->drawLine(x + 5, my, x + w - 4, my + 6); }
    (void)mx;
  }
  oled->setDrawColor(1);
}

void heart(int cx, int cy, float k) {
  int r = (int)(6 * k);
  oled->drawDisc(cx - r + 1, cy - r / 2, r);
  oled->drawDisc(cx + r - 1, cy - r / 2, r);
  oled->drawTriangle(cx - 2 * r + 1, cy - r / 3, cx + 2 * r - 1, cy - r / 3, cx, cy + (int)(2.2 * r));
}

void squint(int cx, int cy, bool left) {          // > <
  for (int d = 0; d < 2; d++) {
    if (left) { oled->drawLine(cx - 9, cy - 8 + d, cx + 9, cy); oled->drawLine(cx + 9, cy, cx - 9, cy + 8 - d); }
    else      { oled->drawLine(cx + 9, cy - 8 + d, cx - 9, cy); oled->drawLine(cx - 9, cy, cx + 9, cy + 8 - d); }
  }
}

// Tap reactions: short animations, t in seconds since the tap.
void drawReaction() {
  float t = (millis() - reactStart) / 1000.0;
  int L = 64 - 24, R = 64 + 24, cy = 40;
  if (reactMood == ANGRY) {
    int sx = (int)(3 * sin(t * 55));
    drawEye(L + sx, cy, 28, 22, ANGRY, true);
    drawEye(R + sx, cy, 28, 22, ANGRY, false);
    return;
  }
  switch (reactVariant) {
    case 0: {                                    // giggle: > < bouncing and wobbling
      int sx = (int)(4 * sin(t * 28)), sy = -(int)fabs(6 * sin(t * 11));
      squint(L + sx, cy + sy, true); squint(R + sx, cy + sy, false);
      break;
    }
    case 1: {                                    // love: pulsing hearts
      float k = 1.0 + 0.25 * sin(t * 14);
      heart(L, cy - 2, k); heart(R, cy - 2, k);
      break;
    }
    case 2: {                                    // startle: eyes pop big, then settle
      float k = t < 0.25 ? t / 0.25 * 1.5 : 1.0 + 0.5 * exp(-(t - 0.25) * 4) * cos((t - 0.25) * 18);
      int w = (int)(18 * k), h = (int)(20 * k);
      rbox(L - w / 2, cy - h / 2, w, h, 6); rbox(R - w / 2, cy - h / 2, w, h, 6);
      oled->setDrawColor(0);
      oled->drawDisc(L, cy, max(2, w / 5)); oled->drawDisc(R, cy, max(2, w / 5));
      oled->setDrawColor(1);
      break;
    }
    case 3: {                                    // wink: left eye ^, right normal, head tilt
      int tilt = (int)(3 * sin(t * 6));
      drawEye(L, cy - tilt, 28, 22, HAPPY, true);
      drawEye(R, cy + tilt, 28, 24, NEUTRAL, false);
      break;
    }
    default: {                                   // dizzy: spinning pupils in round eyes
      for (int e = 0; e < 2; e++) {
        int cx = e ? R : L;
        oled->drawCircle(cx, cy, 12); oled->drawCircle(cx, cy, 6);
        float a = t * 14 * (e ? -1 : 1);
        oled->drawDisc(cx + (int)(9 * cos(a)), cy + (int)(9 * sin(a)), 2);
      }
    }
  }
}

void drawFace(Mood m) {
  if (m == TICKLE || m == ANGRY) { drawReaction(); return; }
  unsigned long now = millis();
  // blinking
  if (m != ASLEEP && now > nextBlink) { blinkStart = now; nextBlink = now + random(2500, 6000); }
  float blink = 1.0;
  unsigned long bt = now - blinkStart;
  if (bt < 160) blink = fabs((float)bt - 80) / 80.0;
  // where the eyes look
  if (now > nextGlance) {
    nextGlance = now + random(800, 3000);
    if (m == TICKLE || m == ANGRY) { tLookX = random(-3, 4); tLookY = 0; nextGlance = now + 150; }
    else if (m == FOCUS) { tLookX = random(0, 2) ? 10 : -10; tLookY = 2; nextGlance = now + random(300, 900); }
    else if (m == WIDE) { tLookX = 0; tLookY = -2; }
    else { tLookX = random(-9, 10); tLookY = random(-2, 3); }
  }
  lookX += (tLookX - lookX) * 0.35;
  lookY += (tLookY - lookY) * 0.35;

  int w = 28, h = 24;
  if (m == WIDE) { w = 30; h = 30; }
  if (m == HAPPY) h = 22;
  if (m == SAD) h = 20;
  if (m == TICKLE) { h = 22; blink = 1; }
  if (m == ANGRY) { h = 22; }
  int cy = 41 + (int)lookY, dx = (int)lookX;  // blue zone: rows 16..63

  if (m == ASLEEP) {
    oled->drawHLine(64 - 24 - 14, 44, 28);
    oled->drawHLine(64 + 24 - 14, 44, 28);
    oled->setFont(u8g2_font_6x10_tf);
    int z = (now / 600) % 3;
    oled->setCursor(100 + z * 3, 36 - z * 3); oled->print("z");
    if (z > 0) { oled->setCursor(110, 28); oled->print("Z"); }
    return;
  }
  int eh = (int)(h * blink);
  drawEye(64 - 24 + dx, cy, w, eh, m, true);
  drawEye(64 + 24 + dx, cy, w, eh, m, false);
  if (m == FOCUS) {                       // small spinner while working
    spin = (spin + 1) % 8;
    float a = spin * PI / 4;
    oled->drawDisc(122 + (int)(3 * cos(a)), 22 + (int)(3 * sin(a)), 1);
  }
}

// ---------- status line (marquee when long) ----------
int scrollX = 0;
unsigned long scrollPause = 0;
String shownText;

void drawStatusLine() {
  oled->setFont(u8g2_font_6x13_t_cyrillic);
  const String &text = millis() < reactUntil ? reactText : ::text;
  if (text != shownText) { shownText = text; scrollX = 0; scrollPause = millis() + 1500; }
  int w = oled->getUTF8Width(text.c_str());
  // The panel is two-colour: rows 0..15 are yellow, so the line lives there.
  oled->setDrawColor(0);
  oled->drawBox(0, 0, 128, 15);
  oled->setDrawColor(1);
  if (w <= 128) {
    oled->setCursor((128 - w) / 2, 12);
  } else {
    if (millis() > scrollPause) {
      scrollX += 2;
      if (scrollX > w - 128 + 20) { scrollX = 0; scrollPause = millis() + 2000; }
    }
    oled->setCursor(-scrollX, 12);
  }
  oled->print(text);
}

// ---------- FLASH button: tap = tickle, double = log, hold = summary ----------
const uint8_t BTN = 0;
enum Page { FACE, LOG, SUMMARY };
Page page = FACE;
unsigned long pageUntil = 0;
String summary;
bool btnWas = false, longDone = false;
unsigned long btnAt = 0, releasedAt = 0;
int clicks = 0;
unsigned long taps[8];
int tapi = 0;


void onTap() {
  taps[tapi++ % 8] = millis();
  int recent = 0;
  for (int i = 0; i < 8; i++) if (taps[i] && millis() - taps[i] < 4000) recent++;
  reactStart = millis();
  if (recent >= 6) { reactMood = ANGRY; reactText = "ну хватит!"; reactUntil = millis() + 3000; }
  else {
    reactMood = TICKLE;
    reactVariant = random(0, 5);
    static const char *BY[][3] = {{"хи-хи", "щекотно!", "ай-ай"}, {"мур", "люблю тыки", "<3"},
                                  {"ой!", "что такое?!", "испугал!"}, {"подмигну ;)", "хе-хе", "ну ты даёшь"},
                                  {"голова кругом", "уии", "ещё!"}};
    reactText = BY[reactVariant][random(0, 3)];
    reactUntil = millis() + 1800;
  }
  page = FACE;
}

void onDouble() { page = LOG; buildLog(); }

void onHold() {
  page = SUMMARY;
  message("Сводка", "загружаю...", "");
  String body;
  int code = httpsGet(SUMMARY_PATH, body);
  summary = code == 200 ? body : String("Сводка\nошибка ") + code;
  buildSummary();
}

// Edges are caught by an interrupt: the loop blocks for up to a second while it
// polls homebox, and a quick tap would otherwise fall into that gap.
volatile unsigned long isrDownAt = 0, isrUpAt = 0;
volatile bool isrDown = false, isrUp = false;
void IRAM_ATTR btnIsr() {
  unsigned long now = millis();
  if (digitalRead(BTN) == LOW) { if (now - isrUpAt > 25) { isrDownAt = now; isrDown = true; } }
  else if (now - isrDownAt > 25) { isrUpAt = now; isrUp = true; }
}

void readButton() {
  unsigned long now = millis();
  if (isrDown) { isrDown = false; btnAt = isrDownAt; longDone = false; btnWas = true; }
  bool down = digitalRead(BTN) == LOW;
  if (btnWas && down && !longDone && now - btnAt > 700) { longDone = true; clicks = 0; onHold(); }
  if (isrUp) {
    isrUp = false;
    if (btnWas && !longDone) {
      if (page != FACE) { page = FACE; clicks = 0; }   // any press leaves a page
      else { clicks++; releasedAt = isrUpAt; }
    }
    btnWas = false;
  }
  if (clicks == 1 && now - releasedAt > 350) { clicks = 0; onTap(); }
  if (clicks >= 2) { clicks = 0; onDouble(); }
}

// Pages: the title sits in the yellow band, the body is word-wrapped to the
// panel width and scrolls up slowly when it does not fit in the blue area.
const int MAXL = 40;
String pageLines[MAXL];
int pageN = 0, pageScroll = 0;
unsigned long pageScrollAt = 0;
String pageTitle;

void wrapInto(const String &src) {
  oled->setFont(u8g2_font_5x8_t_cyrillic);
  String word, line;
  auto flush = [&]() { if (pageN < MAXL) pageLines[pageN++] = line; line = ""; };
  for (int i = 0; i <= (int)src.length(); i++) {
    char c = i < (int)src.length() ? src[i] : ' ';
    if (c != ' ') { word += c; continue; }
    if (!word.length()) continue;
    String cand = line.length() ? line + " " + word : word;
    if (oled->getUTF8Width(cand.c_str()) <= 126) { line = cand; }
    else {
      if (line.length()) flush();
      line = word;                       // a single over-long word just gets clipped
    }
    word = "";
  }
  if (line.length()) flush();
}

void openPage(const String &title, unsigned long ms) {
  pageTitle = title; pageScroll = 0; pageScrollAt = millis() + 2500;
  // long pages stay open long enough to scroll through twice
  unsigned long scrollMs = (unsigned long)max(0, pageN * 9 - 48) * 70 + 5500;
  pageUntil = millis() + max(ms, 2 * scrollMs);
}

void buildLog() {
  pageN = 0;
  for (int i = hn - 1; i >= 0; i--) {
    time_t t = (time_t)(hist[i].ms / 1000);
    struct tm tm; localtime_r(&t, &tm);
    char hm[8]; snprintf(hm, sizeof hm, "%02d:%02d", tm.tm_hour, tm.tm_min);
    wrapInto(String(hm) + " " + hist[i].text);
  }
  if (!pageN) pageLines[pageN++] = "пока пусто";
  openPage("Что я делал", 20000);
}

void buildSummary() {
  pageN = 0;
  int pos = 0; String title = "Сводка"; bool first = true;
  while (pos < (int)summary.length()) {
    int nl = summary.indexOf('\n', pos);
    if (nl < 0) nl = summary.length();
    String ln = summary.substring(pos, nl); pos = nl + 1;
    if (first) { title = ln; first = false; continue; }
    wrapInto(ln);
  }
  openPage(title, 25000);
}

void drawPage() {
  oled->setFont(u8g2_font_6x13_t_cyrillic);
  centered(pageTitle.c_str(), 12);
  oled->setFont(u8g2_font_5x8_t_cyrillic);
  int total = pageN * 9, view = 48;          // 9 px per line, rows 16..63
  if (total > view && millis() > pageScrollAt) {
    pageScroll++;
    pageScrollAt = millis() + 70;
    if (pageScroll > total - view) { pageScroll = 0; pageScrollAt = millis() + 3000; }
    if (pageScroll == total - view) pageScrollAt = millis() + 2500;
  }
  oled->setClipWindow(0, 16, 127, 63);
  for (int i = 0; i < pageN; i++) {
    int y = 24 + i * 9 - pageScroll;
    if (y < 16 || y > 72) continue;
    oled->setCursor(0, y);
    oled->print(pageLines[i]);
  }
  oled->setMaxClipWindow();
}

// ---------- setup / loop ----------
void setup() {
  Serial.begin(115200);
  pinMode(BTN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(BTN), btnIsr, CHANGE);
  randomSeed(ESP.getCycleCount());
  initDisplay();
  if (!oled) Serial.println("[setup] display not found");
  message("Просыпаюсь...", "", "");

  WiFiManager wm;
  // Office Wi-Fi is slow to associate: retry patiently before opening the portal,
  // and keep the portal short so a flaky network reconnects on the next boot.
  wm.setConnectTimeout(30);
  wm.setConnectRetries(3);
  wm.setConfigPortalTimeout(120);
  WiFi.setAutoReconnect(true);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);  // modem sleep makes some office APs drop the ESP8266
  wm.setAPCallback([](WiFiManager *) { message("Нет Wi-Fi.", "Подключись к сети", "OLED-setup"); });
  if (!wm.autoConnect("OLED-setup")) { message("Wi-Fi не настроен", "перезагрузка..."); delay(3000); ESP.restart(); }

  configTime("<+04>-4", "pool.ntp.org", "time.google.com");
  message("Wi-Fi ок", "синхронизирую время...", "");
  for (int i = 0; i < 40 && time(nullptr) < 1700000000; i++) delay(250);

  anchors = new BearSSL::X509List(TRUST_ANCHORS);
  tls.setTrustAnchors(anchors);
  tls.setSession(&tlsSession);  // resume TLS sessions: reconnects are much cheaper
  tls.setX509Time(time(nullptr));
  poll();
}

void loop() {
  if (!oled) { delay(1000); return; }
  if (millis() - lastPoll > 1000) poll();
  playQueue();
  readButton();
  if (page != FACE && millis() > pageUntil) page = FACE;
  oled->clearBuffer();
  if (page == LOG || page == SUMMARY) drawPage();
  else { drawFace(currentMood()); drawStatusLine(); }
  oled->sendBuffer();
  delay(30);
}
