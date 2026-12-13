// Animated face for the 128x64 OLED: two rounded eyes and a small mouth,
// drawn with plain shapes (no images). This file only draws; face.h decides
// which expression fits the device's state.
//
// Needs a global U8g2 object called `oled` and an Arduino-style random(n).
#pragma once

enum class Expr : uint8_t { Idle, Listen, Think, Talk, Sleep, Alarm, Sad, Confused };
enum class Mood : uint8_t { None, Happy, Sad, Surprised, Confused, Love, Wink };

struct FaceAnim {
  float gx = 0, gy = 0;          // where the eyes look now (pixels from centre)
  float tx = 0, ty = 0;          // where they are heading
  uint32_t nextGaze = 0;         // when to pick a new place to look
  uint32_t blinkStart = 0;       // start of the running blink
  uint32_t nextBlink = 1500;     // when the next blink starts
  bool doubleBlink = false;
  float talk = 0;                // smoothed mouth opening 0..1
  uint32_t lastMs = 0;
} fa;

static const int EYE_W = 22, EYE_H = 28, EYE_R = 7;
static const int EYE_LX = 38, EYE_RX = 90, EYE_Y = 26;
static const int MOUTH_Y = 44;

// Rounded box that never asks u8g2 for an impossible radius.
static void faceRBox(int x, int y, int w, int h, int r) {
  if (w < 1 || h < 1) return;
  int maxR = (std::min(w, h) - 2) / 2;
  if (r > maxR) r = maxR;
  if (r < 1) oled.drawBox(x, y, w, h);
  else oled.drawRBox(x, y, w, h, r);
}

// 1.0 = open, 0.0 = shut. A blink takes 200 ms; now and then a double blink.
static float faceBlink(uint32_t now) {
  if (now >= fa.nextBlink) {
    fa.blinkStart = now;
    if (!fa.doubleBlink && random(100) < 15) {
      fa.doubleBlink = true;
      fa.nextBlink = now + 320;
    } else {
      fa.doubleBlink = false;
      fa.nextBlink = now + 2000 + random(4000);
    }
  }
  uint32_t t = now - fa.blinkStart;
  if (t < 200) return t < 100 ? 1.0f - t / 100.0f : (t - 100) / 100.0f;
  return 1.0f;
}

// Smile: the lower half of a flat ellipse, two pixels thick.
static void faceSmile(int cx, int cy, int rx, int ry) {
  oled.drawEllipse(cx, cy, rx, ry, U8G2_DRAW_LOWER_LEFT | U8G2_DRAW_LOWER_RIGHT);
  oled.drawEllipse(cx, cy + 1, rx, ry, U8G2_DRAW_LOWER_LEFT | U8G2_DRAW_LOWER_RIGHT);
}

static void faceFrown(int cx, int cy, int rx, int ry) {
  oled.drawEllipse(cx, cy, rx, ry, U8G2_DRAW_UPPER_LEFT | U8G2_DRAW_UPPER_RIGHT);
  oled.drawEllipse(cx, cy + 1, rx, ry, U8G2_DRAW_UPPER_LEFT | U8G2_DRAW_UPPER_RIGHT);
}

// ^ shaped happy eye.
static void faceHappyEye(int cx, int cy) {
  for (int i = 0; i < 4; i++)
    oled.drawEllipse(cx, cy + 6 + i, 10, 10, U8G2_DRAW_UPPER_LEFT | U8G2_DRAW_UPPER_RIGHT);
}

static void faceHeart(int cx, int cy, int s) {
  oled.drawDisc(cx - s, cy - 3, s);
  oled.drawDisc(cx + s, cy - 3, s);
  oled.drawTriangle(cx - 2 * s - 1, cy - 1, cx + 2 * s + 1, cy - 1, cx, cy + 2 * s + 2);
}

// Eye with an optional sad eyelid (cuts the outer top corner).
static void faceEye(int cx, int cy, int w, int h, bool sadLid, bool left) {
  int x = cx - w / 2, y = cy - h / 2;
  faceRBox(x, y, w, h, EYE_R);
  if (sadLid && h > 8) {
    oled.setDrawColor(0);
    int x0 = x - 1, x1 = x + w;
    if (left) oled.drawTriangle(x0, y - 1, x1 + 1, y - 1, x0, y + h * 45 / 100);
    else oled.drawTriangle(x0 - 1, y - 1, x1 + 1, y - 1, x1 + 1, y + h * 45 / 100);
    oled.setDrawColor(1);
  }
}

