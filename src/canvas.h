// Small anti-aliased software renderer for the UI.
//
// The screen is drawn one horizontal strip at a time into a RAM buffer of RGB565 pixels,
// then pushed to the panel. Every primitive takes screen coordinates and is clipped to the
// current strip, so nothing can write outside the buffer. Plain C++ (no Arduino), so it can
// be compiled and tested on a PC as well.
#pragma once
#include <stdint.h>
#include <math.h>
#include <string.h>

namespace cv {

inline uint16_t rgb(uint32_t hex) {
  return (uint16_t)((((hex >> 16) & 0xF8) << 8) | (((hex >> 8) & 0xFC) << 3) | ((hex & 0xFF) >> 3));
}

// a = 0..255 weight of fg
inline uint16_t mix(uint16_t fg, uint16_t bg, uint8_t a) {
  if (a == 255) return fg;
  if (a == 0) return bg;
  uint32_t r = ((fg >> 11) * a + (bg >> 11) * (255 - a) + 127) / 255;
  uint32_t g = (((fg >> 5) & 0x3F) * a + ((bg >> 5) & 0x3F) * (255 - a) + 127) / 255;
  uint32_t b = ((fg & 0x1F) * a + (bg & 0x1F) * (255 - a) + 127) / 255;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

inline float clamp01(float v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }

// ---------------------------------------------------------------------------------------
// Fonts: TFT_eSPI / Processing .vlw data (see tools/make_vlw_font.py), parsed once into a
// fixed table so drawing never allocates memory.
struct Glyph { uint16_t code; uint8_t w, h, adv; int8_t dx; int16_t dy; uint32_t off; };

struct Font {
  static const int MAX_GLYPHS = 128;
  const uint8_t* data = nullptr;
  int count = 0, ascent = 0, descent = 0, space = 4;
  Glyph g[MAX_GLYPHS];

  static int32_t rd(const uint8_t* p) {
    return (int32_t)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]);
  }

  void load(const uint8_t* vlw) {
    data = vlw;
    int n = rd(vlw);
    ascent = rd(vlw + 16);
    descent = rd(vlw + 20);
    space = (ascent + descent) * 2 / 7;
    uint32_t off = 24 + 28 * n;
    count = 0;
    for (int i = 0; i < n; i++) {
      const uint8_t* m = vlw + 24 + 28 * i;
      Glyph k;
      k.code = (uint16_t)rd(m);
      k.h = (uint8_t)rd(m + 4);
      k.w = (uint8_t)rd(m + 8);
      k.adv = (uint8_t)rd(m + 12);
      k.dy = (int16_t)rd(m + 16);
      k.dx = (int8_t)rd(m + 20);
      k.off = off;
      off += (uint32_t)k.w * k.h;
      if (count < MAX_GLYPHS) g[count++] = k;
    }
  }

  const Glyph* find(uint16_t c) const {
    for (int i = 0; i < count; i++) if (g[i].code == c) return &g[i];
    return nullptr;
  }
};

// Decode one UTF-8 code point; advances i. Invalid bytes come back as '?'.
inline uint16_t utf8(const char* s, int len, int& i) {
  uint8_t c = (uint8_t)s[i++];
  if (c < 0x80) return c;
  if ((c & 0xE0) == 0xC0 && i < len) return (uint16_t)(((c & 0x1F) << 6) | (s[i++] & 0x3F));
  if ((c & 0xF0) == 0xE0 && i + 1 < len) {
    uint16_t v = (uint16_t)(((c & 0x0F) << 12) | ((s[i] & 0x3F) << 6) | (s[i + 1] & 0x3F));
    i += 2;
    return v;
  }
  return '?';
}

// ---------------------------------------------------------------------------------------
struct Canvas {
  uint16_t* buf = nullptr;   // w * h pixels, native RGB565
  int w = 0, h = 0;          // strip size
  int oy = 0;                // screen y of the strip's first row

  bool rowIn(int y) const { return y >= oy && y < oy + h; }

  void clear(uint16_t c) { for (int i = 0, n = w * h; i < n; i++) buf[i] = c; }

