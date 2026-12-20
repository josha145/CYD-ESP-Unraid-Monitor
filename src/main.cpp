// Unraid Panel — monitor & control an Unraid 7.2+ server from a 2.8" ESP32-32E touch display.
// Talks to the built-in Unraid GraphQL API (http(s)://<server>/graphql) with an API key.

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFiManager.h>
#include <ArduinoJson.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <time.h>
#include <vector>
#include <algorithm>

// ---------- Hardware ----------
#define XPT_IRQ  36
#define XPT_MOSI 32
#define XPT_MISO 39
#define XPT_CLK  25
#define XPT_CS   33

TFT_eSPI tft;
TFT_eSprite spr(&tft);
bool useSprite = false;
SPIClass touchSPI(VSPI);
XPT2046_Touchscreen ts(XPT_CS, XPT_IRQ);
Preferences prefs;

// ---------- Layout ----------
const int SCR_W = 320, SCR_H = 240;
const int HEADER_H = 22;
const int TABS_H = 36;
const int CONTENT_Y = HEADER_H;
const int CONTENT_H = SCR_H - HEADER_H - TABS_H;  // 182
const char* AP_NAME = "UnraidPanel-Setup";

uint16_t C_BG, C_PANEL, C_PANEL2, C_TEXT, C_DIM, C_ACC, C_OK, C_BAD, C_WARN;

// ---------- Config ----------
String cfgUrl, cfgKey, gqlUrl;
bool cfgInvert = false;
struct Cal { bool valid = false; bool swap = false; int x1, x2, y1, y2; } cal;

// ---------- Data ----------
struct Item { String id; String name; String state; bool running; };
struct Disk { String name; String status; int temp; bool hasTemp; bool spinning; };

struct State {
  bool ok = false; String err;
  String hostname = "Unraid";
  String arrayState = "?";
  float cpu = -1, mem = -1;
  double usedKB = 0, totalKB = 0;
  long uptimeSecs = -1;
  std::vector<Disk> disks;
  bool dockerOk = false; String dockerErr; std::vector<Item> containers;
  bool vmsOk = false; String vmsErr; std::vector<Item> vms;
  bool parityOk = false; String parityStatus; float parityProgress = -1;
} S;

enum ActKind { A_NONE, A_DOCKER_START, A_DOCKER_STOP, A_VM_START, A_VM_STOP,
               A_ARRAY_START, A_ARRAY_STOP, A_PARITY_START, A_PARITY_CANCEL };
struct Action { ActKind kind = A_NONE; String id; String label; };

SemaphoreHandle_t mtx;
Action pending;
volatile bool dataDirty = true;
volatile bool forceAll = true;
String toastMsg; uint32_t toastUntil = 0;

void lock()   { xSemaphoreTake(mtx, portMAX_DELAY); }
void unlock() { xSemaphoreGive(mtx); }

// ---------- UI state ----------
enum Tab { T_OVERVIEW, T_DOCKER, T_VMS, T_ARRAY };
enum Modal { M_NONE, M_CONFIRM, M_SETTINGS };
enum BtnType { B_TAB, B_HEADER, B_ITEM, B_PREV, B_NEXT, B_ARRAY, B_PARITY,
               B_OK, B_CANCEL, B_SET_PORTAL, B_SET_CAL, B_SET_INVERT };
struct Btn { int16_t x, y, w, h; BtnType t; int16_t idx; };
std::vector<Btn> btns;
Tab tab = T_OVERVIEW;
Modal modal = M_NONE;
Action confirmAct; String confirmText, confirmSub;
int pageDocker = 0, pageVms = 0, pageDisks = 0;
bool uiDirty = true;
bool wantCalibrate = false;
const int ROWS_PER_PAGE = 5;
const int DISK_ROWS = 7;

// =====================================================================
// Helpers
// =====================================================================
void initColors() {
  C_BG     = tft.color565(14, 16, 20);
  C_PANEL  = tft.color565(34, 38, 46);
  C_PANEL2 = tft.color565(56, 62, 74);
  C_TEXT   = TFT_WHITE;
  C_DIM    = tft.color565(150, 156, 168);
  C_ACC    = tft.color565(241, 90, 44);   // Unraid orange
  C_OK     = tft.color565(60, 200, 110);
  C_BAD    = tft.color565(230, 70, 70);
  C_WARN   = tft.color565(240, 190, 40);
}

String fitText(TFT_eSPI* g, String s, int maxW, int font) {
  if (g->textWidth(s, font) <= maxW) return s;
  while (s.length() > 1 && g->textWidth(s + "..", font) > maxW) s.remove(s.length() - 1);
  return s + "..";
}

double toNum(JsonVariantConst v) {
  if (v.is<const char*>()) return atof(v.as<const char*>());
  return v.as<double>();
}

String fmtUptime(long s) {
  if (s < 0) return "--";
  long d = s / 86400, h = (s % 86400) / 3600, m = (s % 3600) / 60;
  char b[24];
  if (d > 0) snprintf(b, sizeof(b), "%ldd %ldh", d, h);
  else       snprintf(b, sizeof(b), "%ldh %ldm", h, m);
  return String(b);
}

uint16_t pctColor(float p) { return p < 70 ? C_OK : (p < 90 ? C_WARN : C_BAD); }

