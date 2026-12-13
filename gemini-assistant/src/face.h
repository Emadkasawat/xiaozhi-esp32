// Picks the face that fits what the device is doing, and when to show the
// clock instead. Drawing itself is in face_draw.h.
#pragma once
#include "face_draw.h"

extern uint32_t lastFiredMs;
extern int micLevel;
volatile int speakPeak = 0;  // loudest speaker level since the last frame (playback task)

static const uint32_t FACE_FRAME_MS = 66;              // about 15 frames a second
static const uint32_t FACE_SLEEP_AFTER_MS = 5 * 60000;  // doze off after 5 idle minutes
static const uint32_t FACE_IDLE_FACE_MS = 20000;       // idle: 20 s face ...
static const uint32_t FACE_IDLE_INFO_MS = 8000;        // ... then 8 s clock
static const uint32_t FACE_SLEEP_FACE_MS = 12000;      // asleep: 12 s face, 12 s clock
static const uint32_t FACE_SLEEP_INFO_MS = 12000;
static const uint32_t FACE_CAPTION_MS = 6000;          // short notes stay this long

bool faceVisible = false;      // the last frame drawn was the face
bool faceEverReady = false;    // Gemini was ready at least once since power-on
uint32_t faceLastFrame = 0;
uint32_t faceActivityMs = 0;   // last time the user talked or Gemini answered
uint32_t faceCycleMs = 0;      // start of the idle face/clock rotation
uint32_t faceStateMs = 0;      // when the state or its note last changed
uint32_t faceIdleTrickMs = 0;  // next little idle animation (wink, smile)
Mood faceMood = Mood::None;
uint32_t faceMoodUntil = 0;
bool faceAsleepShown = false;

void faceSetMood(Mood m, uint32_t holdMs) {
  faceMood = m;
  faceMoodUntil = millis() + holdMs;
  screenDirty = true;
}

// Called by setState for every change.
void faceNoteState(State from, State to) {
  uint32_t now = millis();
  faceStateMs = now;
  if (to == State::Listening || to == State::Thinking || to == State::Speaking || to == State::Radio ||
      to == State::Error)
    faceActivityMs = now;
  if (to == State::Listening) faceMood = Mood::None;  // a new question, a fresh face
  if (to == State::Ready && from != State::Ready) {
    faceCycleMs = now;  // after talking, show the face first, not the clock
    if (!faceEverReady) {
      faceEverReady = true;
      faceActivityMs = now;
      faceSetMood(Mood::Happy, 2500);  // a smile once Gemini is connected
    }
  }
}

// Reads Gemini's live transcripts (what the user said and what Gemini answers)
// and reacts to a few words. This is free: no extra request to Gemini.
void faceNoteMessage(const char *msg) {
  const char *k = strstr(msg, "\"outputTranscription\"");
  bool user = false;
  if (!k) {
    k = strstr(msg, "\"inputTranscription\"");
    user = k != nullptr;
  }
  if (!k) return;
  const char *t = strstr(k, "\"text\"");
  if (!t) return;
  t = strchr(t + 6, '"');
  if (!t) return;
  t++;
  const char *e = t;
  while (*e && !(*e == '"' && e[-1] != '\\')) e++;
  char buf[320];
  size_t len = std::min((size_t)(e - t), sizeof(buf) - 1);
  memcpy(buf, t, len);
  buf[len] = 0;
  String text(buf);
  auto has = [&](const char *w) { return text.indexOf(w) >= 0; };
  Mood m = Mood::None;
  if (user) {
    if (has("بحبك")) m = Mood::Love;
    else if (has("شكر") || has("متشكر") || has("تسلم") || has("برافو") || has("ممتاز") || has("حبيبي") ||
             has("جميل") || has("حلو"))
      m = Mood::Happy;
  } else {
    if (has("بحبك")) m = Mood::Love;
    else if (has("للأسف") || has("للاسف") || has("آسف") || has("معلش") || has("مقدرش") || has("مش قادر"))
      m = Mood::Sad;
    else if (has("مش فاهم") || has("مفهمتش") || has("مسمعتش") || has("مش واضح") || has("تعيد"))
      m = Mood::Confused;
    else if (has("واو") || has("يا خبر") || has("بجد") || has("معقول"))
      m = Mood::Surprised;
    else if (has("العفو") || has("تحت أمرك") || has("تحت امرك") || has("مبروك") || has("هههه") ||
             has("يا سلام") || has("ولا يهمك"))
      m = Mood::Happy;
    else if (has("غمز") || has("بيني وبينك"))
      m = Mood::Wink;
  }
  if (m != Mood::None) faceSetMood(m, 4000);
}

bool faceAsleep(uint32_t now) {
  return state == State::Ready && now - faceActivityMs > FACE_SLEEP_AFTER_MS;
}

