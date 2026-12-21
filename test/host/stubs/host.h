// Minimal host stand-ins so src/main.cpp's drawing code can run on a PC.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <string>
#include <algorithm>
#include <vector>
#include <functional>
using std::min; using std::max;
#define PI 3.14159265358979f
#define RTC_NOINIT_ATTR
#define PROGMEM
#define HIGH 1
#define OUTPUT 1
#define VSPI 3
template <class T, class L, class H> T constrain(T v, L lo, H hi) { return v < lo ? lo : (v > hi ? hi : v); }
extern uint32_t g_millis;
inline uint32_t millis() { return g_millis; }
inline void delay(uint32_t) {}
inline void configTime(int, int, const char*, const char*) {}
inline void pinMode(int, int) {}
inline void digitalWrite(int, int) {}

class String {
 public:
  std::string s;
  String() {}
  String(const char* c) : s(c ? c : "") {}
  String(const std::string& x) : s(x) {}
  String(char c) : s(1, c) {}
  String(int v) : s(std::to_string(v)) {}
  String(unsigned v) : s(std::to_string(v)) {}
  String(long v) : s(std::to_string(v)) {}
  String(unsigned long v) : s(std::to_string(v)) {}
  String(size_t v, int) : s(std::to_string(v)) {}
  const char* c_str() const { return s.c_str(); }
  unsigned length() const { return s.size(); }
  bool isEmpty() const { return s.empty(); }
  char operator[](unsigned i) const { return i < s.size() ? s[i] : 0; }
  void setCharAt(unsigned i, char c) { if (i < s.size()) s[i] = c; }
  void remove(unsigned i) { if (i < s.size()) s.erase(i); }
  void remove(unsigned i, unsigned n) { if (i < s.size()) s.erase(i, n); }
  void replace(const char* a, const char* b) { size_t p = 0, la = strlen(a), lb = strlen(b); while ((p = s.find(a, p)) != std::string::npos) { s.replace(p, la, b); p += lb; } }
  void toLowerCase() { for (auto& c : s) c = tolower(c); }
  void trim() { while (!s.empty() && isspace(s.back())) s.pop_back(); while (!s.empty() && isspace(s[0])) s.erase(0, 1); }
  bool startsWith(const char* p) const { return s.rfind(p, 0) == 0; }
  bool endsWith(const char* p) const { size_t l = strlen(p); return s.size() >= l && s.compare(s.size() - l, l, p) == 0; }
  String substring(unsigned a) const { return a < s.size() ? String(s.substr(a)) : String(); }
  bool operator==(const char* o) const { return s == o; }
  bool operator==(const String& o) const { return s == o.s; }
  bool operator!=(const String& o) const { return s != o.s; }
  bool operator<(const String& o) const { return s < o.s; }
  String& operator+=(const String& o) { s += o.s; return *this; }
  String& operator+=(const char* o) { s += o; return *this; }
  // for ArduinoJson
  size_t write(uint8_t c) { s += (char)c; return 1; }
  size_t write(const uint8_t* p, size_t n) { s.append((const char*)p, n); return n; }
  int read() { return -1; }
};
inline String operator+(const String& a, const String& b) { return String(a.s + b.s); }
inline String operator+(const String& a, const char* b) { return String(a.s + b); }
inline String operator+(const char* a, const String& b) { return String(std::string(a) + b.s); }

struct SerialT { void begin(int) {} void println(const char* s) { puts(s); } template <class... A> void printf(const char* f, A... a) { ::printf(f, a...); } };
extern SerialT Serial;
struct EspT { uint32_t getFreeHeap() { return 150000; } uint32_t getMinFreeHeap() { return 120000; } uint32_t getMaxAllocHeap() { return 100000; } void restart() { puts("RESTART"); exit(0); } };
extern EspT ESP;

// FreeRTOS
typedef void* SemaphoreHandle_t;
#define portMAX_DELAY 0xFFFFFFFF
#define pdPASS 1
#define pdMS_TO_TICKS(x) (x)
inline SemaphoreHandle_t xSemaphoreCreateMutex() { return (void*)1; }
inline int xSemaphoreTake(SemaphoreHandle_t, uint32_t) { return 1; }
inline int xSemaphoreGive(SemaphoreHandle_t) { return 1; }
inline void vTaskDelay(uint32_t) {}
inline int xTaskCreatePinnedToCore(void (*)(void*), const char*, int, void*, int, void*, int) { return 1; }

// esp_system
typedef enum { ESP_RST_POWERON = 1, ESP_RST_PANIC, ESP_RST_INT_WDT, ESP_RST_TASK_WDT, ESP_RST_WDT, ESP_RST_BROWNOUT, ESP_RST_SW } esp_reset_reason_t;
inline esp_reset_reason_t esp_reset_reason() { return ESP_RST_POWERON; }

// WiFi
struct IPAddress { String toString() const { return "192.168.1.50"; } };
#define WL_CONNECTED 3
struct WiFiT { int status() { return WL_CONNECTED; } int RSSI() { return -58; } IPAddress localIP() { return {}; } void setSleep(bool) {} void setAutoReconnect(bool) {} };
extern WiFiT WiFi;
struct WiFiClient {};
struct WiFiClientSecure : WiFiClient { void setInsecure() {} };
struct HTTPClient {
  bool begin(WiFiClient&, const String&) { return false; }
  void setTimeout(int) {} void setConnectTimeout(int) {} void addHeader(const char*, const String&) {}
  int POST(const String&) { return -1; } String getString() { return ""; } void end() {}
  static String errorToString(int) { return "stub"; }
};
struct Preferences {
  bool begin(const char*, bool) { return true; } void end() {}
  String getString(const char*, const char* d) { return d; } bool getBool(const char*, bool d) { return d; } int getInt(const char*, int d) { return d; }
  void putString(const char*, const String&) {} void putBool(const char*, bool) {} void putInt(const char*, int) {}
};
struct WiFiManager;
struct WiFiManagerParameter { WiFiManagerParameter(const char*, const char*, const char*, int) {} const char* getValue() { return ""; } };
struct WiFiManager {
  void addParameter(WiFiManagerParameter*) {} void setTitle(const char*) {} void setSaveParamsCallback(void (*)()) {}
  void setAPCallback(void (*)(WiFiManager*)) {} void setConnectTimeout(int) {} void setConfigPortalTimeout(int) {}
  bool startConfigPortal(const char*) { return true; } bool autoConnect(const char*) { return true; }
};
// SPI / touch
struct SPIClass { SPIClass(int) {} void begin(int, int, int, int) {} };
struct TS_Point { int x, y, z; };
struct XPT2046_Touchscreen { XPT2046_Touchscreen(int, int) {} void begin(SPIClass&) {} bool touched() { return false; } TS_Point getPoint() { return {0, 0, 0}; } };
// TFT: capture pushed strips into a framebuffer
extern uint16_t g_fb[240][320];
#define TFT_BL 21
struct TFT_eSPI {
  void init() {} void setRotation(int) {} void invertDisplay(bool) {} void setSwapBytes(bool) {}
  void fillScreen(uint16_t c) { for (auto& r : g_fb) for (auto& p : r) p = c; }
  void pushImage(int x, int y, int w, int h, const uint16_t* d) {
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) {
      if (y + j < 0 || y + j >= 240 || x + i < 0 || x + i >= 320) { fprintf(stderr, "pushImage OOB\n"); abort(); }
      g_fb[y + j][x + i] = d[j * w + i];
    }
  }
};