void setToast(const String& m, uint32_t ms = 3500) { toastMsg = m; toastUntil = millis() + ms; }

void addBtn(int x, int y, int w, int h, BtnType t, int idx = 0) {
  btns.push_back({(int16_t)x, (int16_t)y, (int16_t)w, (int16_t)h, t, (int16_t)idx});
}

// Draw a button inside the content area (local coords) and register it in screen coords
void cBtn(TFT_eSPI* g, int x, int y, int w, int h, const String& label, uint16_t bg, uint16_t fg,
          BtnType t, int idx = 0) {
  g->fillRoundRect(x, y, w, h, 5, bg);
  g->setTextColor(fg);
  g->setTextDatum(MC_DATUM);
  g->drawString(label, x + w / 2, y + h / 2 + 1, 2);
  addBtn(x, y + CONTENT_Y, w, h, t, idx);
}

// =====================================================================
// Config / prefs
// =====================================================================
void loadConfig() {
  prefs.begin("upanel", true);
  cfgUrl = prefs.getString("url", "");
  cfgKey = prefs.getString("key", "");
  cfgInvert = prefs.getBool("inv", false);
  cal.valid = prefs.getBool("cal", false);
  cal.swap = prefs.getBool("cswap", false);
  cal.x1 = prefs.getInt("cx1", 0); cal.x2 = prefs.getInt("cx2", 1);
  cal.y1 = prefs.getInt("cy1", 0); cal.y2 = prefs.getInt("cy2", 1);
  prefs.end();
}

void computeGqlUrl() {
  String u = cfgUrl; u.trim();
  if (u.length() && !u.startsWith("http://") && !u.startsWith("https://")) u = "http://" + u;
  while (u.endsWith("/")) u.remove(u.length() - 1);
  if (!u.endsWith("/graphql")) u += "/graphql";
  gqlUrl = u;
}

// =====================================================================
// Touch
// =====================================================================
bool readRawAvg(int& rx, int& ry) {
  uint32_t t0 = millis();
  while (!ts.touched()) { if (millis() - t0 > 60000) return false; delay(10); }
  delay(60);
  long sx = 0, sy = 0; int n = 0;
  for (int i = 0; i < 20 && n < 12; i++) {
    if (ts.touched()) { TS_Point p = ts.getPoint(); if (p.z > 200) { sx += p.x; sy += p.y; n++; } }
    delay(10);
  }
  while (ts.touched()) delay(10);
  delay(150);
  if (n == 0) return false;
  rx = sx / n; ry = sy / n;
  return true;
}

void drawCross(int x, int y, uint16_t c) {
  tft.drawLine(x - 10, y, x + 10, y, c);
  tft.drawLine(x, y - 10, x, y + 10, c);
  tft.drawCircle(x, y, 4, c);
}

void calibrate() {
  const int px[3] = {20, 300, 20}, py[3] = {20, 20, 220};
  int rx[3], ry[3];
  for (;;) {
    bool good = true;
    for (int i = 0; i < 3 && good; i++) {
      tft.fillScreen(C_BG);
      tft.setTextColor(C_TEXT); tft.setTextDatum(MC_DATUM);
      tft.drawString("Touch calibration", 160, 100, 4);
      tft.setTextColor(C_DIM);
      tft.drawString("Tap the centre of the cross (use the stylus)", 160, 135, 2);
      drawCross(px[i], py[i], C_ACC);
      good = readRawAvg(rx[i], ry[i]);
    }
    if (!good) continue;
    int dxx = abs(rx[1] - rx[0]), dxy = abs(ry[1] - ry[0]);
    cal.swap = dxy > dxx;
    if (!cal.swap) { cal.x1 = rx[0]; cal.x2 = rx[1]; cal.y1 = ry[0]; cal.y2 = ry[2]; }
    else           { cal.x1 = ry[0]; cal.x2 = ry[1]; cal.y1 = rx[0]; cal.y2 = rx[2]; }
    if (abs(cal.x2 - cal.x1) < 400 || abs(cal.y2 - cal.y1) < 400) {
      tft.fillScreen(C_BG); tft.setTextColor(C_BAD); tft.setTextDatum(MC_DATUM);
      tft.drawString("That didn't look right - again", 160, 120, 2);
      delay(1500);
      continue;
    }
    break;
  }
  cal.valid = true;
  prefs.begin("upanel", false);
  prefs.putBool("cal", true); prefs.putBool("cswap", cal.swap);
  prefs.putInt("cx1", cal.x1); prefs.putInt("cx2", cal.x2);
  prefs.putInt("cy1", cal.y1); prefs.putInt("cy2", cal.y2);
  prefs.end();
}

bool getTouch(int& x, int& y) {
  if (!ts.touched()) return false;
  TS_Point p = ts.getPoint();
  if (p.z < 200) return false;
  int rx = cal.swap ? p.y : p.x;
  int ry = cal.swap ? p.x : p.y;
  x = 20 + (long)(rx - cal.x1) * 280 / (cal.x2 - cal.x1);
  y = 20 + (long)(ry - cal.y1) * 200 / (cal.y2 - cal.y1);
  x = constrain(x, 0, SCR_W - 1);
  y = constrain(y, 0, SCR_H - 1);
  return true;
}