// Decides what to show. Returns false when the old text screen or the clock
// should be drawn instead.
bool faceDecide(uint32_t now, Expr &e, Mood &m, String &caption, bool &flash) {
  e = Expr::Idle;
  m = Mood::None;
  caption = "";
  flash = false;
  // Keep a mood for the whole answer and 3 s after it.
  if (faceMood != Mood::None && (state == State::Speaking || state == State::Thinking))
    faceMoodUntil = std::max(faceMoodUntil, now + 3000);
  if (faceMood != Mood::None && (int32_t)(now - faceMoodUntil) > 0) faceMood = Mood::None;
  bool recentNote = detail.length() && now - faceStateMs < FACE_CAPTION_MS;
  bool asleep = faceAsleep(now);

  switch (state) {
    case State::Boot:
    case State::Setup:
    case State::Radio:
      return false;
    case State::Wifi:
      if (!faceEverReady) return false;
      e = Expr::Sad;
      caption = "No Wi-Fi, reconnecting";
      return true;
    case State::Connecting:
      if (!faceEverReady) return false;
      e = asleep || now - faceActivityMs > FACE_SLEEP_AFTER_MS ? Expr::Sleep : Expr::Idle;
      if (now - faceStateMs > 8000) caption = "Connecting to Gemini...";
      return true;
    case State::Error: {
      // 5 s face, 5 s the full error text.
      if ((now - faceStateMs) % 10000 >= 5000) return false;
      String d = detail;
      d.toLowerCase();
      bool money = d.indexOf("quota") >= 0 || d.indexOf("prepay") >= 0 || d.indexOf("credit") >= 0 ||
                   d.indexOf("billing") >= 0 || d.indexOf("api key") >= 0;
      e = money ? Expr::Sad : Expr::Confused;
      caption = money ? "Gemini credit / key problem" : "Error - details next";
      return true;
    }
    case State::Listening:
      e = Expr::Listen;
      if (detail.length()) caption = detail;
      return true;
    case State::Thinking:
      e = Expr::Think;
      m = faceMood;
      if (detail.length()) caption = detail;
      return true;
    case State::Speaking:
      if (detail == "Reminder" || detail == "Payment due") {
        e = Expr::Alarm;
        caption = detail;
        flash = now - lastFiredMs < 1800 && (now - lastFiredMs) % 600 < 400;  // with the vibration
        return true;
      }
      e = Expr::Talk;
      m = faceMood;
      return true;
    case State::Ready:
      break;
  }

  // Ready.
  if (faceMood != Mood::None) {
    m = faceMood;
    if (recentNote) caption = detail;
    return true;
  }
  if (ackActive && now - lastFiredMs < 60000) {
    e = Expr::Alarm;
    caption = recentNote ? detail : String("1 tap +10min  2 taps done");
    return true;
  }
  if (radioNote.length() && now - faceStateMs < 15000) {
    e = Expr::Confused;
    caption = "Radio did not play";
    return true;
  }
  uint32_t faceMs = asleep ? FACE_SLEEP_FACE_MS : FACE_IDLE_FACE_MS;
  uint32_t infoMs = asleep ? FACE_SLEEP_INFO_MS : FACE_IDLE_INFO_MS;
  if (!recentNote && (now - faceCycleMs) % (faceMs + infoMs) >= faceMs) return false;  // clock time
  e = asleep ? Expr::Sleep : Expr::Idle;
  if (timerActive()) {
    unsigned left = timerSecondsLeft();
    char buf[24];
    if (left >= 3600) snprintf(buf, sizeof(buf), "Timer %u:%02u:%02u", left / 3600, left / 60 % 60, left % 60);
    else snprintf(buf, sizeof(buf), "Timer %02u:%02u", left / 60, left % 60);
    caption = buf;
  } else if (recentNote) {
    caption = detail;
  } else if (ackActive) {
    caption = "1 tap +10min  2 taps done";
  }
  // Now and then, a wink or a smile so it feels alive.
  if (!asleep) {
    if (faceIdleTrickMs == 0) faceIdleTrickMs = now + 30000 + random(30000);
    if ((int32_t)(now - faceIdleTrickMs) >= 0) {
      faceSetMood(random(2) ? Mood::Wink : Mood::Happy, 1500);
      faceIdleTrickMs = now + 30000 + random(40000);
    }
  }
  return true;
}

// Dims the screen while asleep.
void faceContrast(bool asleep) {
  if (asleep == faceAsleepShown) return;
  faceAsleepShown = asleep;
  oled.setContrast(asleep ? 8 : 0xCF);
}

// Draws the face into the buffer if it should be on screen. Returns false otherwise.
bool faceDraw() {
  uint32_t now = millis();
  Expr e;
  Mood m;
  String caption;
  bool flash;
  bool show = faceDecide(now, e, m, caption, flash);
  faceContrast(faceAsleep(now));
  faceVisible = show;
  if (!show) return false;
  int peak = speakPeak;
  speakPeak = 0;
  faceRender(e, m, caption.c_str(), now, peak, micLevel, flash);
  faceLastFrame = now;
  return true;
}

// Called from loop(): asks for a new frame when one is due, or when the
// face/clock rotation switches over.
void faceLoop() {
  uint32_t now = millis();
  if (faceVisible) {
    if (now - faceLastFrame >= FACE_FRAME_MS) screenDirty = true;
    return;
  }
  static uint32_t lastCheck = 0;
  if (now - lastCheck < 250) return;
  lastCheck = now;
  Expr e;
  Mood m;
  String caption;
  bool flash;
  if (faceDecide(now, e, m, caption, flash)) screenDirty = true;
}
