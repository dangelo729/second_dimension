// SPDX-License-Identifier: MIT

#include "SD_Group.h"

#include "SD_Internal.h"

namespace {

// sd_draw's plots into a scratch canvas: every plot sets the pixel (the
// shape), or only a lit plot does (the ink).
class Scratch : public SD_Target {
 public:
  Scratch(SD_Canvas &c, bool inkOnly) : c_(c), inkOnly_(inkOnly) {}
  int16_t width() const override { return c_.width(); }
  int16_t height() const override { return c_.height(); }
  void plot(int16_t x, int16_t y, bool on) override {
    if (on || !inkOnly_) c_.plot(x, y, true);
  }

 private:
  SD_Canvas &c_;
  bool inkOnly_;
};

// sd_draw's plots into both scratch canvases at once, for two of one size:
// every plot sets the shape's pixel, a lit plot the ink's too.
class Both : public SD_Target {
 public:
  Both(SD_Canvas &shape, SD_Canvas &ink) : s_(shape), i_(ink) {}
  int16_t width() const override { return s_.width(); }
  int16_t height() const override { return s_.height(); }
  void plot(int16_t x, int16_t y, bool on) override {
    s_.plot(x, y, true);
    if (on) i_.plot(x, y, true);
  }

 private:
  SD_Canvas &s_, &i_;
};

// clears [x0, x1] x [y0, y1] of a canvas, a box inside it, a row's bytes at
// a time.
void clearBox(SD_Canvas &c, int x0, int y0, int x1, int y1) {
  if (x1 < x0 || y1 < y0) return;
  const int stride = c.stride();
  const int b0 = x0 >> 3, b1 = x1 >> 3;
  const uint8_t keep0 = (uint8_t)~(0xffu >> (x0 & 7));       // the bits left of x0 in its byte
  const uint8_t keep1 = (uint8_t)(0xffu >> ((x1 & 7) + 1));  // the bits right of x1 in its byte
  for (int y = y0; y <= y1; ++y) {
    uint8_t *row = c.buffer() + (int32_t)y * stride;
    if (b0 == b1) {
      row[b0] = (uint8_t)(row[b0] & (keep0 | keep1));
      continue;
    }
    row[b0] = (uint8_t)(row[b0] & keep0);
    for (int b = b0 + 1; b < b1; ++b) row[b] = 0;
    row[b1] = (uint8_t)(row[b1] & keep1);
  }
}

// sd_draw's box for a sprite through m, unclipped; false for a box that is
// not finite.
bool boxOf(const SD_Sprite &s, const SD_Xform &m, float &bx0, float &by0, float &bx1, float &by1) {
  sdBox(s, m, bx0, by0, bx1, by1);
  return bx0 == bx0 && by0 == by0 && bx1 == bx1 && by1 == by1 && bx0 > -1e9f && by0 > -1e9f &&
         bx1 < 1e9f && by1 < 1e9f;
}

int mini(int a, int b) { return a < b ? a : b; }
int maxi(int a, int b) { return a > b ? a : b; }

}  // namespace

bool sd_drawSilhouette(SD_Canvas &scratch, const SD_Sprite &sprite, const SD_Xform &xform,
                       SD_Sample sample) {
  Scratch t(scratch, false);
  return sd_draw(t, sprite, xform, sample);
}

bool sd_drawInk(SD_Canvas &scratch, const SD_Sprite &sprite, const SD_Xform &xform,
                SD_Sample sample) {
  Scratch t(scratch, true);
  return sd_draw(t, sprite, xform, sample);
}

namespace {

// in the shape: a silhouette pixel, or a pinhole, an unset pixel whose four
// neighbours are all set.
bool inShape(const SD_Canvas &s, int x, int y) {
  const int16_t px = (int16_t)x, py = (int16_t)y;
  if (s.pixel(px, py)) return true;
  return s.pixel((int16_t)(x - 1), py) && s.pixel((int16_t)(x + 1), py) &&
         s.pixel(px, (int16_t)(y - 1)) && s.pixel(px, (int16_t)(y + 1));
}

// the widest canvas the stamp reads a row at a time: 256 px. a wider one is
// read a pixel at a time.
constexpr int kRowBytes = 32;

// row y of a canvas as its bytes, the padding bits past its width dark; a
// row outside it reads dark.
void rowOf(const SD_Canvas &c, int y, uint8_t *out) {
  const int stride = c.stride();
  if (y < 0 || y >= c.height()) {
    for (int i = 0; i < stride; ++i) out[i] = 0;
    return;
  }
  const uint8_t *row = c.buffer() + (int32_t)y * stride;
  for (int i = 0; i < stride; ++i) out[i] = row[i];
  if (c.width() & 7) out[stride - 1] = (uint8_t)(out[stride - 1] & ~(0xffu >> (c.width() & 7)));
}

// the pixels of row a whose four neighbours are all set: a's own to the left
// and right (a pixel past either end of the row dark), up's and down's.
void ringed(const uint8_t *a, const uint8_t *up, const uint8_t *down, uint8_t *out, int stride) {
  for (int i = 0; i < stride; ++i) {
    const uint8_t l = (uint8_t)((a[i] >> 1) | (i > 0 ? (uint8_t)(a[i - 1] << 7) : 0));
    const uint8_t r = (uint8_t)((a[i] << 1) | (i + 1 < stride ? (uint8_t)(a[i + 1] >> 7) : 0));
    out[i] = (uint8_t)(l & r & up[i] & down[i]);
  }
}

// the shape's row y: the silhouette's set pixels and its pinholes.
void shapeRow(const SD_Canvas &s, int y, uint8_t *out) {
  const int stride = s.stride();
  uint8_t a[kRowBytes], up[kRowBytes], down[kRowBytes], holes[kRowBytes];
  rowOf(s, y, a);
  rowOf(s, y - 1, up);
  rowOf(s, y + 1, down);
  ringed(a, up, down, holes, stride);
  for (int i = 0; i < stride; ++i) out[i] = (uint8_t)(a[i] | holes[i]);
}

// the stamp over [x0, x1) x [y0, y1), a box inside the target and the
// silhouette, from the shape's rows as masks: three rows held, the row
// above, the row and the row below, a shape pixel inside where its four
// neighbours are in the shape too.
void stampRows(SD_Target &target, const SD_Canvas &silhouette, const SD_Canvas &ink, int x0, int y0,
               int x1, int y1) {
  const int stride = silhouette.stride();
  uint8_t above[kRowBytes], row[kRowBytes], below[kRowBytes], inside[kRowBytes];
  shapeRow(silhouette, y0 - 1, above);
  shapeRow(silhouette, y0, row);
  for (int y = y0; y < y1; ++y) {
    shapeRow(silhouette, y + 1, below);
    ringed(row, above, below, inside, stride);
    for (int x = x0; x < x1; ++x) {
      const int i = x >> 3;
      if (row[i] == 0) {  // nothing of the shape in this byte
        x |= 7;
        continue;
      }
      const uint8_t bit = (uint8_t)(0x80u >> (x & 7));
      if (!(row[i] & bit)) continue;
      target.plot((int16_t)x, (int16_t)y, !(inside[i] & bit) || ink.pixel((int16_t)x, (int16_t)y));
    }
    for (int i = 0; i < stride; ++i) {
      above[i] = row[i];
      row[i] = below[i];
    }
  }
}

}  // namespace