// =====================================================================
// Unraid GraphQL
// =====================================================================
WiFiClient plainClient;
WiFiClientSecure secureClient;

bool gql(const char* query, const String& id, JsonDocument& out, String& err, uint32_t timeoutMs) {
  String body;
  {
    JsonDocument req;
    req["query"] = query;
    if (id.length()) req["variables"]["id"] = id;
    serializeJson(req, body);
  }
  HTTPClient http;
  bool okBegin = gqlUrl.startsWith("https://") ? http.begin(secureClient, gqlUrl)
                                               : http.begin(plainClient, gqlUrl);
  if (!okBegin) { err = "Bad URL"; return false; }
  http.setTimeout(timeoutMs);
  http.setConnectTimeout(5000);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("x-api-key", cfgKey);
  int code = http.POST(body);
  if (code <= 0) { err = http.errorToString(code); http.end(); return false; }
  String payload = http.getString();
  http.end();
  if (code == 301 || code == 302 || code == 307 || code == 308) {
    err = "Redirected - try https:// URL"; return false;
  }
  DeserializationError de = deserializeJson(out, payload);
  if (de) { err = "HTTP " + String(code) + " / bad JSON"; return false; }
  if (out["data"].isNull()) {
    const char* m = out["errors"][0]["message"] | (const char*)nullptr;
    if (!m) m = out["message"] | (const char*)nullptr;
    err = m ? String(m) : ("HTTP " + String(code));
    return false;
  }
  return true;
}

long parseUptime(const char* up) {
  if (!up || !*up) return -1;
  if (strchr(up, 'T')) {  // ISO boot time
    struct tm t = {};
    if (sscanf(up, "%d-%d-%dT%d:%d:%d", &t.tm_year, &t.tm_mon, &t.tm_mday,
               &t.tm_hour, &t.tm_min, &t.tm_sec) != 6) return -1;
    t.tm_year -= 1900; t.tm_mon -= 1;
    time_t boot = mktime(&t);   // TZ is UTC
    time_t now = time(nullptr);
    if (now < 1700000000) return -1;  // NTP not synced yet
    return (long)(now - boot);
  }
  return atol(up);
}

void addDisks(std::vector<Disk>& v, JsonVariantConst arr) {
  for (JsonVariantConst d : arr.as<JsonArrayConst>()) {
    Disk k;
    k.name = d["name"] | "?";
    String st = d["status"] | "";
    if (st.startsWith("DISK_")) st = st.substring(5);
    k.status = st;
    k.hasTemp = !d["temp"].isNull();
    k.temp = d["temp"] | 0;
    k.spinning = d["isSpinning"] | true;
    v.push_back(k);
  }
}

const char* Q_CORE =
  "query{info{os{hostname uptime}}metrics{cpu{percentTotal}memory{percentTotal}}"
  "array{state capacity{kilobytes{used total}}"
  "parities{name status temp isSpinning}disks{name status temp isSpinning}"
  "caches{name status temp isSpinning}}}";
const char* Q_DOCKER = "query{docker{containers(skipCache:true){id names state}}}";
const char* Q_VMS    = "query{vms{domains{id name state}}}";
const char* Q_PARITY = "query{array{parityCheckStatus{status progress}}}";

void fetchCore() {
  JsonDocument d; String err;
  bool ok = gql(Q_CORE, "", d, err, 10000);
  lock();
  S.ok = ok; S.err = err;
  if (ok) {
    JsonVariantConst data = d["data"].as<JsonVariantConst>();
    S.hostname = data["info"]["os"]["hostname"] | "Unraid";
    S.uptimeSecs = parseUptime(data["info"]["os"]["uptime"] | "");
    S.cpu = data["metrics"]["cpu"]["percentTotal"] | -1.0f;
    S.mem = data["metrics"]["memory"]["percentTotal"] | -1.0f;
    S.arrayState = data["array"]["state"] | "?";
    S.usedKB = toNum(data["array"]["capacity"]["kilobytes"]["used"]);
    S.totalKB = toNum(data["array"]["capacity"]["kilobytes"]["total"]);
    S.disks.clear();
    addDisks(S.disks, data["array"]["parities"]);
    addDisks(S.disks, data["array"]["disks"]);
    addDisks(S.disks, data["array"]["caches"]);
  }
  dataDirty = true;
  unlock();
}

bool byName(const Item& a, const Item& b) {
  String x = a.name, y = b.name; x.toLowerCase(); y.toLowerCase();
  return x < y;
}

void fetchDocker() {
  JsonDocument d; String err;
  bool ok = gql(Q_DOCKER, "", d, err, 10000);
  std::vector<Item> v;
  if (ok) {
    for (JsonVariantConst c : d["data"]["docker"]["containers"].as<JsonArrayConst>()) {
      Item it;
      it.id = c["id"] | "";
      String n = c["names"][0] | "?";
      if (n.startsWith("/")) n = n.substring(1);
      it.name = n;
      it.state = c["state"] | "?";
      it.running = it.state == "RUNNING";
      v.push_back(it);
    }
    std::sort(v.begin(), v.end(), byName);
  }
  lock();
  S.dockerOk = ok; S.dockerErr = err;
  if (ok) S.containers = v;
  dataDirty = true;
  unlock();
}