// Moves the gaze towards its target, picking new targets while idle.
static void faceGaze(Expr e, uint32_t now) {
  if (e == Expr::Think) {
    fa.tx = 11.0f * sinf(now / 520.0f);
    fa.ty = -6;
  } else if (e == Expr::Listen) {
    fa.tx = 0;
    fa.ty = -4;
  } else if (e == Expr::Sleep || e == Expr::Alarm) {
    fa.tx = fa.ty = 0;
  } else if (now >= fa.nextGaze) {
    bool talking = e == Expr::Talk;
    if (random(100) < 40) {
      fa.tx = fa.ty = 0;  // back to looking at you
    } else {
      fa.tx = (int)random(talking ? 9 : 25) - (talking ? 4 : 12);
      fa.ty = (int)random(talking ? 5 : 12) - (talking ? 2 : 6);
    }
    fa.nextGaze = now + 1200 + random(3000);
  }
  float k = e == Expr::Think ? 0.5f : 0.35f;
  fa.gx += (fa.tx - fa.gx) * k;
  fa.gy += (fa.ty - fa.gy) * k;
}

// Draws one frame. speakPeak: loudest speaker sample level since last frame
// (0 when quiet); mic: microphone level; flash: invert the screen (alarm).
void faceRender(Expr e, Mood m, const char *caption, uint32_t now, int speakPeak, int mic, bool flash) {
  fa.lastMs = now;
  faceGaze(e, now);
  int up = (caption && *caption) ? 3 : 0;  // make room for a caption line
  int gx = (int)lroundf(fa.gx), gy = (int)lroundf(fa.gy) - up;
  float open = (e == Expr::Sleep) ? 0.0f : faceBlink(now);

  // Mouth opening follows the answer's loudness: open fast, close a bit slower.
  float target = 0;
  if (e == Expr::Talk && speakPeak > 300) target = std::min(1.0f, (speakPeak - 300) / 5000.0f);
  fa.talk = target > fa.talk ? target : fa.talk * 0.55f;

  int lx = EYE_LX + gx, rx = EYE_RX + gx, ey = EYE_Y + gy;
  int w = EYE_W, h = EYE_H;
  // A little perspective: the eye on the side we look at grows a bit.
  int lh = h + (gx < -4 ? 2 : 0), rh = h + (gx > 4 ? 2 : 0);
  int my = MOUTH_Y + gy / 2;
  int mx = 64 + gx / 2;

  if (e == Expr::Alarm) {
    // Surprised: big round eyes, an "O" mouth, a nervous shake.
    int jx = (int)random(5) - 2, jy = (int)random(3) - 1;
    oled.drawDisc(EYE_LX + jx, EYE_Y - up + jy, 13);
    oled.drawDisc(EYE_RX + jx, EYE_Y - up + jy, 13);
    oled.drawDisc(64 + jx, MOUTH_Y + 4 - up + jy, 6);
    oled.setDrawColor(0);
    oled.drawDisc(64 + jx, MOUTH_Y + 4 - up + jy, 3);
    oled.setDrawColor(1);
    // Exclamation marks on both sides.
    if ((now / 250) % 2) {
      oled.drawBox(4, 10 - up, 3, 14);
      oled.drawBox(4, 27 - up, 3, 3);
      oled.drawBox(121, 10 - up, 3, 14);
      oled.drawBox(121, 27 - up, 3, 3);
    }
  } else if (e == Expr::Sleep) {
    // Closed eyes that breathe slowly, and Zs floating up.
    int b = (now / 900) % 2;
    faceRBox(EYE_LX - w / 2, EYE_Y + 6 + b - up, w, 4, 2);
    faceRBox(EYE_RX - w / 2, EYE_Y + 6 + b - up, w, 4, 2);
    oled.drawEllipse(64, MOUTH_Y + 1 + b - up, 3, 2, U8G2_DRAW_ALL);
    for (int i = 0; i < 3; i++) {
      uint32_t p = (now + i * 1000) % 3000;  // each Z lives 3 s
      int zx = 100 + p * 18 / 3000;
      int zy = 26 - (int)(p * 22 / 3000);
      oled.setFont(p < 1500 ? u8g2_font_5x7_tr : u8g2_font_helvB08_tr);
      oled.drawStr(zx, zy, "z");
    }
  } else {
    Mood eyes = m;
    bool sad = e == Expr::Sad || m == Mood::Sad;
    bool confused = e == Expr::Confused || m == Mood::Confused;
    if (e == Expr::Listen) {
      // Wide awake, eyes grow a little with your voice.
      int g = std::min(4, mic / 250);
      w = EYE_W + 2;
      lh = rh = EYE_H + 3 + g;
    }
    if (e == Expr::Think) lh = rh = EYE_H - 6;  // squinting while it thinks
    int lhb = std::max(2, (int)(lh * open)), rhb = std::max(2, (int)(rh * open));

    if (eyes == Mood::Happy) {
      faceHappyEye(lx, ey);
      faceHappyEye(rx, ey);
    } else if (eyes == Mood::Love) {
      int s = ((now / 300) % 2) ? 6 : 5;  // beating hearts
      faceHeart(lx, ey, s);
      faceHeart(rx, ey, s);
    } else if (eyes == Mood::Surprised) {
      oled.drawDisc(lx, ey, 12);
      oled.drawDisc(rx, ey, 12);
    } else if (eyes == Mood::Wink) {
      faceEye(lx, ey, w, lhb, false, true);
      faceHappyEye(rx, ey);
    } else if (confused) {
      faceEye(lx, ey + 2, w - 2, std::max(2, (int)((EYE_H - 8) * open)), false, true);
      faceEye(rx, ey - 1, w + 2, std::max(2, (int)((EYE_H + 4) * open)), false, false);
      int bob = (now / 400) % 2;
      oled.setFont(u8g2_font_helvB14_tr);
      oled.drawStr(110, 18 - up + bob, "?");
    } else {
      faceEye(lx, ey, w, lhb, sad, true);
      faceEye(rx, ey, w, rhb, sad, false);
    }

    // Mouth.
    if (e == Expr::Talk && fa.talk > 0.06f) {
      int ry = 1 + (int)(fa.talk * 8);
      int rxm = 9 - (int)(fa.talk * 2);
      oled.drawFilledEllipse(mx, my + 2, rxm, ry, U8G2_DRAW_ALL);
    } else if (m == Mood::Happy || m == Mood::Love || m == Mood::Wink) {
      oled.drawFilledEllipse(mx, my, 9, 6, U8G2_DRAW_LOWER_LEFT | U8G2_DRAW_LOWER_RIGHT);
    } else if (m == Mood::Surprised) {
      oled.drawDisc(mx, my + 3, 5);
      oled.setDrawColor(0);
      oled.drawDisc(mx, my + 3, 2);
      oled.setDrawColor(1);
    } else if (sad) {
      faceFrown(mx, my + 5, 8, 4);
      // A tear runs down under the left eye now and then.
      uint32_t p = now % 2600;
      if (p < 1400) {
        int ty = ey + EYE_H / 2 + 1 + (int)(p * 14 / 1400);
        oled.drawDisc(lx - 7, ty, 2);
        oled.drawTriangle(lx - 9, ty - 1, lx - 5, ty - 1, lx - 7, ty - 5);
      }
    } else if (confused) {
      // A wobbly line.
      for (int i = 0; i < 4; i++) oled.drawLine(mx - 8 + i * 4, my + 2 + (i % 2) * 2, mx - 4 + i * 4, my + 2 + ((i + 1) % 2) * 2);
    } else if (e == Expr::Listen) {
      oled.drawFilledEllipse(mx, my + 2, 4, 3, U8G2_DRAW_ALL);
    } else if (e == Expr::Think) {
      oled.drawHLine(mx - 4, my + 2, 9);
      oled.drawHLine(mx - 4, my + 3, 9);
      // Bouncing dots under the face.
      for (int i = 0; i < 3; i++) {
        int on = ((now / 220) % 4) == (uint32_t)i;
        oled.drawDisc(54 + i * 10, 56 - up - (on ? 3 : 0), 2);
      }
    } else {
      faceSmile(mx, my - 3, 8, 4);
    }
  }

  if (caption && *caption) {
    oled.setFont(u8g2_font_5x7_tr);
    char buf[26];
    strncpy(buf, caption, 25);
    buf[25] = 0;
    int cw = oled.getStrWidth(buf);
    oled.setDrawColor(0);
    oled.drawBox(0, 56, 128, 8);
    oled.setDrawColor(1);
    oled.drawStr((128 - cw) / 2, 63, buf);
  }
  if (flash) {
    oled.setDrawColor(2);
    oled.drawBox(0, 0, 128, 64);
    oled.setDrawColor(1);
  }
}