void sd_stampOutline(SD_Target &target, const SD_Canvas &silhouette, const SD_Canvas &ink, int x0,
                     int y0, int x1, int y1) {
  x0 = maxi(x0, 0);
  y0 = maxi(y0, 0);
  x1 = mini(x1, mini(target.width(), silhouette.width()));
  y1 = mini(y1, mini(target.height(), silhouette.height()));
  if (silhouette.stride() <= kRowBytes) {
    stampRows(target, silhouette, ink, x0, y0, x1, y1);
    return;
  }
  for (int y = y0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      if (!inShape(silhouette, x, y)) continue;
      const bool edge = !inShape(silhouette, x - 1, y) || !inShape(silhouette, x + 1, y) ||
                        !inShape(silhouette, x, y - 1) || !inShape(silhouette, x, y + 1);
      target.plot((int16_t)x, (int16_t)y, edge || ink.pixel((int16_t)x, (int16_t)y));
    }
  }
}

bool sd_drawGroup(SD_Target &target, const SD_Rig &rig, const int *list, int n,
                  SD_Canvas &silhouette, SD_Canvas &ink, SD_Sample sample) {
  if (list == nullptr || n < 0) return false;
  for (int k = 0; k < n; ++k)
    if (list[k] < 0 || list[k] >= rig.posed_) return false;

  // the box: every listed bone's, clipped to the target and both canvases,
  // cleared grown by two (the stamp reads a pixel's neighbours' neighbours)
  // and stamped grown by one.
  const int w = mini(target.width(), mini(silhouette.width(), ink.width()));
  const int h = mini(target.height(), mini(silhouette.height(), ink.height()));
  bool any = false;
  int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
  for (int k = 0; k < n; ++k) {
    const SD_Sprite *s = rig.bones_[list[k]].sprite;
    float bx0, by0, bx1, by1;
    if (s == nullptr || !sd_validateSprite(*s) ||
        !boxOf(*s, rig.world(list[k]), bx0, by0, bx1, by1))
      continue;
    x0 = any ? mini(x0, (int)bx0) : (int)bx0;
    y0 = any ? mini(y0, (int)by0) : (int)by0;
    x1 = any ? maxi(x1, (int)bx1) : (int)bx1;
    y1 = any ? maxi(y1, (int)by1) : (int)by1;
    any = true;
  }

  bool ok = true;
  if (any) {
    const int cx0 = maxi(x0 - 2, 0), cy0 = maxi(y0 - 2, 0);
    const int cx1 = mini(x1 + 2, w - 1), cy1 = mini(y1 + 2, h - 1);
    clearBox(silhouette, cx0, cy0, cx1, cy1);
    clearBox(ink, cx0, cy0, cx1, cy1);
  }
  // each piece once into both canvases where they are one size (sd_draw
  // clips to its target's), else once into each
  const bool alike = silhouette.width() == ink.width() && silhouette.height() == ink.height();
  Both both(silhouette, ink);
  for (int k = 0; k < n; ++k) {
    const SD_Sprite *s = rig.bones_[list[k]].sprite;
    if (s == nullptr) continue;
    const SD_Xform &m = rig.world(list[k]);
    if (alike) {
      ok = sd_draw(both, *s, m, sample) && ok;
      continue;
    }
    ok = sd_drawSilhouette(silhouette, *s, m, sample) && ok;
    ok = sd_drawInk(ink, *s, m, sample) && ok;
  }
  if (any) sd_stampOutline(target, silhouette, ink, x0 - 1, y0 - 1, x1 + 2, y1 + 2);
  return ok;
}