void fetchVms() {
  JsonDocument d; String err;
  bool ok = gql(Q_VMS, "", d, err, 10000);
  std::vector<Item> v;
  if (ok) {
    for (JsonVariantConst c : d["data"]["vms"]["domains"].as<JsonArrayConst>()) {
      Item it;
      it.id = c["id"] | "";
      it.name = c["name"] | "?";
      it.state = c["state"] | "?";
      it.running = it.state == "RUNNING" || it.state == "PAUSED" || it.state == "IDLE";
      v.push_back(it);
    }
    std::sort(v.begin(), v.end(), byName);
  }
  lock();
  S.vmsOk = ok; S.vmsErr = err;
  if (ok) S.vms = v;
  dataDirty = true;
  unlock();
}

void fetchParity() {
  JsonDocument d; String err;
  bool ok = gql(Q_PARITY, "", d, err, 10000);
  lock();
  S.parityOk = ok;
  if (ok) {
    S.parityStatus = d["data"]["array"]["parityCheckStatus"]["status"] | "?";
    S.parityProgress = d["data"]["array"]["parityCheckStatus"]["progress"] | -1.0f;
  }
  dataDirty = true;
  unlock();
}

void runAction(const Action& a) {
  const char* q = nullptr;
  switch (a.kind) {
    case A_DOCKER_START: q = "mutation($id:PrefixedID!){docker{start(id:$id){id state}}}"; break;
    case A_DOCKER_STOP:  q = "mutation($id:PrefixedID!){docker{stop(id:$id){id state}}}"; break;
    case A_VM_START:     q = "mutation($id:PrefixedID!){vm{start(id:$id)}}"; break;
    case A_VM_STOP:      q = "mutation($id:PrefixedID!){vm{stop(id:$id)}}"; break;
    case A_ARRAY_START:  q = "mutation{array{setState(input:{desiredState:START}){state}}}"; break;
    case A_ARRAY_STOP:   q = "mutation{array{setState(input:{desiredState:STOP}){state}}}"; break;
    case A_PARITY_START: q = "mutation{parityCheck{start(correct:false)}}"; break;
    case A_PARITY_CANCEL:q = "mutation{parityCheck{cancel}}"; break;
    default: return;
  }
  JsonDocument d; String err;
  bool ok = gql(q, a.id, d, err, 60000);
  lock();
  setToast(ok ? ("Done: " + a.label) : ("Failed: " + err), ok ? 3000 : 6000);
  dataDirty = true;
  unlock();
}

