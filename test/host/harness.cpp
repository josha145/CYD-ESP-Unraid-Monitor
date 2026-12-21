#include "host.h"
uint32_t g_millis = 1000;
uint16_t g_fb[240][320];
SerialT Serial; EspT ESP; WiFiT WiFi;
#include "../../src/main.cpp"

static void save(const char* name) {
  FILE* f = fopen(name, "wb");
  fprintf(f, "P6 320 240 255\n");
  for (auto& r : g_fb) for (uint16_t p : r) {
    unsigned char rgb3[3] = {(unsigned char)((p >> 11) << 3), (unsigned char)(((p >> 5) & 63) << 2), (unsigned char)((p & 31) << 3)};
    fwrite(rgb3, 1, 3, f);
  }
  fclose(f);
}

static void sample() {
  S.rssi = -58; S.ip = "192.168.1.50";
  S.ok = true; S.hostname = "Tower"; S.arrayState = "STARTED";
  S.cpu = 6; S.mem = 79; S.usedKB = 28.4 * 1024 * 1024 * 1024; S.totalKB = 45.0 * 1024 * 1024 * 1024; S.uptimeSecs = 106000;
  S.disks.clear();
  const char* dn[] = {"parity", "disk1", "disk2", "disk3", "disk4", "mining", "cache", "cache2", "disk5"};
  int temps[] = {41, 38, 0, 46, 0, 50, 52, 44, 36};
  for (int i = 0; i < 9; i++) S.disks.push_back({dn[i], i == 4 ? "INVALID" : "OK", temps[i], temps[i] > 0, temps[i] > 0});
  S.dockerOk = true; S.containers.clear();
  const char* cn[] = {"binhex-plex", "frigate", "homeassistant", "immich_server", "nextcloud", "a-really-long-container-name-that-overflows", "mariadb", "redis"};
  for (int i = 0; i < 8; i++) S.containers.push_back({"id", cn[i], i == 3 ? "EXITED" : "RUNNING", i != 3});
  S.vmsOk = false; S.vmsErr = "VMs are not enabled";
  S.parityOk = true; S.parityStatus = "COMPLETED"; S.parityProgress = 100;
}

static String rnd(int maxLen) {
  static const char* pool[] = {"a", "Z", "°", "·", "…", "é", " ", "_", "9", "€", "\xC3", "\xE2\x80", "W"};
  String s; int n = rand() % maxLen;
  for (int i = 0; i < n; i++) s += pool[rand() % 13];
  return s;
}

int main(int argc, char** argv) {
  initColors(); initFonts();
  cnv.w = SCR_W; cnv.h = STRIP_H; cnv.buf = (uint16_t*)malloc(SCR_W * STRIP_H * 2);
  computeGqlUrl();
  sample();
  const char* names[] = {"overview", "docker", "vms", "array"};
  char fn[64];
  for (int t = 0; t < 4; t++) { tab = (Tab)t; modal = M_NONE; redraw(); snprintf(fn, sizeof fn, "shot_%s.ppm", names[t]); save(fn); }
  tab = T_DOCKER; pageDocker = 1; redraw(); save("shot_docker_p2.ppm"); pageDocker = 0;
  askConfirm(A_DOCKER_STOP, "id", "stop frigate", "Stop frigate?", "Docker container", C_BAD); redraw(); save("shot_confirm.ppm");
  modal = M_SETTINGS; tab = T_OVERVIEW; redraw(); save("shot_settings.ppm");
  modal = M_NONE; setToast("Done: stop frigate", 3000, TK_OK); redraw(); save("shot_toast.ppm"); toastUntil = 0;
  S.ok = false; S.err = "connection refused"; redraw(); save("shot_offline.ppm");
  screenMsg("Crash (panic)", "drawing  ·  fetching Docker", "Lowest free memory 121 KB  ·  restart #3", C_BAD); save("shot_crash.ppm");
  render([] { msgBody("Calibrate touch", "Tap the centre of the target", "A stylus works best  ·  1 of 3", C_TEXT); drawTarget(300, 20); }); save("shot_cal.ppm");
  render(portalBody); save("shot_portal.ppm");

  // fuzz: random data, tabs, pages, dialogs, toasts
  srand(1);
  int iters = argc > 1 ? atoi(argv[1]) : 3000;
  for (int it = 0; it < iters; it++) {
    S.ok = rand() % 5; S.err = rnd(80); S.hostname = rnd(40); S.arrayState = rnd(12);
    S.cpu = (rand() % 260) - 30; S.mem = (rand() % 260) - 30;
    S.usedKB = rand() % 3 ? (double)rand() * 1000 : 0; S.totalKB = rand() % 4 ? (double)rand() * 1500 : 0;
    S.uptimeSecs = rand() % 3 ? rand() : -1;
    S.disks.clear(); for (int i = rand() % 30; i > 0; i--) S.disks.push_back({rnd(30), rnd(12), rand() % 120 - 20, (bool)(rand() % 2), (bool)(rand() % 2)});
    S.containers.clear(); for (int i = rand() % 60; i > 0; i--) S.containers.push_back({"id", rnd(70), rnd(10), (bool)(rand() % 2)});
    S.vms.clear(); for (int i = rand() % 12; i > 0; i--) S.vms.push_back({"id", rnd(70), rand() % 2 ? "PAUSED" : rnd(8), (bool)(rand() % 2)});
    S.dockerOk = rand() % 4; S.vmsOk = rand() % 4; S.dockerErr = rnd(90); S.vmsErr = rnd(90);
    S.parityOk = rand() % 3; S.parityStatus = rand() % 2 ? "RUNNING" : rnd(12); S.parityProgress = rand() % 140 - 20;
    tab = (Tab)(rand() % 4); pageDocker = rand() % 20 - 5; pageVms = rand() % 20 - 5; pageDisks = rand() % 20 - 5;
    modal = (Modal)(rand() % 3); confirmText = rnd(60); confirmSub = rnd(60); confirmTone = rand();
    cfgInvert = rand() % 2; gqlUrl = rnd(120);
    if (rand() % 2) setToast(rnd(90), 3000, (ToastKind)(rand() % 3)); else toastUntil = 0;
    redraw();
    // tap random buttons to exercise handlers (avoid restart button)
    for (auto& b : btns) if (b.t == B_SET_PORTAL) b.t = B_CANCEL;
    if (!btns.empty() && rand() % 2) { auto b = btns[rand() % btns.size()]; if (b.t != B_SET_CAL) onTap(b.x + b.w / 2, b.y + b.h / 2); }
  }
  printf("fuzz ok: %d iterations\n", iters);
}