  void pixel(int x, int y, uint16_t c) {
    if (x < 0 || x >= w || y < oy || y >= oy + h) return;
    buf[(y - oy) * w + x] = c;
  }
  uint16_t get(int x, int y) const {
    if (x < 0 || x >= w || y < oy || y >= oy + h) return 0;
    return buf[(y - oy) * w + x];
  }
  void blend(int x, int y, uint16_t c, uint8_t a) {
    if (!a || x < 0 || x >= w || y < oy || y >= oy + h) return;
    uint16_t& p = buf[(y - oy) * w + x];
    p = mix(c, p, a);
  }
  void blendf(int x, int y, uint16_t c, float cov) {
    if (cov <= 0) return;
    blend(x, y, c, cov >= 1 ? 255 : (uint8_t)(cov * 255 + 0.5f));
  }

  // Clip a box (inclusive x0..x1, y0..y1) to the strip. Returns false if nothing is left.
  bool clip(int& x0, int& y0, int& x1, int& y1) const {
    if (x0 < 0) x0 = 0;
    if (x1 > w - 1) x1 = w - 1;
    if (y0 < oy) y0 = oy;
    if (y1 > oy + h - 1) y1 = oy + h - 1;
    return x0 <= x1 && y0 <= y1;
  }

  void fillRect(int x, int y, int rw, int rh, uint16_t c) {
    int x0 = x, y0 = y, x1 = x + rw - 1, y1 = y + rh - 1;
    if (rw <= 0 || rh <= 0 || !clip(x0, y0, x1, y1)) return;
    for (int yy = y0; yy <= y1; yy++) {
      uint16_t* p = buf + (yy - oy) * w + x0;
      for (int xx = x0; xx <= x1; xx++) *p++ = c;
    }
  }

  // Anti-aliased filled rounded rectangle covering [x, x+rw) x [y, y+rh).
  void fillRRect(int x, int y, int rw, int rh, float r, uint16_t c) {
    if (rw <= 0 || rh <= 0) return;
    if (r > rw / 2.0f) r = rw / 2.0f;
    if (r > rh / 2.0f) r = rh / 2.0f;
    if (r < 0) r = 0;
    int x0 = x, y0 = y, x1 = x + rw - 1, y1 = y + rh - 1;
    if (!clip(x0, y0, x1, y1)) return;
    float cx = x + rw / 2.0f, cy = y + rh / 2.0f;
    float hx = rw / 2.0f - r, hy = rh / 2.0f - r;
    for (int yy = y0; yy <= y1; yy++) {
      float qy = fabsf(yy + 0.5f - cy) - hy;
      uint16_t* p = buf + (yy - oy) * w + x0;
      for (int xx = x0; xx <= x1; xx++, p++) {
        float qx = fabsf(xx + 0.5f - cx) - hx;
        float d;
        if (qx <= 0 && qy <= 0) d = (qx > qy ? qx : qy) - r;
        else if (qx <= 0) d = qy - r;
        else if (qy <= 0) d = qx - r;
        else d = sqrtf(qx * qx + qy * qy) - r;
        float cov = 0.5f - d;
        if (cov >= 1) *p = c;
        else if (cov > 0) *p = mix(c, *p, (uint8_t)(cov * 255 + 0.5f));
      }
    }
  }

  // 1-px anti-aliased outline of the same rounded rectangle.
  void strokeRRect(int x, int y, int rw, int rh, float r, uint16_t c) {
    if (rw <= 1 || rh <= 1) return;
    if (r > rw / 2.0f) r = rw / 2.0f;
    if (r > rh / 2.0f) r = rh / 2.0f;
    int x0 = x, y0 = y, x1 = x + rw - 1, y1 = y + rh - 1;
    if (!clip(x0, y0, x1, y1)) return;
    float cx = x + rw / 2.0f, cy = y + rh / 2.0f;
    float hx = rw / 2.0f - r, hy = rh / 2.0f - r;
    for (int yy = y0; yy <= y1; yy++) {
      float qy = fabsf(yy + 0.5f - cy) - hy;
      for (int xx = x0; xx <= x1; xx++) {
        float qx = fabsf(xx + 0.5f - cx) - hx;
        float ox = qx > 0 ? qx : 0, oy2 = qy > 0 ? qy : 0;
        float d = sqrtf(ox * ox + oy2 * oy2) + fminf(fmaxf(qx, qy), 0.0f) - r;
        blendf(xx, yy, c, 1.0f - fabsf(d + 0.5f));   // band just inside the edge
      }
    }
  }