void fetcherTask(void*) {
  uint32_t lastCore = 0, lastSlow = 0;
  bool first = true;
  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      lock(); S.ok = false; S.err = "WiFi disconnected"; dataDirty = true; unlock();
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    Action a; bool has = false;
    lock();
    if (pending.kind != A_NONE) { a = pending; pending = Action(); has = true; }
    unlock();
    if (has) { runAction(a); forceAll = true; }

    uint32_t now = millis();
    bool all = forceAll; forceAll = false;
    if (first || all || now - lastCore >= 5000) { fetchCore(); lastCore = millis(); }
    if (first || all || now - lastSlow >= 15000) {
      fetchDocker(); fetchVms(); fetchParity(); lastSlow = millis();
    }
    first = false;
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// =====================================================================
// Drawing
// =====================================================================
void drawHeader() {
  tft.fillRect(0, 0, SCR_W, HEADER_H, C_PANEL);
  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(C_ACC);
  tft.drawString(fitText(&tft, S.hostname, 130, 2), 6, HEADER_H / 2 + 1, 2);

  String as = S.arrayState;
  uint16_t ac = as == "STARTED" ? C_OK : (as == "STOPPED" ? C_BAD : C_WARN);
  int aw = tft.textWidth(as, 1) + 12;
  tft.fillRoundRect(150, 4, aw, 14, 4, ac);
  tft.setTextColor(TFT_BLACK); tft.setTextDatum(MC_DATUM);
  tft.drawString(as, 150 + aw / 2, 11, 1);

  // status dot + RSSI
  tft.fillCircle(SCR_W - 10, HEADER_H / 2, 4, S.ok ? C_OK : C_BAD);
  tft.setTextColor(C_DIM); tft.setTextDatum(MR_DATUM);
  String r = WiFi.status() == WL_CONNECTED ? String(WiFi.RSSI()) + "dBm" : "no wifi";
  tft.drawString(r, SCR_W - 20, HEADER_H / 2 + 1, 1);
  addBtn(0, 0, SCR_W, HEADER_H, B_HEADER);
}

void drawTabs() {
  const char* names[4] = {"Overview", "Docker", "VMs", "Array"};
  int y = SCR_H - TABS_H;
  tft.fillRect(0, y, SCR_W, TABS_H, C_PANEL);
  for (int i = 0; i < 4; i++) {
    int x = i * 80;
    bool sel = i == (int)tab;
    if (sel) tft.fillRect(x, y, 80, 3, C_ACC);
    tft.setTextColor(sel ? C_TEXT : C_DIM);
    tft.setTextDatum(MC_DATUM);
    tft.drawString(names[i], x + 40, y + TABS_H / 2 + 2, 2);
    addBtn(x, y, 80, TABS_H, B_TAB, i);
  }
}

void drawBar(TFT_eSPI* g, int y, const char* label, float pct, const String& right) {
  g->setTextDatum(ML_DATUM); g->setTextColor(C_DIM);
  g->drawString(label, 8, y + 7, 2);
  int bx = 62, bw = 170, bh = 14;
  g->fillRoundRect(bx, y, bw, bh, 4, C_PANEL2);
  if (pct >= 0) {
    int w = (int)(bw * min(pct, 100.0f) / 100.0f);
    if (w > 0) g->fillRoundRect(bx, y, max(w, 8), bh, 4, pctColor(pct));
  }
  g->setTextDatum(MR_DATUM); g->setTextColor(C_TEXT);
  g->drawString(right, 314, y + 7, 2);
}

void drawTile(TFT_eSPI* g, int x, int y, const char* label, const String& val, uint16_t vc) {
  g->fillRoundRect(x, y, 100, 40, 5, C_PANEL);
  g->setTextDatum(TL_DATUM); g->setTextColor(C_DIM);
  g->drawString(label, x + 6, y + 4, 1);
  g->setTextColor(vc);
  g->drawString(fitText(g, val, 90, 2), x + 6, y + 18, 2);
}

void drawCenteredMsg(TFT_eSPI* g, const String& a, const String& b, uint16_t ca) {
  g->setTextDatum(MC_DATUM);
  g->setTextColor(ca);
  g->drawString(a, SCR_W / 2, CONTENT_H / 2 - 16, 4);
  g->setTextColor(C_DIM);
  g->drawString(fitText(g, b, 300, 2), SCR_W / 2, CONTENT_H / 2 + 14, 2);
}

void drawOverview(TFT_eSPI* g) {
  if (!S.ok) {
    drawCenteredMsg(g, "Can't reach Unraid", S.err.length() ? S.err : String("Connecting..."), C_BAD);
    g->setTextColor(C_DIM); g->setTextDatum(MC_DATUM);
    g->drawString(fitText(g, gqlUrl, 300, 1), SCR_W / 2, CONTENT_H / 2 + 36, 1);
    return;
  }
  drawBar(g, 8, "CPU", S.cpu, S.cpu >= 0 ? String((int)round(S.cpu)) + "%" : String("--"));
  drawBar(g, 32, "RAM", S.mem, S.mem >= 0 ? String((int)round(S.mem)) + "%" : String("--"));
  float ap = S.totalKB > 0 ? (float)(S.usedKB * 100.0 / S.totalKB) : -1;
  drawBar(g, 56, "Array", ap, ap >= 0 ? String((int)round(ap)) + "%" : String("--"));
  char cap[48];
  const double TB = 1024.0 * 1024.0 * 1024.0;
  snprintf(cap, sizeof(cap), "%.1f of %.1f TB used", S.usedKB / TB, S.totalKB / TB);
  g->setTextDatum(TL_DATUM); g->setTextColor(C_DIM);
  g->drawString(cap, 62, 75, 1);

  // hottest disk
  String hot = "--"; uint16_t hc = C_TEXT; int maxT = -1;
  for (auto& d : S.disks) if (d.hasTemp && d.temp > maxT) { maxT = d.temp; hot = d.name + " " + String(d.temp) + "C"; }
  if (maxT >= 50) hc = C_BAD; else if (maxT >= 45) hc = C_WARN;

  int dr = 0; for (auto& c : S.containers) if (c.running) dr++;
  int vr = 0; for (auto& v : S.vms) if (v.running) vr++;

  String par = "n/a";
  uint16_t pc = C_TEXT;
  if (S.parityOk) {
    par = S.parityStatus;
    if (S.parityStatus == "RUNNING" && S.parityProgress >= 0) { par = "Run " + String((int)S.parityProgress) + "%"; pc = C_WARN; }
    else if (S.parityStatus == "PAUSED") pc = C_WARN;
    else if (S.parityStatus == "FAILED") pc = C_BAD;
  }

  drawTile(g, 6,   92, "UPTIME", fmtUptime(S.uptimeSecs), C_TEXT);
  drawTile(g, 110, 92, "HOTTEST DISK", hot, hc);
  drawTile(g, 214, 92, "PARITY", par, pc);
  drawTile(g, 6,   136, "DOCKER", S.dockerOk ? String(dr) + "/" + String(S.containers.size()) + " up" : String("n/a"), C_TEXT);
  drawTile(g, 110, 136, "VMS", S.vmsOk ? String(vr) + "/" + String(S.vms.size()) + " up" : String("n/a"), C_TEXT);
  drawTile(g, 214, 136, "DISKS", String(S.disks.size()), C_TEXT);
}

void drawItemList(TFT_eSPI* g, const std::vector<Item>& items, bool ok, const String& err,
                  int& page, const char* emptyMsg) {
  if (!ok) { drawCenteredMsg(g, "Unavailable", err, C_WARN); return; }
  if (items.empty()) { drawCenteredMsg(g, emptyMsg, "", C_DIM); return; }
  int pages = (items.size() + ROWS_PER_PAGE - 1) / ROWS_PER_PAGE;
  page = constrain(page, 0, pages - 1);
  for (int r = 0; r < ROWS_PER_PAGE; r++) {
    int i = page * ROWS_PER_PAGE + r;
    if (i >= (int)items.size()) break;
    const Item& it = items[i];
    int y = 4 + r * 29;
    g->fillRoundRect(4, y, 312, 26, 4, C_PANEL);
    uint16_t dc = it.running ? (it.state == "PAUSED" ? C_WARN : C_OK) : C_DIM;
    g->fillCircle(16, y + 13, 5, dc);
    g->setTextDatum(ML_DATUM); g->setTextColor(C_TEXT);
    g->drawString(fitText(g, it.name, 210, 2), 28, y + 14, 2);
    cBtn(g, 248, y + 2, 64, 22, it.running ? "Stop" : "Start",
         it.running ? C_BAD : C_OK, TFT_BLACK, B_ITEM, i);
  }
  int ny = CONTENT_H - 32;
  if (page > 0)         cBtn(g, 4, ny, 70, 28, "< Prev", C_PANEL2, C_TEXT, B_PREV);
  if (page < pages - 1) cBtn(g, 246, ny, 70, 28, "Next >", C_PANEL2, C_TEXT, B_NEXT);
  g->setTextDatum(MC_DATUM); g->setTextColor(C_DIM);
  g->drawString(String(page + 1) + " / " + String(pages), SCR_W / 2, ny + 14, 2);
}

void drawArray(TFT_eSPI* g) {
  int pages = max(1, (int)((S.disks.size() + DISK_ROWS - 1) / DISK_ROWS));
  pageDisks = constrain(pageDisks, 0, pages - 1);
  if (S.disks.empty()) {
    g->setTextDatum(MC_DATUM); g->setTextColor(C_DIM);
    g->drawString(S.ok ? "No disks reported" : "No data", SCR_W / 2, 60, 2);
  }
  for (int r = 0; r < DISK_ROWS; r++) {
    int i = pageDisks * DISK_ROWS + r;
    if (i >= (int)S.disks.size()) break;
    const Disk& d = S.disks[i];
    int y = 3 + r * 20;
    if (r % 2 == 0) g->fillRect(0, y, SCR_W, 20, C_PANEL);
    g->setTextDatum(ML_DATUM);
    g->setTextColor(C_TEXT);
    g->drawString(fitText(g, d.name, 100, 2), 8, y + 10, 2);
    g->setTextColor(d.status == "OK" ? C_OK : C_WARN);
    g->drawString(fitText(g, d.status, 90, 2), 120, y + 10, 2);
    String t = d.hasTemp && d.temp > 0 ? String(d.temp) + "C" : String("--");
    uint16_t tc = !d.hasTemp ? C_DIM : (d.temp >= 50 ? C_BAD : (d.temp >= 45 ? C_WARN : C_TEXT));
    g->setTextColor(tc);
    g->drawString(t, 220, y + 10, 2);
    g->setTextColor(C_DIM);
    g->drawString(d.spinning ? "" : "zz", 280, y + 10, 2);
  }
  int by = CONTENT_H - 34;
  if (pageDisks > 0)         cBtn(g, 4, by, 40, 30, "<", C_PANEL2, C_TEXT, B_PREV);
  if (pageDisks < pages - 1) cBtn(g, 48, by, 40, 30, ">", C_PANEL2, C_TEXT, B_NEXT);
  bool started = S.arrayState == "STARTED";
  cBtn(g, 94, by, 108, 30, started ? "Stop array" : "Start array",
       started ? C_BAD : C_OK, TFT_BLACK, B_ARRAY);
  bool parRun = S.parityStatus == "RUNNING" || S.parityStatus == "PAUSED";
  cBtn(g, 208, by, 108, 30, parRun ? "Cancel check" : "Parity check",
       parRun ? C_WARN : C_PANEL2, parRun ? TFT_BLACK : C_TEXT, B_PARITY);
}

void drawToast(TFT_eSPI* g) {
  if (!toastUntil || millis() > toastUntil) return;
  int h = 24, y = CONTENT_H - h - 2;
  g->fillRoundRect(10, y, 300, h, 6, C_ACC);
  g->setTextDatum(MC_DATUM); g->setTextColor(TFT_BLACK);
  g->drawString(fitText(g, toastMsg, 290, 2), SCR_W / 2, y + h / 2 + 1, 2);
}

void drawModal(TFT_eSPI* g) {
  if (modal == M_NONE) return;
  btns.clear();   // only modal buttons are active
  g->fillRoundRect(16, 8, 288, CONTENT_H - 16, 8, C_PANEL2);
  g->drawRoundRect(16, 8, 288, CONTENT_H - 16, 8, C_ACC);
  g->setTextDatum(MC_DATUM);
  if (modal == M_CONFIRM) {
    g->setTextColor(C_TEXT);
    g->drawString(fitText(g, confirmText, 270, 4), SCR_W / 2, 50, 4);
    g->setTextColor(C_WARN);
    g->drawString(fitText(g, confirmSub, 270, 2), SCR_W / 2, 84, 2);
    cBtn(g, 32, 118, 120, 40, "Cancel", C_PANEL, C_TEXT, B_CANCEL);
    cBtn(g, 168, 118, 120, 40, "Confirm", C_ACC, TFT_BLACK, B_OK);
  } else {
    g->setTextColor(C_TEXT);
    g->drawString("Settings", SCR_W / 2, 26, 2);
    cBtn(g, 32, 42, 256, 30, "WiFi / server setup", C_PANEL, C_TEXT, B_SET_PORTAL);
    cBtn(g, 32, 78, 256, 30, "Recalibrate touch", C_PANEL, C_TEXT, B_SET_CAL);
    cBtn(g, 32, 114, 124, 30, "Invert colours", C_PANEL, C_TEXT, B_SET_INVERT);
    cBtn(g, 164, 114, 124, 30, "Close", C_ACC, TFT_BLACK, B_CANCEL);
    g->setTextColor(C_DIM);
    g->drawString(WiFi.localIP().toString() + "   heap " + String(ESP.getFreeHeap() / 1024) + "k",
                  SCR_W / 2, 158, 1);
  }
}

void redraw() {
  btns.clear();
  lock();
  drawHeader();
  drawTabs();
  TFT_eSPI* g;
  if (useSprite) { spr.fillSprite(C_BG); g = &spr; }
  else { tft.setViewport(0, CONTENT_Y, SCR_W, CONTENT_H); tft.fillScreen(C_BG); g = &tft; }
  switch (tab) {
    case T_OVERVIEW: drawOverview(g); break;
    case T_DOCKER:   drawItemList(g, S.containers, S.dockerOk, S.dockerErr, pageDocker, "No containers"); break;
    case T_VMS:      drawItemList(g, S.vms, S.vmsOk, S.vmsErr, pageVms, "No VMs"); break;
    case T_ARRAY:    drawArray(g); break;
  }
  drawToast(g);
  drawModal(g);
  unlock();
  if (useSprite) spr.pushSprite(0, CONTENT_Y);
  else tft.resetViewport();
}

// =====================================================================
// Input handling
// =====================================================================
void askConfirm(ActKind k, const String& id, const String& label, const String& text, const String& sub) {
  confirmAct.kind = k; confirmAct.id = id; confirmAct.label = label;
  confirmText = text; confirmSub = sub;
  modal = M_CONFIRM;
}

void onTap(int x, int y) {
  for (int i = btns.size() - 1; i >= 0; i--) {
    const Btn& b = btns[i];
    if (x < b.x || x >= b.x + b.w || y < b.y || y >= b.y + b.h) continue;
    lock();
    switch (b.t) {
      case B_TAB:    tab = (Tab)b.idx; break;
      case B_HEADER: modal = M_SETTINGS; break;
      case B_PREV:
        if (tab == T_DOCKER) pageDocker--; else if (tab == T_VMS) pageVms--; else pageDisks--;
        break;
      case B_NEXT:
        if (tab == T_DOCKER) pageDocker++; else if (tab == T_VMS) pageVms++; else pageDisks++;
        break;
      case B_ITEM: {
        const std::vector<Item>& v = tab == T_DOCKER ? S.containers : S.vms;
        if (b.idx < (int)v.size()) {
          const Item& it = v[b.idx];
          bool dock = tab == T_DOCKER;
          ActKind k = dock ? (it.running ? A_DOCKER_STOP : A_DOCKER_START)
                           : (it.running ? A_VM_STOP : A_VM_START);
          String verb = it.running ? "Stop" : "Start";
          askConfirm(k, it.id, verb + " " + it.name, verb + " " + it.name + "?",
                     dock ? "Docker container" : "Virtual machine");
        }
        break;
      }
      case B_ARRAY:
        if (S.arrayState == "STARTED")
          askConfirm(A_ARRAY_STOP, "", "stop array", "Stop the array?", "Stops ALL Docker containers & VMs");
        else
          askConfirm(A_ARRAY_START, "", "start array", "Start the array?", "Docker & VMs will autostart");
        break;
      case B_PARITY:
        if (S.parityStatus == "RUNNING" || S.parityStatus == "PAUSED")
          askConfirm(A_PARITY_CANCEL, "", "cancel parity", "Cancel parity check?", "Progress will be lost");
        else
          askConfirm(A_PARITY_START, "", "parity check", "Start parity check?", "Read-only check (no corrections)");
        break;
      case B_OK:
        pending = confirmAct;
        setToast("Working: " + confirmAct.label + "...", 60000);
        modal = M_NONE;
        break;
      case B_CANCEL: modal = M_NONE; break;
      case B_SET_PORTAL:
        prefs.begin("upanel", false); prefs.putBool("portal", true); prefs.end();
        unlock();
        tft.fillScreen(C_BG);
        ESP.restart();
        return;
      case B_SET_CAL: modal = M_NONE; wantCalibrate = true; break;
      case B_SET_INVERT:
        cfgInvert = !cfgInvert;
        tft.invertDisplay(cfgInvert);
        prefs.begin("upanel", false); prefs.putBool("inv", cfgInvert); prefs.end();
        break;
    }
    unlock();
    uiDirty = true;
    return;
  }
}

void handleTouch() {
  static bool wasDown = false;
  static uint32_t lastTap = 0;
  int x, y;
  bool down = getTouch(x, y);
  if (down && !wasDown && millis() - lastTap > 250) {
    lastTap = millis();
    onTap(x, y);
  }
  wasDown = down;
}

// =====================================================================
// WiFi / setup portal
// =====================================================================
bool paramsSaved = false;
void onSaveParams() { paramsSaved = true; }

void onPortalStart(WiFiManager*) {
  tft.fillScreen(C_BG);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(C_ACC);
  tft.drawString("Setup mode", 160, 40, 4);
  tft.setTextColor(C_TEXT);
  tft.drawString("1. On your phone, join WiFi:", 160, 85, 2);
  tft.setTextColor(C_WARN);
  tft.drawString(AP_NAME, 160, 108, 4);
  tft.setTextColor(C_TEXT);
  tft.drawString("2. Open http://192.168.4.1 if no page pops up", 160, 140, 2);
  tft.drawString("3. Pick your WiFi, enter Unraid URL + API key", 160, 162, 2);
  tft.setTextColor(C_DIM);
  tft.drawString("URL example: http://192.168.1.10", 160, 196, 2);
}

void connectWiFi(bool forcePortal) {
  WiFiManager wm;
  WiFiManagerParameter pUrl("url", "Unraid URL (e.g. http://192.168.1.10 or https://tower.local)",
                            cfgUrl.c_str(), 120);
  WiFiManagerParameter pKey("key", "Unraid API key", cfgKey.c_str(), 200);
  wm.addParameter(&pUrl);
  wm.addParameter(&pKey);
  wm.setTitle("Unraid Panel");
  wm.setSaveParamsCallback(onSaveParams);
  wm.setAPCallback(onPortalStart);
  wm.setConnectTimeout(20);

  bool ok;
  if (forcePortal || cfgUrl.isEmpty() || cfgKey.isEmpty()) {
    wm.setConfigPortalTimeout(0);
    ok = wm.startConfigPortal(AP_NAME);
  } else {
    wm.setConfigPortalTimeout(180);
    ok = wm.autoConnect(AP_NAME);
  }

  String nu = pUrl.getValue(), nk = pKey.getValue();
  nu.trim(); nk.trim();
  if ((nu.length() && nu != cfgUrl) || (nk.length() && nk != cfgKey)) {
    if (nu.length()) cfgUrl = nu;
    if (nk.length()) cfgKey = nk;
    prefs.begin("upanel", false);
    prefs.putString("url", cfgUrl);
    prefs.putString("key", cfgKey);
    prefs.end();
  }
  if (!ok || WiFi.status() != WL_CONNECTED) {
    tft.fillScreen(C_BG); tft.setTextDatum(MC_DATUM); tft.setTextColor(C_BAD);
    tft.drawString("WiFi failed - restarting", 160, 120, 2);
    delay(2000);
    ESP.restart();
  }
  if (cfgUrl.isEmpty() || cfgKey.isEmpty()) {   // connected but never filled in server details
    prefs.begin("upanel", false); prefs.putBool("portal", true); prefs.end();
    ESP.restart();
  }
}

// =====================================================================
// Setup / loop
// =====================================================================
void setup() {
  Serial.begin(115200);
  mtx = xSemaphoreCreateMutex();
  loadConfig();

  tft.init();
  tft.setRotation(1);
  tft.invertDisplay(cfgInvert);
  initColors();
  tft.fillScreen(C_BG);
  pinMode(TFT_BL, OUTPUT); digitalWrite(TFT_BL, HIGH);

  touchSPI.begin(XPT_CLK, XPT_MISO, XPT_MOSI, XPT_CS);
  ts.begin(touchSPI);

  if (!cal.valid) calibrate();

  // splash — hold the screen to force setup mode
  tft.fillScreen(C_BG);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(C_ACC);  tft.drawString("Unraid Panel", 160, 100, 4);
  tft.setTextColor(C_DIM);  tft.drawString("Hold screen now to enter setup", 160, 140, 2);
  bool force = false;
  uint32_t t0 = millis();
  while (millis() - t0 < 1500) { if (ts.touched()) { force = true; break; } delay(20); }

  prefs.begin("upanel", false);
  if (prefs.getBool("portal", false)) { force = true; prefs.putBool("portal", false); }
  prefs.end();

  tft.fillScreen(C_BG);
  tft.setTextColor(C_TEXT); tft.drawString("Connecting to WiFi...", 160, 120, 2);
  connectWiFi(force);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  computeGqlUrl();
  secureClient.setInsecure();   // Unraid normally uses a self-signed / myunraid.net cert

  configTime(0, 0, "pool.ntp.org", "time.google.com");
  setenv("TZ", "UTC0", 1); tzset();

  spr.setColorDepth(8);
  useSprite = spr.createSprite(SCR_W, CONTENT_H) != nullptr;
  Serial.printf("sprite=%d heap=%u url=%s\n", useSprite, ESP.getFreeHeap(), gqlUrl.c_str());

  tft.fillScreen(C_BG);
  xTaskCreatePinnedToCore(fetcherTask, "fetch", 16384, nullptr, 1, nullptr, 0);
}

void loop() {
  if (wantCalibrate) {
    wantCalibrate = false;
    calibrate();
    tft.fillScreen(C_BG);
    uiDirty = true;
  }
  handleTouch();

  static uint32_t lastToastCheck = 0;
  bool toastExpired = false;
  if (toastUntil && millis() > toastUntil && millis() - lastToastCheck > 200) {
    lastToastCheck = millis();
    toastUntil = 0;
    toastExpired = true;
  }
  if (dataDirty || uiDirty || toastExpired) {
    dataDirty = false; uiDirty = false;
    redraw();
  }
  delay(15);
}