  // Anti-aliased filled circle centred on pixel (cx, cy); radius r.
  void fillCircle(float cx, float cy, float r, uint16_t c) {
    if (r <= 0) return;
    float fx = cx + 0.5f, fy = cy + 0.5f;
    int x0 = (int)floorf(fx - r - 1), x1 = (int)ceilf(fx + r + 1);
    int y0 = (int)floorf(fy - r - 1), y1 = (int)ceilf(fy + r + 1);
    if (!clip(x0, y0, x1, y1)) return;
    for (int yy = y0; yy <= y1; yy++) {
      float dy = yy + 0.5f - fy;
      for (int xx = x0; xx <= x1; xx++) {
        float dx = xx + 0.5f - fx;
        blendf(xx, yy, c, r + 0.5f - sqrtf(dx * dx + dy * dy));
      }
    }
  }

  // Anti-aliased ring outline (thickness t) centred on pixel (cx, cy).
  void strokeCircle(float cx, float cy, float r, float t, uint16_t c) {
    float fx = cx + 0.5f, fy = cy + 0.5f;
    int x0 = (int)floorf(fx - r - 1), x1 = (int)ceilf(fx + r + 1);
    int y0 = (int)floorf(fy - r - 1), y1 = (int)ceilf(fy + r + 1);
    if (!clip(x0, y0, x1, y1)) return;
    float mid = r - t / 2;
    for (int yy = y0; yy <= y1; yy++) {
      float dy = yy + 0.5f - fy;
      for (int xx = x0; xx <= x1; xx++) {
        float dx = xx + 0.5f - fx;
        blendf(xx, yy, c, t / 2 + 0.5f - fabsf(sqrtf(dx * dx + dy * dy) - mid));
      }
    }
  }

  // Arc of a ring between radii ir..r, from angle a0 to a1 in degrees, with round ends.
  // Angles follow TFT_eSPI: 0 = bottom (6 o'clock), increasing clockwise (90 = left).
  void arc(int cx, int cy, float r, float ir, float a0, float a1, uint16_t c) {
    if (a1 <= a0) return;
    float fx = cx + 0.5f, fy = cy + 0.5f;
    int x0 = (int)floorf(fx - r - 1), x1 = (int)ceilf(fx + r + 1);
    int y0 = (int)floorf(fy - r - 1), y1 = (int)ceilf(fy + r + 1);
    if (!clip(x0, y0, x1, y1)) return;
    for (int yy = y0; yy <= y1; yy++) {
      float dy = yy + 0.5f - fy;
      for (int xx = x0; xx <= x1; xx++) {
        float dx = xx + 0.5f - fx;
        float d = sqrtf(dx * dx + dy * dy);
        float cov = fminf(r + 0.5f - d, d - ir + 0.5f);
        if (cov <= 0) continue;
        float a = atan2f(-dx, dy) * 57.29578f;
        if (a < 0) a += 360;
        if (a < a0 || a > a1) continue;
        blendf(xx, yy, c, cov);
      }
    }
    float rm = (r + ir) / 2, cr = (r - ir) / 2;
    for (float a : {a0, a1}) {
      float rad = a * 0.0174533f;
      fillCircle(cx - sinf(rad) * rm, cy + cosf(rad) * rm, cr, c);
    }
  }

  // Anti-aliased line of width wd with round ends.
  void line(float ax, float ay, float bx, float by, float wd, uint16_t c) {
    float r = wd / 2, dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
    int x0 = (int)floorf(fminf(ax, bx) - r - 1), x1 = (int)ceilf(fmaxf(ax, bx) + r + 1);
    int y0 = (int)floorf(fminf(ay, by) - r - 1), y1 = (int)ceilf(fmaxf(ay, by) + r + 1);
    if (!clip(x0, y0, x1, y1)) return;
    for (int yy = y0; yy <= y1; yy++) {
      for (int xx = x0; xx <= x1; xx++) {
        float px = xx + 0.5f - ax - 0.5f, py = yy + 0.5f - ay - 0.5f;
        float t = l2 > 0 ? (px * dx + py * dy) / l2 : 0;
        t = clamp01(t);
        float ex = px - t * dx, ey = py - t * dy;
        blendf(xx, yy, c, r + 0.5f - sqrtf(ex * ex + ey * ey));
      }
    }
  }

  // Anti-aliased filled triangle.
  void triangle(float ax, float ay, float bx, float by, float qx, float qy, uint16_t c) {
    float area = (bx - ax) * (qy - ay) - (by - ay) * (qx - ax);
    if (area < 0) { float tx = bx, ty = by; bx = qx; by = qy; qx = tx; qy = ty; }
    int x0 = (int)floorf(fminf(ax, fminf(bx, qx))) - 1, x1 = (int)ceilf(fmaxf(ax, fmaxf(bx, qx))) + 1;
    int y0 = (int)floorf(fminf(ay, fminf(by, qy))) - 1, y1 = (int)ceilf(fmaxf(ay, fmaxf(by, qy))) + 1;
    if (!clip(x0, y0, x1, y1)) return;
    float ex[3][3] = {{ax, ay, 0}, {bx, by, 0}, {qx, qy, 0}};
    for (int yy = y0; yy <= y1; yy++) {
      for (int xx = x0; xx <= x1; xx++) {
        float px = xx + 0.5f, py = yy + 0.5f, dmax = -1e9f;
        for (int k = 0; k < 3; k++) {
          float sx = ex[k][0], sy = ex[k][1], tx = ex[(k + 1) % 3][0], ty = ex[(k + 1) % 3][1];
          float lx = tx - sx, ly = ty - sy, len = sqrtf(lx * lx + ly * ly);
          if (len <= 0) continue;
          float d = ((px - sx) * ly - (py - sy) * lx) / len;   // >0 outside (clockwise winding)
          if (d > dmax) dmax = d;
        }
        blendf(xx, yy, c, 0.5f - dmax);
      }
    }
  }

  // Darken everything in the strip (dialog backdrop). k = 0..255 brightness kept.
  void darken(uint8_t k) {
    for (int i = 0, n = w * h; i < n; i++) buf[i] = mix(buf[i], 0, k);
  }

  // ---- text ----
  int textWidth(const Font& f, const char* s) const {
    int len = (int)strlen(s), i = 0, wsum = 0;
    while (i < len) {
      uint16_t c = utf8(s, len, i);
      if (c == ' ') { wsum += f.space; continue; }
      const Glyph* g = f.find(c);
      wsum += g ? g->adv : f.space;
    }
    return wsum;
  }

  // Draw text with its baseline at y, starting at x.
  void text(const Font& f, int x, int y, const char* s, uint16_t c) {
    if (!f.data) return;
    if (y + f.descent + 2 < oy || y - f.ascent - 8 >= oy + h) return;   // whole line outside strip
    int len = (int)strlen(s), i = 0;
    while (i < len) {
      uint16_t code = utf8(s, len, i);
      if (code == ' ') { x += f.space; continue; }
      const Glyph* g = f.find(code);
      if (!g) { x += f.space; continue; }
      const uint8_t* bm = f.data + g->off;
      int gx = x + g->dx, gy = y - g->dy;
      for (int row = 0; row < g->h; row++) {
        int yy = gy + row;
        if (yy < oy || yy >= oy + h) continue;
        for (int col = 0; col < g->w; col++) blend(gx + col, yy, c, bm[row * g->w + col]);
      }
      x += g->adv;
    }
  }
};

}  // namespace cv
