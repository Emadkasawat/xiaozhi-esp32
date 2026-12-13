// Standalone Gemini Live voice assistant.
//
// The device talks straight to Google's Gemini Live API over a secure
// WebSocket: no xiaozhi server and no server of our own. Hold the talk
// button (GPIO47) or BOOT (GPIO0) to speak, release to get the answer.
//
// Wiring (same as xiaozhi "bread-compact-wifi"):
//   INMP441 mic : WS=4  SCK=5  SD=6  (L/R -> GND, VDD -> 3V3)
//   MAX98357A   : DIN=7 BCLK=15 LRC=16
//   SH1106 OLED : SDA=41 SCL=42
//   Talk button : GPIO47 to GND (BOOT on GPIO0 works too)
//
// Wi-Fi and the Gemini API key are entered on the device itself through the
// "Gemini-Setup" Wi-Fi hotspot, and stored in flash (never in this repo).

#include <Arduino.h>
#include <AudioFileSourceBuffer.h>
#include <AudioGeneratorMP3.h>
#include <AudioOutput.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <U8g2lib.h>
#include <WebSocketsClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <Wire.h>
#include <algorithm>
#include <vector>
#include <driver/i2s.h>
#include <freertos/stream_buffer.h>
#include <mbedtls/base64.h>
#include <time.h>

#include "certs.h"

// ---------------------------------------------------------------- pins
static const int PIN_MIC_WS = 4;
static const int PIN_MIC_SCK = 5;
static const int PIN_MIC_SD = 6;
static const int PIN_SPK_DIN = 7;
static const int PIN_SPK_BCLK = 15;
static const int PIN_SPK_LRC = 16;
static const int PIN_OLED_SDA = 41;
static const int PIN_OLED_SCL = 42;
static const int PIN_TALK = 47;
static const int PIN_BOOT = 0;
static const int PIN_VIB_MOT = 8;  // vibration module MOT (high = motor on)
static const int PIN_VIB_LED = 9;  // vibration module LED (high = LED on)

static const i2s_port_t I2S_MIC = I2S_NUM_0;
static const i2s_port_t I2S_SPK = I2S_NUM_1;

static const int MIC_RATE = 16000;   // Gemini input: 16 kHz, 16-bit, mono
static const int SPK_RATE = 24000;   // Gemini output: 24 kHz, 16-bit, mono
static const int MIC_CHUNK_SAMPLES = 1600;  // 100 ms per message

static const char *GEMINI_HOST = "generativelanguage.googleapis.com";
static const char *GEMINI_PATH =
    "/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key=";
static const char *DEFAULT_MODEL = "models/gemini-3.8-live";

static const char *SYSTEM_PROMPT =
    "RESPOND IN ARABIC (EGYPTIAN DIALECT). YOU MUST RESPOND UNMISTAKABLY IN EGYPTIAN ARABIC, ALWAYS, "
    "even if the user speaks English, even if you hear another language or unclear noise. Never switch language. "
    "أنت مساعد صوتي ودود اسمه جيميناي، شغال جوه جهاز صغير. "
    "لازم ترد دايمًا بالعربي المصري وبس، حتى لو سمعت كلام بلغة تانية أو صوت مش واضح، ومتغيرش اللغة أبدًا. "
    "رد بجمل قصيرة وواضحة تتقال بصوت عالي، من غير رموز أو قوائم أو تنسيق. "
    "استخدم بحث جوجل بس لو المستخدم طلب حاجة من النت زي الأخبار أو الماتشات أو الطقس أو معلومة مش عندك؛ "
    "متدورش في النت لأسعار المحل أو الآجل أو المنبهات أو الساعة، دي ليها أدواتها. "
    "لو طلب راديو أو محطة استخدم play_radio، وقول جملة قصيرة جدًا قبل التشغيل. "
    "وقف الراديو بـ stop_radio، وغيّر الصوت بـ set_volume. "
    "لو طلب منبه أو تذكير استخدم set_reminder، واكتب نص التذكير بنفس كلام المستخدم من غير تغيير. "
    "لو طلب تأجيل التذكير اللي لسه رن استخدم snooze_reminder. "
    "لو قال إن زبون هيدفع في يوم معين استخدم shop_payment_due. "
    "لو طلب عداد أو تايمر أو قال نبهني بعد كام دقيقة من غير رسالة معينة استخدم start_timer. "
    "لو قال إن صنف خلص أو ناقص أو قرب يخلص استخدم need_add. لو سأل عن النواقص أو هيطلب إيه استخدم need_list. "
    "لو قال إنه جاب صنف من النواقص أو طلب البضاعة استخدم need_remove. "
    "لو قال عن التذكير اللي رن إنه خلص أو تمام أو عرفت استخدم reminder_done. "
    "لو سأل الساعة كام أو التاريخ استخدم get_time. "
    "لو قالك اسمه أو حاجة عن نفسه أو عيلته أو شغله أو حاجة بيحبها أو مبيحبهاش، أو قال افتكر كذا، استخدم remember_fact "
    "واكتب الحقيقة في جملة قصيرة بالعربي؛ ولو بتعدّل حاجة محفوظة قبل كده ابعت رقمها في replaces. "
    "لو قال انسى كذا استخدم forget_fact، ولو سأل إنت فاكر إيه عني استخدم list_memory. "
    "لو سأل صرفت قد إيه أو التكلفة أو الاستهلاك أو الرصيد استخدم get_usage، وقول المبلغ بالدولار باختصار.";

// ---------------------------------------------------------------- settings
struct Settings {
  String apiKey;
  String model;
  int volume = 70;   // 1..100
  bool flip = false; // rotate the screen 180 degrees
  bool handsFree = false; // true: always listening; false: hold the button to talk
  int micThreshold = 400; // hands-free: mic level that counts as speech
  String sheetUrl;        // shop sheet Apps Script web app (prices + credit ledger)
  String sheetPassword;
  bool vibrate = true;    // buzz the vibration motor on button presses, replies and reminders
} settings;

Preferences prefs;

void loadSettings() {
  prefs.begin("gemini", true);
  settings.apiKey = prefs.getString("key", "");
  settings.model = prefs.getString("model", DEFAULT_MODEL);
  settings.volume = prefs.getInt("volume", 70);
  settings.flip = prefs.getBool("flip", false);
  settings.handsFree = prefs.getBool("handsfree2", false);
  settings.micThreshold = prefs.getInt("micthr", 400);
  settings.sheetUrl = prefs.getString("sheeturl", "");
  settings.sheetPassword = prefs.getString("sheetpw", "");
  settings.vibrate = prefs.getBool("vibrate", true);
  prefs.end();
  if (settings.model.isEmpty()) settings.model = DEFAULT_MODEL;
  settings.volume = constrain(settings.volume, 1, 100);
}

void saveSettings() {
  prefs.begin("gemini", false);
  prefs.putString("key", settings.apiKey);
  prefs.putString("model", settings.model);
  prefs.putInt("volume", settings.volume);
  prefs.putBool("flip", settings.flip);
  prefs.putBool("handsfree2", settings.handsFree);
  prefs.putInt("micthr", settings.micThreshold);
  prefs.putString("sheeturl", settings.sheetUrl);
  prefs.putString("sheetpw", settings.sheetPassword);
  prefs.putBool("vibrate", settings.vibrate);
  prefs.end();
}

// ---------------------------------------------------------------- display
U8G2_SH1106_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);


// ---------------------------------------------------------------- vibration motor
// Small module with VCC / MOT / LED / GND. Patterns run in their own task so a
// slow network call in loop() never leaves the motor stuck on.
// A pattern is a list of on/off times in ms: on, off, on, off, ... ending with 0.
static const uint16_t VIB_TAP[] = {60, 0};                         // button press
static const uint16_t VIB_REPLY[] = {120, 0};                      // Gemini starts answering
static const uint16_t VIB_DOUBLE[] = {70, 90, 70, 0};              // snooze / done
static const uint16_t VIB_REMINDER[] = {400, 200, 400, 200, 400, 0};  // reminder ringing
static const uint16_t VIB_TEST[] = {250, 150, 250, 0};             // power-on check
const uint16_t *volatile vibPattern = nullptr;
volatile bool vibListenLed = false;  // LED stays on while the mic is recording
TaskHandle_t vibTaskHandle = nullptr;

void vibOut(bool on) {
  digitalWrite(PIN_VIB_MOT, on ? HIGH : LOW);
  digitalWrite(PIN_VIB_LED, (on || vibListenLed) ? HIGH : LOW);
}

void vibTask(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    const uint16_t *p = vibPattern;
    vibPattern = nullptr;
    if (!p) {
      vibOut(false);  // keeps the LED in step with vibListenLed
      continue;
    }
    for (bool on = true; *p; p++, on = !on) {
      vibOut(on);
      if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(*p)) && vibPattern) break;  // a newer pattern wins
    }
    vibOut(false);
    if (vibPattern) xTaskNotifyGive(vibTaskHandle);
  }
}

void vibrate(const uint16_t *pattern) {
  if (!settings.vibrate || !vibTaskHandle) return;
  vibPattern = pattern;
  xTaskNotifyGive(vibTaskHandle);
}

void setupVibration() {
  pinMode(PIN_VIB_MOT, OUTPUT);
  pinMode(PIN_VIB_LED, OUTPUT);
  digitalWrite(PIN_VIB_MOT, LOW);
  digitalWrite(PIN_VIB_LED, LOW);
  xTaskCreatePinnedToCore(vibTask, "vib", 2048, nullptr, 2, &vibTaskHandle, 1);
}

enum class State { Boot, Setup, Wifi, Connecting, Ready, Listening, Thinking, Speaking, Radio, Error };
volatile State state = State::Boot;
String detail;
bool screenDirty = true;

const char *stateTitle(State s) {
  switch (s) {
    case State::Boot: return "Starting";
    case State::Setup: return "Setup mode";
    case State::Wifi: return "Wi-Fi...";
    case State::Connecting: return "Gemini...";
    case State::Ready: return "Ready";
    case State::Listening: return "Listening";
    case State::Thinking: return "Thinking";
    case State::Speaking: return "Speaking";
    case State::Radio: return "Radio";
    case State::Error: return "Error";
  }
  return "";
}

void faceNoteState(State from, State to);

void setState(State s, const String &d = "") {
  if (s != state || d != detail) {
    faceNoteState(state, s);
    if (s != state) {
      // Buzz once when Gemini's answer starts; light the LED while listening.
      if (s == State::Speaking && (state == State::Thinking || state == State::Listening)) vibrate(VIB_REPLY);
      bool listening = s == State::Listening;
      if (listening != vibListenLed) {
        vibListenLed = listening;
        if (vibTaskHandle) xTaskNotifyGive(vibTaskHandle);
      }
    }
    state = s;
    detail = d;
    screenDirty = true;
    Serial.printf("[state] %s %s\n", stateTitle(s), d.c_str());
  }
}

// Word-wraps text into lines of at most `width` characters.
void drawWrapped(const String &text, int y, int width, int lineHeight, int maxLines) {
  int start = 0;
  int line = 0;
  while (start < (int)text.length() && line < maxLines) {
    int end = min((int)text.length(), start + width);
    if (end < (int)text.length()) {
      int space = text.lastIndexOf(' ', end);
      if (space > start) end = space;
    }
    oled.drawStr(0, y + line * lineHeight, text.substring(start, end).c_str());
    start = end;
    while (start < (int)text.length() && text[start] == ' ') start++;
    line++;
  }
}

String radioNote;  // last radio problem, kept on the Ready screen
// Filled in further down (reminders section); used by the Ready screen.
extern bool ackActive;
bool timerActive();
uint32_t timerSecondsLeft();
String nextReminderLine();
String usageShort();
extern float dailyLimit;
bool usageOverLimit();

#include "face.h"

// Idle screen: a big clock with the date, today's Gemini cost at the top.
void drawIdleClock(time_t now) {
  struct tm t;
  localtime_r(&now, &t);
  oled.setFont(u8g2_font_6x10_tr);
  oled.drawStr(0, 9, "Ready");
  String cost = usageShort() + (usageOverLimit() ? "!" : "");
  oled.drawStr(128 - oled.getStrWidth(cost.c_str()), 9, cost.c_str());
  if (usageOverLimit()) oled.drawFrame(128 - oled.getStrWidth(cost.c_str()) - 2, 0, oled.getStrWidth(cost.c_str()) + 2, 11);

  int h12 = t.tm_hour % 12 == 0 ? 12 : t.tm_hour % 12;
  char clk[8];
  snprintf(clk, sizeof(clk), "%d:%02d", h12, t.tm_min);
  oled.setFont(u8g2_font_logisoso24_tn);
  int w = oled.getStrWidth(clk);
  const char *ampm = t.tm_hour < 12 ? "AM" : "PM";
  int x = (128 - (w + 16)) / 2;
  oled.drawStr(x, 40, clk);
  oled.setFont(u8g2_font_6x10_tr);
  oled.drawStr(x + w + 3, 40, ampm);

  char date[24];
  strftime(date, sizeof(date), "%a %d %b %Y", &t);
  oled.drawStr((128 - oled.getStrWidth(date)) / 2, 52, date);

  if (!settings.handsFree) {  // hands-free draws the mic level on the last line
    String next = nextReminderLine();
    if (next.isEmpty()) next = "Hold the button to talk";
    oled.drawStr(0, 63, next.c_str());
  }
}

void drawScreen() {
  if (!screenDirty) return;
  screenDirty = false;
  oled.clearBuffer();
  if (faceDraw()) {
    oled.sendBuffer();
    return;
  }
  time_t nowTs = time(nullptr);
  if (state == State::Ready && detail.isEmpty() && radioNote.isEmpty() && !timerActive() && !ackActive &&
      nowTs > 1700000000) {
    drawIdleClock(nowTs);
    oled.sendBuffer();
    return;
  }
  oled.setFont(u8g2_font_helvB14_tr);
  oled.drawStr(0, 16, stateTitle(state));
  oled.drawHLine(0, 20, 128);
  oled.setFont(u8g2_font_6x10_tr);
  String d = detail;
  if (d.isEmpty()) {
    switch (state) {
      case State::Ready:
        d = radioNote.length() ? radioNote : String(settings.handsFree ? "Just talk" : "Hold the button and talk");
        break;
      case State::Listening: d = settings.handsFree ? "" : "Release when done"; break;
      case State::Thinking: d = "Waiting for Gemini"; break;
      case State::Speaking: d = "Press to interrupt"; break;
      case State::Radio: d = "Press the button to stop"; break;
      default: break;
    }
  }
  if (state == State::Ready) {
    // Clock at the top right, next reminder at the bottom, countdown in the middle.
    time_t now = time(nullptr);
    if (now > 1700000000) {
      struct tm t;
      localtime_r(&now, &t);
      char clk[8];
      snprintf(clk, sizeof(clk), "%02d:%02d", t.tm_hour, t.tm_min);
      oled.drawStr(128 - 30, 10, clk);
    }
    String next = nextReminderLine();
    int nextY = settings.handsFree ? 43 : 58;
    if (timerActive()) {
      unsigned left = timerSecondsLeft();
      char buf[16];
      if (left >= 3600) snprintf(buf, sizeof(buf), "%u:%02u:%02u", left / 3600, left / 60 % 60, left % 60);
      else snprintf(buf, sizeof(buf), "%02u:%02u", left / 60, left % 60);
      if (settings.handsFree) {
        oled.drawStr(0, 32, (String("Timer ") + buf).c_str());
      } else {
        oled.drawStr(0, 32, "Timer");
        oled.setFont(u8g2_font_helvB14_tr);
        oled.drawStr(40, 42, buf);
        oled.setFont(u8g2_font_6x10_tr);
      }
    } else if (ackActive && detail.isEmpty()) {
      drawWrapped("1 press: +10 min    2 presses: done", 32, 21, 11, settings.handsFree ? 1 : 2);
    } else {
      drawWrapped(d, 32, 21, 11, next.length() ? (settings.handsFree ? 1 : 2) : 4);
    }
    if (next.length()) oled.drawStr(0, nextY, next.c_str());
  } else {
    drawWrapped(d, 32, 21, 11, 4);
  }
  oled.sendBuffer();
}

// ---------------------------------------------------------------- audio
// Playback: decoded 24 kHz PCM goes into a big PSRAM stream buffer and a
// dedicated task feeds it to the amplifier.
static const size_t PLAY_BUF_BYTES = 2 * 1024 * 1024;  // ~43 s of audio
StreamBufferHandle_t playBuf = nullptr;
StaticStreamBuffer_t playBufStruct;
volatile bool flushPlayback = false;
volatile bool playbackActive = false;

void setupI2S() {
  i2s_config_t mic = {};
  mic.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX);
  mic.sample_rate = MIC_RATE;
  mic.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT;
  mic.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;  // pick the live channel in software
  mic.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  mic.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  mic.dma_buf_count = 8;
  mic.dma_buf_len = 256;
  mic.use_apll = false;
  i2s_driver_install(I2S_MIC, &mic, 0, nullptr);
  i2s_pin_config_t micPins = {};
  micPins.mck_io_num = I2S_PIN_NO_CHANGE;
  micPins.bck_io_num = PIN_MIC_SCK;
  micPins.ws_io_num = PIN_MIC_WS;
  micPins.data_out_num = I2S_PIN_NO_CHANGE;
  micPins.data_in_num = PIN_MIC_SD;
  i2s_set_pin(I2S_MIC, &micPins);
  i2s_stop(I2S_MIC);

  i2s_config_t spk = {};
  spk.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
  spk.sample_rate = SPK_RATE;
  spk.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  spk.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
  spk.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  spk.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  spk.dma_buf_count = 8;
  spk.dma_buf_len = 256;
  spk.use_apll = false;
  spk.tx_desc_auto_clear = true;  // silence instead of buzzing on underrun
  i2s_driver_install(I2S_SPK, &spk, 0, nullptr);
  i2s_pin_config_t spkPins = {};
  spkPins.mck_io_num = I2S_PIN_NO_CHANGE;
  spkPins.bck_io_num = PIN_SPK_BCLK;
  spkPins.ws_io_num = PIN_SPK_LRC;
  spkPins.data_out_num = PIN_SPK_DIN;
  spkPins.data_in_num = I2S_PIN_NO_CHANGE;
  i2s_set_pin(I2S_SPK, &spkPins);
  i2s_zero_dma_buffer(I2S_SPK);
}

void playbackTask(void *) {
  static int16_t mono[512];
  static int16_t stereo[1024];
  for (;;) {
    if (flushPlayback) {
      while (xStreamBufferReceive(playBuf, mono, sizeof(mono), 0) > 0) {
      }
      i2s_zero_dma_buffer(I2S_SPK);
      flushPlayback = false;
    }
    size_t got = xStreamBufferReceive(playBuf, mono, sizeof(mono), pdMS_TO_TICKS(40));
    if (got == 0) {
      playbackActive = false;
      continue;
    }
    playbackActive = true;
    size_t n = got / 2;
    // Loudness for the talking mouth on the face.
    int32_t sum = 0;
    for (size_t i = 0; i < n; i++) sum += abs(mono[i]);
    int level = n ? sum / (int32_t)n : 0;
    if (level > speakPeak) speakPeak = level;
    int gain = settings.volume * 256 / 100;
    for (size_t i = 0; i < n; i++) {
      int32_t v = ((int32_t)mono[i] * gain) >> 8;
      stereo[2 * i] = stereo[2 * i + 1] = (int16_t)v;
    }
    size_t written = 0;
    i2s_write(I2S_SPK, stereo, n * 4, &written, portMAX_DELAY);
  }
}

// Queues PCM for playback, waiting for room if the buffer is full.
void queuePlayback(const uint8_t *data, size_t len) {
  len &= ~(size_t)1;
  size_t sent = 0;
  while (sent < len && !flushPlayback) {
    sent += xStreamBufferSend(playBuf, data + sent, len - sent, pdMS_TO_TICKS(200));
  }
}

bool playbackIdle() {
  return !playbackActive && xStreamBufferIsEmpty(playBuf) == pdTRUE;
}

// ---------------------------------------------------------------- radio
// Internet radio: Gemini calls play_radio(station); we look the station up in
// the public radio-browser.info directory and stream its MP3 to the speaker.
// Radio diagnostics shown on the screen while a station plays.
volatile uint32_t radioSamples = 0;   // decoded samples sent to the speaker
volatile uint32_t radioNetBytes = 0;  // bytes received from the station
volatile int radioHttp = 0;           // last HTTP status from the station
volatile int radioRate = 0;           // sample rate the decoder reported

class SpeakerOut : public AudioOutput {
 public:
  SpeakerOut() {
    hertz = SPK_RATE;
    bps = 16;
    channels = 2;
  }
  bool begin() override {
    fill = 0;
    return true;
  }
  bool SetRate(int hz) override {
    radioRate = hz;
    if (hz != hertz) {
      hertz = hz;
      i2s_set_sample_rates(I2S_SPK, hz);
    }
    return true;
  }
  bool ConsumeSample(int16_t sample[2]) override {
    // Returning false hands control back to the radio task every 256 samples,
    // so it can react to stop requests (the decoder retries this sample).
    if (fill == 256) {
      flush();
      return false;
    }
    MakeSampleStereo16(sample);
    int gain = settings.volume * 256 / 100;
    frames[fill * 2] = (int16_t)(((int32_t)sample[0] * gain) >> 8);
    frames[fill * 2 + 1] = (int16_t)(((int32_t)sample[1] * gain) >> 8);
    fill++;
    radioSamples++;
    return true;
  }
  void flush() override {
    if (!fill) return;
    size_t written = 0;
    i2s_write(I2S_SPK, frames, fill * 4, &written, portMAX_DELAY);
    fill = 0;
  }
  bool stop() override {
    fill = 0;
    i2s_zero_dma_buffer(I2S_SPK);
    if (hertz != SPK_RATE) {
      hertz = SPK_RATE;
      i2s_set_sample_rates(I2S_SPK, SPK_RATE);
    }
    return true;
  }

 private:
  int16_t frames[512];
  size_t fill = 0;
};

// Streams an http or https URL (following redirects) for the MP3 decoder.
class NetStream : public AudioFileSource {
 public:
  ~NetStream() override { close(); }
  bool open(const char *url) override {
    String u = url;
    for (int hop = 0; hop < 6; hop++) {
      close();
      bool tls = u.startsWith("https://");
      if (!tls && !u.startsWith("http://")) return false;
      String rest = u.substring(tls ? 8 : 7);
      int slash = rest.indexOf('/');
      String hostPort = slash < 0 ? rest : rest.substring(0, slash);
      String path = slash < 0 ? "/" : rest.substring(slash);
      int colon = hostPort.indexOf(':');
      String host = colon < 0 ? hostPort : hostPort.substring(0, colon);
      int port = colon < 0 ? (tls ? 443 : 80) : hostPort.substring(colon + 1).toInt();
      if (tls) {
        auto *c = new WiFiClientSecure();
        c->setInsecure();  // public radio audio; nothing secret is sent
        client = c;
      } else {
        client = new WiFiClient();
      }
      client->setTimeout(6);
      if (!client->connect(host.c_str(), port)) return false;
      client->print("GET " + path + " HTTP/1.0\r\nHost: " + host +
                    "\r\nUser-Agent: GeminiRadio/1.0\r\nAccept: */*\r\nIcy-MetaData: 0\r\nConnection: close\r\n\r\n");
      String status = client->readStringUntil('\n');
      int sp = status.indexOf(' ');
      int code = sp < 0 ? 0 : status.substring(sp + 1).toInt();
      String location;
      for (;;) {
        String line = client->readStringUntil('\n');
        line.trim();
        if (line.isEmpty()) break;
        if (line.substring(0, 9).equalsIgnoreCase("location:")) {
          location = line.substring(9);
          location.trim();
        }
      }
      if (code >= 300 && code < 400 && location.length()) {
        if (location.startsWith("/")) location = String(tls ? "https://" : "http://") + hostPort + location;
        u = location;
        continue;
      }
      Serial.printf("[radio] HTTP %d from %s\n", code, host.c_str());
      radioHttp = code;
      if (code != 200) {
        close();
        return false;
      }
      pos = 0;
      return true;
    }
    return false;
  }
  uint32_t read(void *data, uint32_t len) override {
    uint8_t *p = (uint8_t *)data;
    uint32_t got = 0;
    uint32_t t0 = millis();
    while (got < len && client && client->connected() && millis() - t0 < 5000) {
      int n = client->read(p + got, len - got);
      if (n > 0) {
        got += n;
      } else {
        delay(2);
      }
    }
    pos += got;
    radioNetBytes += got;
    return got;
  }
  uint32_t readNonBlock(void *data, uint32_t len) override {
    if (!client) return 0;
    int avail = client->available();
    if (avail <= 0) return 0;
    int n = client->read((uint8_t *)data, min((uint32_t)avail, len));
    if (n < 0) return 0;
    pos += n;
    radioNetBytes += n;
    return n;
  }
  bool close() override {
    if (client) {
      client->stop();
      delete client;
      client = nullptr;
    }
    return true;
  }
  bool isOpen() override { return client && (client->connected() || client->available()); }
  uint32_t getPos() override { return pos; }

 private:
  WiFiClient *client = nullptr;
  uint32_t pos = 0;
};

// Stations Emad asked for, checked to stream MP3 (Nov 2026).
struct Favorite {
  const char *name;
  const char *aliases;  // lowercase, '|' separated
  const char *url;
};
static const Favorite FAVORITES[] = {
    {"BBC Arabic", "bbc", "https://stream.live.vc.bbcmedia.co.uk/bbc_arabic_radio"},
    {"Monte Carlo Doualiya", "monte carlo|montecarlo|doualiya|mcd",
     "https://montecarlodoualiya128k.ice.infomaniak.ch/mc-doualiya.mp3"},
    {"Middle East Radio", "middle east|sharq|el sharq|al sharq", "https://s2.voscast.com:7387/stream"},
    {"Al Arabiya", "arabiya", "https://stream.radiojar.com/s1mygd1frxquv"},
    {"Quran Cairo", "quran|koran", "https://stream.radiojar.com/8s5u5tpdtwzuv"},
    {"Nogoum FM", "nogoum|nogum|nujoom", "https://stream.zeno.fm/qb1zvsykm98uv"},
    {"Radio 9090", "9090", "https://9090streaming.mobtada.com/9090FMEGYPT"},
    {"DW", "dw|deutsche welle", "https://dw.audiostream.io/dw/1027/mp3/64/dw08"},
};

bool findFavorite(String query, String &url, String &name) {
  query.toLowerCase();
  for (const Favorite &f : FAVORITES) {
    String aliases = f.aliases;
    int start = 0;
    while (start <= (int)aliases.length()) {
      int bar = aliases.indexOf('|', start);
      if (bar < 0) bar = aliases.length();
      String alias = aliases.substring(start, bar);
      if (alias.length() && query.indexOf(alias) >= 0) {
        url = f.url;
        name = f.name;
        return true;
      }
      start = bar + 1;
    }
  }
  return false;
}

SpeakerOut radioOut;
volatile bool radioActive = false;    // the radio task owns the speaker
volatile bool radioStartReq = false;
volatile bool radioStopReq = false;
volatile bool radioFailed = false;
uint32_t radioStartedMs = 0;

String radioDiag() {
  return "net " + String(radioNetBytes / 1024) + "KB http " + String(radioHttp) + " audio " +
         String(radioSamples / 1000) + "k " + String(radioRate / 1000) + "kHz vol " + String(settings.volume);
}
String radioUrl;
String radioName;
bool radioPending = false;            // start once Gemini finishes talking
uint32_t radioPendingMs = 0;

void radioTask(void *) {
  NetStream *file = nullptr;
  AudioFileSourceBuffer *buff = nullptr;
  AudioGeneratorMP3 *mp3 = nullptr;
  auto cleanup = [&]() {
    if (mp3) {
      if (mp3->isRunning()) mp3->stop();
      delete mp3;
      mp3 = nullptr;
    }
    delete buff;
    buff = nullptr;
    if (file) {
      file->close();
      delete file;
      file = nullptr;
    }
    radioOut.stop();
  };
  for (;;) {
    if (radioStopReq) {
      cleanup();
      radioActive = false;
      radioStopReq = false;
    }
    if (radioStartReq) {
      radioStartReq = false;
      cleanup();
      radioActive = true;
      Serial.printf("[radio] %s\n", radioUrl.c_str());
      file = new NetStream();
      file->open(radioUrl.c_str());
      buff = new AudioFileSourceBuffer(file, 64 * 1024);
      mp3 = new AudioGeneratorMP3();
      if (!file->isOpen() || !mp3->begin(buff, &radioOut)) {
        cleanup();
        radioActive = false;
        radioFailed = true;
      }
    }
    if (mp3 && mp3->isRunning()) {
      if (!mp3->loop()) {
        cleanup();
        radioActive = false;
        radioFailed = true;
      }
      vTaskDelay(1);
    } else {
      vTaskDelay(pdMS_TO_TICKS(20));
    }
  }
}

void stopRadio() {
  radioPending = false;
  radioStartReq = false;
  if (!radioActive) return;
  radioStopReq = true;
  uint32_t t0 = millis();
  while (radioStopReq && millis() - t0 < 3000) delay(10);
}

String jsonField(const String &obj, const char *key) {
  String k = String("\"") + key + "\"";
  int i = obj.indexOf(k);
  if (i < 0) return "";
  i += k.length();
  int n = obj.length();
  while (i < n && (obj[i] == ' ' || obj[i] == ':' || obj[i] == '\n')) i++;
  if (i >= n || obj[i] != '"') return "";
  i++;
  String out;
  while (i < n && obj[i] != '"') {
    if (obj[i] == '\\' && i + 1 < n) {
      i++;
      char c = obj[i];
      if (c == 'u' && i + 4 < n) {
        uint32_t cp = strtoul(obj.substring(i + 1, i + 5).c_str(), nullptr, 16);
        i += 5;
        if (cp < 0x80) {
          out += (char)cp;
        } else if (cp < 0x800) {
          out += (char)(0xC0 | (cp >> 6));
          out += (char)(0x80 | (cp & 0x3F));
        } else {
          out += (char)(0xE0 | (cp >> 12));
          out += (char)(0x80 | ((cp >> 6) & 0x3F));
          out += (char)(0x80 | (cp & 0x3F));
        }
        continue;
      }
      out += c == 'n' ? ' ' : c;
      i++;
      continue;
    }
    out += obj[i];
    i++;
  }
  return out;
}

// Raw (unquoted) JSON value such as a number: "amount": 150.5
String jsonRaw(const String &obj, const char *key) {
  String k = String("\"") + key + "\"";
  int i = obj.indexOf(k);
  if (i < 0) return "";
  i += k.length();
  int n = obj.length();
  while (i < n && (obj[i] == ' ' || obj[i] == ':' || obj[i] == '\n')) i++;
  if (i < n && obj[i] == '"') return jsonField(obj, key);
  int start = i;
  while (i < n && (isalnum(obj[i]) || obj[i] == '.' || obj[i] == '-')) i++;
  return obj.substring(start, i);
}

String urlEncode(const String &in) {
  String out;
  const char *hex = "0123456789ABCDEF";
  for (size_t i = 0; i < in.length(); i++) {
    uint8_t c = in[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.') {
      out += (char)c;
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}

// Finds a playable (plain http, MP3) stream for a station name.
bool findStation(const String &query, const String &country, String &url) {
  const char *hosts[] = {"all.api.radio-browser.info", "de1.api.radio-browser.info"};
  for (const char *host : hosts) {
    String u = String("http://") + host +
               "/json/stations/search?hidebroken=true&order=votes&reverse=true&limit=20&name=" +
               urlEncode(query);
    if (country.length() == 2) u += "&countrycode=" + country;
    WiFiClient client;
    HTTPClient http;
    http.begin(client, u);
    http.setUserAgent("GeminiRadio/1.0");
    http.setTimeout(8000);
    http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
    int code = http.GET();
    if (code != 200) {
      http.end();
      continue;
    }
    String body = http.getString();
    http.end();
    int pos = 0;
    for (;;) {
      int s = body.indexOf("\"changeuuid\"", pos);
      if (s < 0) break;
      int e = body.indexOf("\"changeuuid\"", s + 1);
      if (e < 0) e = body.length();
      String obj = body.substring(s, e);
      pos = e;
      String codec = jsonField(obj, "codec");
      codec.toUpperCase();
      if (codec != "MP3") continue;
      String cand = jsonField(obj, "url_resolved");
      if (!cand.startsWith("http")) cand = jsonField(obj, "url");
      if (!cand.startsWith("http") || cand.indexOf(".m3u") >= 0 || cand.indexOf(".pls") >= 0) continue;
      url = cand;
      return true;
    }
    return false;  // directory answered, nothing playable
  }
  return false;
}

// ---------------------------------------------------------------- reminders
// Alarms live in flash so they survive a power cut. Time comes from NTP
// (Egypt time, with summer time).
static const char *EGYPT_TZ = "EET-2EEST,M4.5.5/0,M10.5.4/24";

enum RepeatKind : uint8_t { REPEAT_NONE = 0, REPEAT_DAILY = 1, REPEAT_WEEKLY = 2, REPEAT_MONTHLY = 3 };
enum ReminderKind : uint8_t { KIND_NOTE = 0, KIND_PAYMENT = 1 };

struct Reminder {
  uint32_t at;     // unix time of the next ring
  uint8_t used;
  uint8_t repeat;  // RepeatKind
  uint16_t hhmm;
  uint8_t wdays;   // weekly: bit 0 = Sunday ... bit 6 = Saturday
  uint8_t mday;    // monthly: day of month
  uint8_t kind;    // ReminderKind; for KIND_PAYMENT text is the customer
  uint8_t pad;
  char text[160];
};

// Layout used by the first alarm build, kept to carry old alarms over.
struct ReminderV1 {
  uint32_t at;
  uint8_t used;
  uint8_t daily;
  uint16_t hhmm;
  char text[160];
};

static const int MAX_REMINDERS = 12;
Reminder reminders[MAX_REMINDERS];
String pendingReminder;   // text (or customer) waiting to be spoken
uint8_t pendingKind = KIND_NOTE;
String lastFiredText;     // for snooze
uint8_t lastFiredKind = KIND_NOTE;
uint32_t lastFiredMs = 0;

// After a reminder is spoken it keeps ringing every few minutes until the
// user confirms (two short presses or by voice) or snoozes it (one press).
static const uint32_t RERING_MS = 5 * 60 * 1000UL;
static const uint32_t SNOOZE_MS = 10 * 60 * 1000UL;
static const int MAX_RERINGS = 6;
bool ackActive = false;
String ackText;
uint8_t ackKind = KIND_NOTE;
uint32_t ackNextMs = 0;
int ackRings = 0;

// Countdown timer (kept in RAM: a power cut cancels it).
uint32_t timerEndMs = 0;
bool timerOn = false;
String timerLabel;
bool timerActive() { return timerOn; }
uint32_t timerSecondsLeft() {
  int32_t left = (int32_t)(timerEndMs - millis());
  return left > 0 ? (left + 999) / 1000 : 0;
}

// Shopping "we ran out of" list, one item per line.
String needs;
void loadNeeds() {
  prefs.begin("gemini", true);
  needs = prefs.getString("needs", "");
  prefs.end();
}
void saveNeeds() {
  prefs.begin("gemini", false);
  prefs.putString("needs", needs);
  prefs.end();
}
int needCount() {
  int n = 0;
  for (size_t i = 0; i < needs.length(); i++)
    if (needs[i] == '\n') n++;
  return n;
}
String listNeeds() {
  if (needs.isEmpty()) return "the list is empty";
  String out;
  int n = 1, start = 0;
  while (start < (int)needs.length()) {
    int end = needs.indexOf('\n', start);
    if (end < 0) end = needs.length();
    out += String(n++) + ") " + needs.substring(start, end) + ". ";
    start = end + 1;
  }
  return out;
}
bool removeNeed(int number) {
  int n = 1, start = 0;
  while (start < (int)needs.length()) {
    int end = needs.indexOf('\n', start);
    if (end < 0) end = needs.length();
    if (n++ == number) {
      needs.remove(start, end - start + 1);
      return true;
    }
    start = end + 1;
  }
  return false;
}

void saveReminders() {
  prefs.begin("gemini", false);
  prefs.putBytes("rem2", reminders, sizeof(reminders));
  prefs.end();
}

void loadReminders() {
  memset(reminders, 0, sizeof(reminders));
  prefs.begin("gemini", true);
  bool haveV2 = prefs.getBytesLength("rem2") == sizeof(reminders);
  if (haveV2) prefs.getBytes("rem2", reminders, sizeof(reminders));
  static ReminderV1 old[MAX_REMINDERS];
  bool haveV1 = !haveV2 && prefs.getBytesLength("rem") == sizeof(old);
  if (haveV1) prefs.getBytes("rem", old, sizeof(old));
  prefs.end();
  if (haveV1) {
    for (int i = 0; i < MAX_REMINDERS; i++) {
      reminders[i].at = old[i].at;
      reminders[i].used = old[i].used;
      reminders[i].repeat = old[i].daily ? REPEAT_DAILY : REPEAT_NONE;
      reminders[i].hhmm = old[i].hhmm;
      memcpy(reminders[i].text, old[i].text, sizeof(old[i].text));
    }
    saveReminders();
  }
}

bool clockOk() { return time(nullptr) > 1700000000; }

// hh:mm on the day `days` days from today (no rolling over).
time_t atDay(int hh, int mm, int days) {
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  t.tm_hour = hh;
  t.tm_min = mm;
  t.tm_sec = 0;
  t.tm_mday += days;
  t.tm_isdst = -1;
  return mktime(&t);
}

// Next time the clock shows hh:mm, `days` days from today (0 = next one).
time_t nextAt(int hh, int mm, int days) {
  time_t ts = atDay(hh, mm, days);
  if (days == 0 && ts <= time(nullptr)) ts = atDay(hh, mm, 1);
  return ts;
}

int weekdayOf(time_t ts) {
  struct tm t;
  localtime_r(&ts, &t);
  return t.tm_wday;
}

// Next ring after now for a repeating reminder (or 0 if none).
time_t nextOccurrence(const Reminder &r) {
  int hh = r.hhmm / 100, mm = r.hhmm % 100;
  time_t now = time(nullptr);
  if (r.repeat == REPEAT_DAILY) return nextAt(hh, mm, 0);
  if (r.repeat == REPEAT_WEEKLY) {
    for (int d = 0; d <= 7; d++) {
      time_t ts = atDay(hh, mm, d);
      if (ts > now && (r.wdays & (1 << weekdayOf(ts)))) return ts;
    }
    return 0;
  }
  if (r.repeat == REPEAT_MONTHLY) {
    struct tm base;
    localtime_r(&now, &base);
    for (int m = 0; m <= 12; m++) {
      struct tm t = {};
      t.tm_year = base.tm_year;
      t.tm_mon = base.tm_mon + m;
      t.tm_mday = 1;
      t.tm_isdst = -1;
      mktime(&t);  // normalise year/month
      static const int dim[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
      int y = t.tm_year + 1900;
      int days = dim[t.tm_mon] + (t.tm_mon == 1 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0));
      t.tm_mday = min((int)r.mday, days);
      t.tm_hour = hh;
      t.tm_min = mm;
      t.tm_sec = 0;
      t.tm_isdst = -1;
      time_t ts = mktime(&t);
      if (ts > now) return ts;
    }
    return 0;
  }
  return 0;
}

// "sat,mon" or "saturday" (English) -> bit mask, bit 0 = Sunday.
uint8_t parseWeekdays(String s) {
  s.toLowerCase();
  static const char *names[] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};
  uint8_t mask = 0;
  for (int i = 0; i < 7; i++) {
    if (s.indexOf(names[i]) >= 0) mask |= 1 << i;
  }
  return mask;
}

String fmtTime(time_t ts) {
  struct tm t;
  localtime_r(&ts, &t);
  char buf[40];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M (%A)", &t);
  return buf;
}

String describeRepeat(const Reminder &r) {
  static const char *names[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  switch (r.repeat) {
    case REPEAT_DAILY: return " every day";
    case REPEAT_WEEKLY: {
      String d = " every";
      for (int i = 0; i < 7; i++)
        if (r.wdays & (1 << i)) d += String(" ") + names[i];
      return d;
    }
    case REPEAT_MONTHLY: return " every month on day " + String(r.mday);
  }
  return "";
}

String listReminders() {
  String out;
  int n = 0;
  for (int i = 0; i < MAX_REMINDERS; i++) {
    const Reminder &r = reminders[i];
    if (!r.used) continue;
    n++;
    out += String(i + 1) + ") " + fmtTime(r.at) + describeRepeat(r) + ": " +
           (r.kind == KIND_PAYMENT ? String("payment due from ") : String("")) + r.text + ". ";
  }
  return n ? out : "no reminders";
}

// "Next 17:30, 3 today" for the Ready screen ("" when there is nothing).
String nextReminderLine() {
  time_t now = time(nullptr);
  if (now < 1700000000) return "";
  time_t best = 0;
  struct tm tn;
  localtime_r(&now, &tn);
  int today = 0;
  for (int i = 0; i < MAX_REMINDERS; i++) {
    const Reminder &r = reminders[i];
    if (!r.used) continue;
    if (!best || (time_t)r.at < best) best = r.at;
    time_t at = r.at;
    struct tm tr;
    localtime_r(&at, &tr);
    if (tr.tm_yday == tn.tm_yday && tr.tm_year == tn.tm_year) today++;
  }
  if (!best) return "";
  struct tm tb;
  localtime_r(&best, &tb);
  char buf[32];
  if (tb.tm_yday == tn.tm_yday && tb.tm_year == tn.tm_year) {
    snprintf(buf, sizeof(buf), "Next %02d:%02d, %d today", tb.tm_hour, tb.tm_min, today);
  } else {
    strftime(buf, sizeof(buf), "Next %a %d/%m %H:%M", &tb);
  }
  return buf;
}

int freeReminderSlot() {
  for (int i = 0; i < MAX_REMINDERS; i++)
    if (!reminders[i].used) return i;
  return -1;
}

// Fills the timing of `r` from a set_reminder / shop_payment_due call.
// Returns "" on success or the problem to report back to Gemini.
String scheduleFromCall(const String &call, Reminder &r, const char *defaultTime) {
  String hhmm = jsonField(call, "time");
  if (hhmm.isEmpty() && defaultTime) hhmm = defaultTime;
  int inMin = jsonRaw(call, "in_minutes").toInt();
  int days = max(0, (int)jsonRaw(call, "days_from_today").toInt());
  String repeat = jsonField(call, "repeat");
  if (repeat.isEmpty() && jsonRaw(call, "daily") == "true") repeat = "daily";
  uint8_t wdays = parseWeekdays(jsonField(call, "weekdays") + "," + jsonField(call, "weekday"));
  int mday = jsonRaw(call, "day_of_month").toInt();

  if (inMin > 0) {
    r.at = time(nullptr) + inMin * 60;
    time_t at = r.at;
    struct tm t;
    localtime_r(&at, &t);
    r.hhmm = t.tm_hour * 100 + t.tm_min;
    r.repeat = REPEAT_NONE;
    return "";
  }
  int hh = -1, mm = -1;
  if (hhmm.length()) sscanf(hhmm.c_str(), "%d:%d", &hh, &mm);
  if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return "need time HH:MM or in_minutes";
  r.hhmm = hh * 100 + mm;

  if (repeat == "daily") {
    r.repeat = REPEAT_DAILY;
  } else if (repeat == "weekly") {
    if (!wdays) return "weekly needs weekdays, e.g. sat,mon";
    r.repeat = REPEAT_WEEKLY;
    r.wdays = wdays;
  } else if (repeat == "monthly") {
    if (mday < 1 || mday > 31) return "monthly needs day_of_month 1-31";
    r.repeat = REPEAT_MONTHLY;
    r.mday = mday;
  } else if (wdays) {
    // One time, on the next given weekday.
    Reminder tmp = r;
    tmp.repeat = REPEAT_WEEKLY;
    tmp.wdays = wdays;
    r.at = nextOccurrence(tmp);
    r.repeat = REPEAT_NONE;
    return r.at ? "" : "could not work out the date";
  } else {
    r.repeat = REPEAT_NONE;
    r.at = nextAt(hh, mm, days);
    return "";
  }
  r.at = nextOccurrence(r);
  return r.at ? "" : "could not work out the date";
}

// ---------------------------------------------------------------- Gemini
extern bool recording;
extern bool gateOpen;
void closeGate();

WebSocketsClient ws;
String wsPath;
bool sessionReady = false;
bool waitingForReply = false;
bool turnDone = true;
String closeReason;
// Cost control: Gemini bills the whole conversation again on every turn, so a
// quiet device starts a fresh, empty session instead of carrying old talk.
static const uint32_t FRESH_SESSION_IDLE_MS = 2 * 60 * 1000UL;
uint32_t lastTurnMs = 0;   // last time anything was said or played
int sessionTurns = 0;      // answers in the current session
bool refreshing = false;   // we closed the session on purpose

uint8_t *decodeBuf = nullptr;
size_t decodeBufSize = 0;
uint8_t *fragBuf = nullptr;
size_t fragLen = 0;
size_t fragCap = 0;

// Called by the (locally patched) WebSockets library when the server closes.
void websocketsOnClose(uint16_t code, const char *reason, size_t len) {
  closeReason = String(code) + " ";
  for (size_t i = 0; i < len && i < 120; i++) closeReason += reason[i];
  Serial.printf("[ws] closed by server: %s\n", closeReason.c_str());
}

#include "extras.h"

void sendSetup() {
  String msg;
  msg.reserve(1500);
  msg += "{\"setup\":{\"model\":\"";
  msg += settings.model;
  msg += "\",\"generationConfig\":{\"responseModalities\":[\"AUDIO\"],"
         "\"speechConfig\":{\"voiceConfig\":{\"prebuiltVoiceConfig\":{\"voiceName\":\"Kore\"}}}},"
         "\"systemInstruction\":{\"parts\":[{\"text\":\"";
  msg += SYSTEM_PROMPT;
  msg += memoryPrompt();
  msg += "\"}]},"
         "\"tools\":[{\"googleSearch\":{}},{\"functionDeclarations\":["
         "{\"name\":\"play_radio\",\"description\":\"Play an internet radio station on the device speaker. "
         "Give the station's international name in Latin letters. Built-in favorites: BBC Arabic, "
         "Monte Carlo Doualiya, Middle East Radio (Egyptian Sharq Al Awsat), Al Arabiya, Quran Cairo, Nogoum FM, "
         "Radio 9090, DW. Other stations are searched in a world directory. Never play a different station "
         "than the one asked for; Egyptian General Program (El Bernameg El Aam) has no online stream, so say it is "
         "not available instead. If the result is not_found, try another spelling of the same station.\","
         "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{"
         "\"station\":{\"type\":\"STRING\",\"description\":\"Station name in Latin letters\"},"
         "\"country_code\":{\"type\":\"STRING\",\"description\":\"Optional two letter country code, e.g. EG\"}},"
         "\"required\":[\"station\"]}},"
         "{\"name\":\"stop_radio\",\"description\":\"Stop the radio.\"},"
         "{\"name\":\"get_time\",\"description\":\"Current local date and time in Egypt.\"},"
         "{\"name\":\"set_reminder\",\"description\":\"Set an alarm/reminder. At that time the device plays a "
         "notification sound and you will be asked to say the message. Give in_minutes, or time (HH:MM, 24h, Egypt "
         "time) with optionally days_from_today or weekday for a one-time reminder, or repeat for a repeating one.\","
         "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{"
         "\"message\":{\"type\":\"STRING\",\"description\":\"What to remind about, in the user's exact words\"},"
         "\"time\":{\"type\":\"STRING\",\"description\":\"HH:MM 24-hour\"},"
         "\"days_from_today\":{\"type\":\"INTEGER\",\"description\":\"0 today or next, 1 tomorrow...\"},"
         "\"weekday\":{\"type\":\"STRING\",\"description\":\"One time on the next sun/mon/tue/wed/thu/fri/sat\"},"
         "\"in_minutes\":{\"type\":\"INTEGER\"},"
         "\"repeat\":{\"type\":\"STRING\",\"enum\":[\"none\",\"daily\",\"weekly\",\"monthly\"]},"
         "\"weekdays\":{\"type\":\"STRING\",\"description\":\"For weekly: comma list of sun,mon,tue,wed,thu,fri,sat\"},"
         "\"day_of_month\":{\"type\":\"INTEGER\",\"description\":\"For monthly: 1-31\"}},"
         "\"required\":[\"message\"]}},"
         "{\"name\":\"snooze_reminder\",\"description\":\"Ring the reminder that just rang again after some minutes "
         "(snooze), e.g. when the user says remind me again in 10 minutes.\","
         "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"minutes\":{\"type\":\"INTEGER\"}},"
         "\"required\":[\"minutes\"]}},"
         "{\"name\":\"list_reminders\",\"description\":\"List the alarms/reminders with their numbers.\"},"
         "{\"name\":\"cancel_reminder\",\"description\":\"Cancel a reminder by its number from list_reminders, or 0 for all.\","
         "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"number\":{\"type\":\"INTEGER\"}},"
         "\"required\":[\"number\"]}},"
         "{\"name\":\"reminder_done\",\"description\":\"The user confirms the reminder that just rang is handled; "
         "stops it from ringing again.\"},"
         "{\"name\":\"start_timer\",\"description\":\"Start a countdown timer shown on the screen. Beeps and "
         "announces when it ends. Only one timer at a time; a new one replaces the old.\","
         "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"minutes\":{\"type\":\"INTEGER\"},"
         "\"seconds\":{\"type\":\"INTEGER\"},"
         "\"label\":{\"type\":\"STRING\",\"description\":\"Optional, what the timer is for, user's words\"}}}},"
         "{\"name\":\"cancel_timer\",\"description\":\"Cancel the countdown timer.\"},"
         "{\"name\":\"need_add\",\"description\":\"Add items the shop ran out of (or is low on) to the "
         "restock list.\",\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"items\":{\"type\":\"STRING\","
         "\"description\":\"One or more items separated by commas, in the user's Arabic words\"}},"
         "\"required\":[\"items\"]}},"
         "{\"name\":\"need_list\",\"description\":\"Read the restock list with item numbers (always fetch it again, it can be edited in the sheet).\"},"
         "{\"name\":\"need_remove\",\"description\":\"Remove an item from the restock list by its number from "
         "need_list, or 0 to clear the whole list.\","
         "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"number\":{\"type\":\"INTEGER\"}},"
         "\"required\":[\"number\"]}},"
         "{\"name\":\"remember_fact\",\"description\":\"Save a lasting fact about the user (name, family, "
         "work, likes, dislikes, habits) so you remember it in every future conversation. One short Arabic sentence.\","
         "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"fact\":{\"type\":\"STRING\"},"
         "\"replaces\":{\"type\":\"INTEGER\",\"description\":\"Optional: number of an existing fact this one updates\"}},"
         "\"required\":[\"fact\"]}},"
         "{\"name\":\"forget_fact\",\"description\":\"Forget a saved fact by its number (see list_memory), or 0 to "
         "forget everything.\",\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"number\":{\"type\":\"INTEGER\"}},"
         "\"required\":[\"number\"]}},"
         "{\"name\":\"list_memory\",\"description\":\"List the saved facts about the user with their numbers.\"},"
         "{\"name\":\"get_usage\",\"description\":\"Today's and this month's estimated Gemini API cost and usage "
         "of this device, and the estimated credit left.\"},"
         "{\"name\":\"set_volume\",\"description\":\"Set the speaker volume.\","
         "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{"
         "\"level\":{\"type\":\"INTEGER\",\"description\":\"1 to 100\"}},\"required\":[\"level\"]}}";
  if (settings.sheetUrl.length()) {
    // The shop sheet: item prices and the customers' credit ledger.
    msg += ",{\"name\":\"shop_get_price\",\"description\":\"Look up the price of an item in the shop's price sheet. "
           "Use the item name as the user said it, in Arabic.\","
           "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"item\":{\"type\":\"STRING\"}},\"required\":[\"item\"]}},"
           "{\"name\":\"shop_set_price\",\"description\":\"Set or add an item's price in Egyptian pounds.\","
           "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"item\":{\"type\":\"STRING\"},"
           "\"price\":{\"type\":\"NUMBER\"},\"note\":{\"type\":\"STRING\",\"description\":\"Optional, e.g. pack size\"}},"
           "\"required\":[\"item\",\"price\"]}},"
           "{\"name\":\"shop_add_credit\",\"description\":\"Record in the credit ledger that a customer took goods "
           "without paying (kind=took) or paid back money (kind=paid). Amount in Egyptian pounds. "
           "Repeat the customer name and amount back to the user after recording.\","
           "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"customer\":{\"type\":\"STRING\"},"
           "\"amount\":{\"type\":\"NUMBER\"},\"kind\":{\"type\":\"STRING\",\"enum\":[\"took\",\"paid\"]},"
           "\"note\":{\"type\":\"STRING\",\"description\":\"Optional, e.g. what was taken\"}},"
           "\"required\":[\"customer\",\"amount\",\"kind\"]}},"
           "{\"name\":\"shop_balance\",\"description\":\"How much a customer still owes.\","
           "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"customer\":{\"type\":\"STRING\"}},\"required\":[\"customer\"]}},"
           "{\"name\":\"shop_debtors\",\"description\":\"List everyone who owes money and the total.\"},"
           "{\"name\":\"shop_payment_due\",\"description\":\"Remember the day a customer promised to pay. On that "
           "day the device reminds the user and reads the customer's current balance from the ledger. Give "
           "weekday or days_from_today; time defaults to 10:00.\","
           "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"customer\":{\"type\":\"STRING\"},"
           "\"weekday\":{\"type\":\"STRING\",\"description\":\"sun/mon/tue/wed/thu/fri/sat\"},"
           "\"days_from_today\":{\"type\":\"INTEGER\"},"
           "\"time\":{\"type\":\"STRING\",\"description\":\"HH:MM 24-hour, optional\"}},"
           "\"required\":[\"customer\"]}}";
  }
  msg += "]}]";
  // Short text of what was said, so the face can react (cheap: a few text tokens).
  msg += ",\"inputAudioTranscription\":{},\"outputAudioTranscription\":{}";
  // Old talk is trimmed once the context grows, so each turn stays cheap.
  msg += ",\"contextWindowCompression\":{\"triggerTokens\":12000,\"slidingWindow\":{\"targetTokens\":6000}}";
  if (!settings.handsFree) {
    // Push-to-talk: we mark the start and end of speech ourselves.
    msg += ",\"realtimeInputConfig\":{\"automaticActivityDetection\":{\"disabled\":true}}";
  }
  msg += "}}";
  ws.sendTXT(msg);
}

void sendRealtime(const char *body) {
  String msg = "{\"realtimeInput\":{";
  msg += body;
  msg += "}}";
  ws.sendTXT(msg);
}

String sanitize(const String &in) {
  String out;
  for (size_t i = 0; i < in.length(); i++) {
    if (in[i] != '"' && in[i] != '\\' && (uint8_t)in[i] >= 0x20) out += in[i];
  }
  return out;
}

void sendToolResponse(const String &id, const String &name, const String &result) {
  String msg = "{\"toolResponse\":{\"functionResponses\":[{\"id\":\"" + sanitize(id) + "\",\"name\":\"" +
               sanitize(name) + "\",\"response\":{\"result\":\"" + sanitize(result) + "\"}}]}}";
  ws.sendTXT(msg);
}

int jsonInt(const String &obj, const char *key, int fallback) {
  String k = String("\"") + key + "\"";
  int i = obj.indexOf(k);
  if (i < 0) return fallback;
  i += k.length();
  while (i < (int)obj.length() && (obj[i] == ' ' || obj[i] == ':')) i++;
  return atoi(obj.c_str() + i);
}

// Calls the shop sheet's Apps Script web app and returns its text answer.
String callSheet(const String &query) {
  String url = settings.sheetUrl + (settings.sheetUrl.indexOf('?') >= 0 ? "&" : "?") +
               "token=" + urlEncode(settings.sheetPassword) + "&" + query;
  WiFiClientSecure client;
  client.setCACert(GOOGLE_ROOT_CA);
  HTTPClient http;
  if (!http.begin(client, url)) return "sheet_unreachable";
  http.setTimeout(15000);
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  int code = http.GET();
  String body = code == 200 ? http.getString() : "sheet_error_" + String(code);
  http.end();
  Serial.printf("[sheet] %d %s\n", code, body.c_str());
  return body;
}

// The restock list goes to the shop sheet when one is connected. Items saved on the
// device before that are moved over once. False when the sheet script is too old
// (no need_* actions) or unreachable; the device keeps the list itself then.
bool sheetHasNeeds = true, sheetNeedsChecked = false;
bool moveNeedsToSheet() {
  if (sheetNeedsChecked && needs.isEmpty()) return true;  // checked once already this power-on
  String r = callSheet("action=need_list");
  sheetHasNeeds = !r.startsWith("sheet_") && r.indexOf("أمر مش معروف") < 0 && r.indexOf("خطأ") < 0;
  if (!sheetHasNeeds) return false;
  sheetNeedsChecked = true;
  if (needs.length()) {
    String items = needs;
    items.trim();
    items.replace("\n", ",");
    String a = callSheet("action=need_add&items=" + urlEncode(items));
    if (!a.startsWith("sheet_")) {
      needs = "";
      saveNeeds();
    }
  }
  return true;
}

String needsNote() {
  if (settings.sheetUrl.isEmpty() || sheetHasNeeds) return "";
  return " (saved on the device: the shop sheet script must be updated to keep the list in the sheet)";
}

void handleToolCall(const char *msg) {
  String body(strstr(msg, "\"toolCall\""));
  // Walk the functionCalls array object by object (key order is not fixed:
  // Gemini usually sends name, args, then id).
  int pos = body.indexOf('[', body.indexOf("\"functionCalls\""));
  if (pos < 0) return;
  for (;;) {
    int s = body.indexOf('{', pos);
    if (s < 0) break;
    int depth = 0;
    bool inStr = false;
    int e = s;
    for (; e < (int)body.length(); e++) {
      char c = body[e];
      if (inStr) {
        if (c == '\\') e++;
        else if (c == '"') inStr = false;
      } else if (c == '"') {
        inStr = true;
      } else if (c == '{') {
        depth++;
      } else if (c == '}') {
        if (--depth == 0) break;
      } else if (c == ']' && depth == 0) {
        break;
      }
    }
    if (depth != 0) break;
    String call = body.substring(s, e + 1);
    pos = e + 1;
    int next = pos;
    while (next < (int)body.length() && (body[next] == ' ' || body[next] == '\n' || body[next] == '\r')) next++;
    String id = jsonField(call, "id");
    String name = jsonField(call, "name");
    Serial.printf("[tool] %s\n", name.c_str());
    turnDone = false;
    if (name == "play_radio") {
      String station = jsonField(call, "station");
      String country = jsonField(call, "country_code");
      country.toUpperCase();
      setState(State::Thinking, "Finding " + station);
      drawScreen();
      String url;
      String favName;
      if (findFavorite(station, url, favName)) station = favName;
      if (url.length() || findStation(station, country, url) ||
          (country.length() && findStation(station, "", url))) {
        stopRadio();
        radioUrl = url;
        radioName = station;
        radioPending = true;
        radioPendingMs = millis();
        sendToolResponse(id, name, "playing " + station);
      } else {
        sendToolResponse(id, name, "not_found");
        setState(State::Thinking, "Not found: " + station);
      }
    } else if (name == "stop_radio") {
      stopRadio();
      sendToolResponse(id, name, "stopped");
    } else if (name.startsWith("shop_")) {
      setState(State::Thinking, "Checking the shop sheet");
      drawScreen();
      String q;
      if (name == "shop_get_price") {
        q = "action=get_price&item=" + urlEncode(jsonField(call, "item"));
      } else if (name == "shop_set_price") {
        q = "action=set_price&item=" + urlEncode(jsonField(call, "item")) + "&price=" + urlEncode(jsonRaw(call, "price")) +
            "&note=" + urlEncode(jsonField(call, "note"));
      } else if (name == "shop_add_credit") {
        q = "action=add_credit&customer=" + urlEncode(jsonField(call, "customer")) +
            "&amount=" + urlEncode(jsonRaw(call, "amount")) + "&kind=" + urlEncode(jsonField(call, "kind")) +
            "&note=" + urlEncode(jsonField(call, "note"));
      } else if (name == "shop_balance") {
        q = "action=balance&customer=" + urlEncode(jsonField(call, "customer"));
      } else {
        q = "action=debtors";
      }
      sendToolResponse(id, name, callSheet(q));
    } else if (name == "get_time") {
      sendToolResponse(id, name, clockOk() ? "now " + fmtTime(time(nullptr)) : "clock not synced yet");
    } else if (name == "set_reminder" || name == "shop_payment_due") {
      bool payment = name == "shop_payment_due";
      String text = jsonField(call, payment ? "customer" : "message");
      int slot = freeReminderSlot();
      if (!clockOk()) {
        sendToolResponse(id, name, "clock not synced yet, try again in a minute");
      } else if (slot < 0) {
        sendToolResponse(id, name, "reminder list is full (12), cancel one first");
      } else if (text.isEmpty()) {
        sendToolResponse(id, name, payment ? "need the customer name" : "need the message");
      } else {
        Reminder r = {};
        r.used = 1;
        r.kind = payment ? KIND_PAYMENT : KIND_NOTE;
        strlcpy(r.text, text.c_str(), sizeof(r.text));
        String err = scheduleFromCall(call, r, payment ? "10:00" : nullptr);
        if (err.length()) {
          sendToolResponse(id, name, err);
        } else {
          reminders[slot] = r;
          saveReminders();
          sendToolResponse(id, name, "reminder " + String(slot + 1) + " set for " + fmtTime(r.at) +
                                         describeRepeat(r) + ", now is " + fmtTime(time(nullptr)));
        }
      }
    } else if (name == "snooze_reminder") {
      int minutes = jsonRaw(call, "minutes").toInt();
      if (minutes <= 0) minutes = 10;
      int slot = freeReminderSlot();
      if (lastFiredText.isEmpty() || millis() - lastFiredMs > 2 * 3600 * 1000UL) {
        sendToolResponse(id, name, "no reminder rang recently; use set_reminder instead");
      } else if (slot < 0) {
        sendToolResponse(id, name, "reminder list is full (12), cancel one first");
      } else {
        Reminder r = {};
        r.used = 1;
        r.kind = lastFiredKind;
        r.at = time(nullptr) + minutes * 60;
        strlcpy(r.text, lastFiredText.c_str(), sizeof(r.text));
        reminders[slot] = r;
        saveReminders();
        ackActive = false;
        screenDirty = true;
        sendToolResponse(id, name, "snoozed " + String(minutes) + " minutes, will ring at " + fmtTime(r.at));
      }
    } else if (name == "reminder_done") {
      ackActive = false;
      screenDirty = true;
      sendToolResponse(id, name, "ok, it will not ring again");
    } else if (name == "start_timer") {
      long secs = (long)jsonInt(call, "minutes", 0) * 60 + jsonInt(call, "seconds", 0);
      if (secs <= 0 || secs > 24L * 3600) {
        sendToolResponse(id, name, "need minutes or seconds (up to 24 hours)");
      } else {
        timerEndMs = millis() + secs * 1000UL;
        timerLabel = jsonField(call, "label");
        timerOn = true;
        screenDirty = true;
        sendToolResponse(id, name, "timer started for " + String(secs / 60) + " min " + String(secs % 60) + " s");
      }
    } else if (name == "cancel_timer") {
      bool was = timerOn;
      timerOn = false;
      screenDirty = true;
      sendToolResponse(id, name, was ? "timer cancelled" : "no timer running");
    } else if (name.startsWith("need_") && settings.sheetUrl.length() && moveNeedsToSheet()) {
      // The restock list lives in the shop sheet (tab "النواقص") so it can be seen and kept there.
      String q = "action=" + name;
      if (name == "need_add") q += "&items=" + urlEncode(jsonField(call, "items"));
      if (name == "need_remove") q += "&number=" + jsonRaw(call, "number");
      sendToolResponse(id, name, callSheet(q));
    } else if (name == "need_add") {
      String items = jsonField(call, "items");
      items.replace("،", ",");
      int added = 0, start = 0;
      while (start <= (int)items.length()) {
        int end = items.indexOf(',', start);
        if (end < 0) end = items.length();
        String it = items.substring(start, end);
        it.trim();
        it.replace("\n", " ");
        if (it.length() && needs.length() + it.length() < 1800 && ("\n" + needs).indexOf("\n" + it + "\n") < 0) {
          needs += it + "\n";
          added++;
        }
        start = end + 1;
      }
      saveNeeds();
      sendToolResponse(id, name, "added " + String(added) + ", the list now has " + String(needCount()) + " items" +
                                     needsNote());
    } else if (name == "need_list") {
      sendToolResponse(id, name, listNeeds() + needsNote());
    } else if (name == "need_remove") {
      int n = jsonRaw(call, "number").toInt();
      if (n == 0) {
        needs = "";
        saveNeeds();
        sendToolResponse(id, name, "list cleared" + needsNote());
      } else if (removeNeed(n)) {
        saveNeeds();
        sendToolResponse(id, name, "removed, " + String(needCount()) + " items left" + needsNote());
      } else {
        sendToolResponse(id, name, "no item with that number");
      }
    } else if (name == "list_reminders") {
      sendToolResponse(id, name, listReminders());
    } else if (name == "cancel_reminder") {
      int n = jsonRaw(call, "number").toInt();
      if (n == 0) {
        memset(reminders, 0, sizeof(reminders));
        saveReminders();
        sendToolResponse(id, name, "all reminders cancelled");
      } else if (n >= 1 && n <= MAX_REMINDERS && reminders[n - 1].used) {
        reminders[n - 1].used = 0;
        saveReminders();
        sendToolResponse(id, name, "reminder " + String(n) + " cancelled");
      } else {
        sendToolResponse(id, name, "no reminder with that number");
      }
    } else if (name == "remember_fact") {
      String r = rememberFact(jsonField(call, "fact"), jsonInt(call, "replaces", 0));
      if (r.startsWith("saved")) vibrate(VIB_TAP);
      sendToolResponse(id, name, r);
    } else if (name == "forget_fact") {
      sendToolResponse(id, name, forgetFact(jsonInt(call, "number", -1)));
    } else if (name == "list_memory") {
      sendToolResponse(id, name, listMemory());
    } else if (name == "get_usage") {
      sendToolResponse(id, name, usageReport());
    } else if (name == "set_volume") {
      settings.volume = constrain(jsonInt(call, "level", settings.volume), 1, 100);
      saveSettings();
      sendToolResponse(id, name, "volume " + String(settings.volume));
    } else if (name.length()) {
      sendToolResponse(id, name, "unknown function");
    }
    if (next >= (int)body.length() || body[next] != ',') break;
  }
}

bool ensureDecodeBuf(size_t need) {
  if (need <= decodeBufSize) return true;
  free(decodeBuf);
  decodeBuf = (uint8_t *)ps_malloc(need);
  decodeBufSize = decodeBuf ? need : 0;
  return decodeBuf != nullptr;
}

void handleServerMessage(char *msg, size_t len) {
  msg[len] = 0;  // payload buffers always have one spare byte
  faceNoteMessage(msg);

  if (strstr(msg, "\"setupComplete\"")) {
    sessionReady = true;
    closeReason = "";
    sessionTurns = 0;
    refreshing = false;
    setState(State::Ready);
  }

  // Audio chunks: serverContent.modelTurn.parts[].inlineData.data (base64 PCM).
  char *p = msg;
  while ((p = strstr(p, "\"data\"")) != nullptr) {
    p += 6;
    while (*p == ' ' || *p == ':' || *p == '\n' || *p == '\r' || *p == '\t') p++;
    if (*p != '"') continue;
    char *start = p + 1;
    char *end = strchr(start, '"');
    if (!end) break;
    size_t b64len = end - start;
    p = end + 1;
    if (recording) continue;  // user is holding the button; drop old speech
    if (gateOpen) closeGate();  // Gemini decided we finished talking
    if (radioActive) stopRadio();
    if (!ensureDecodeBuf(b64len * 3 / 4 + 4)) continue;
    size_t outLen = 0;
    if (mbedtls_base64_decode(decodeBuf, decodeBufSize, &outLen, (const unsigned char *)start, b64len) == 0 &&
        outLen > 0) {
      setState(State::Speaking);
      waitingForReply = false;
      queuePlayback(decodeBuf, outLen);
    }
  }

  if (strstr(msg, "\"toolCall\"") && !strstr(msg, "\"toolCallCancellation\"")) {
    handleToolCall(msg);
  }

  if (strstr(msg, "\"interrupted\"")) {
    flushPlayback = true;
  }
  noteUsage(msg, strstr(msg, "\"turnComplete\"") != nullptr);
  if (strstr(msg, "\"turnComplete\"")) {
    turnDone = true;
    sessionTurns++;
    lastTurnMs = millis();
  }
  if (strstr(msg, "\"error\"")) {
    Serial.printf("[gemini] %.300s\n", msg);
  }
}

void appendFragment(const uint8_t *data, size_t len) {
  if (fragLen + len + 1 > fragCap) {
    size_t cap = max(fragCap * 2, fragLen + len + 1);
    uint8_t *n = (uint8_t *)ps_realloc(fragBuf, cap);
    if (!n) return;
    fragBuf = n;
    fragCap = cap;
  }
  memcpy(fragBuf + fragLen, data, len);
  fragLen += len;
}

void wsEvent(WStype_t type, uint8_t *payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED:
      Serial.println("[ws] connected");
      setState(State::Connecting, "Starting session");
      sessionReady = false;
      sendSetup();
      break;
    case WStype_DISCONNECTED:
      Serial.println("[ws] disconnected");
      sessionReady = false;
      if (refreshing) {
        setState(State::Connecting, "Fresh session");
      } else if (!closeReason.isEmpty()) {
        setState(State::Error, closeReason);
      } else if (state != State::Error) {
        setState(State::Connecting, "Reconnecting");
      }
      break;
    case WStype_TEXT:
    case WStype_BIN:
      if (payload && length) handleServerMessage((char *)payload, length);
      break;
    case WStype_FRAGMENT_TEXT_START:
    case WStype_FRAGMENT_BIN_START:
      fragLen = 0;
      appendFragment(payload, length);
      break;
    case WStype_FRAGMENT:
      appendFragment(payload, length);
      break;
    case WStype_FRAGMENT_FIN:
      appendFragment(payload, length);
      if (fragBuf && fragLen) handleServerMessage((char *)fragBuf, fragLen);
      fragLen = 0;
      break;
    default:
      break;
  }
}

void connectGemini() {
  wsPath = String(GEMINI_PATH) + settings.apiKey;
  ws.beginSslWithCA(GEMINI_HOST, 443, wsPath.c_str(), GOOGLE_ROOT_CA, "");
  ws.onEvent(wsEvent);
  ws.setReconnectInterval(4000);
  setState(State::Connecting);
}

// ---------------------------------------------------------------- mic
bool recording = false;       // push-to-talk: button held
int16_t micChunk[MIC_CHUNK_SAMPLES];
size_t micFill = 0;
char *micJson = nullptr;
size_t micJsonSize = 0;

// Hands-free gate: audio is only streamed while someone is speaking, so the
// API is not billed for hours of room silence and the speaker is not heard.
static const int PREROLL_CHUNKS = 3;          // 300 ms kept from before speech
static const uint32_t HANG_MS = 1500;         // keep streaming after speech stops
static const uint32_t ECHO_GUARD_MS = 600;    // ignore mic right after playback
int16_t preroll[PREROLL_CHUNKS][MIC_CHUNK_SAMPLES];
int prerollCount = 0;
int prerollHead = 0;
bool gateOpen = false;
uint32_t lastLoudMs = 0;
uint32_t lastPlaybackMs = 0;
int micLevel = 0;

void sendPcm(const int16_t *samples, size_t count) {
  if (count == 0) return;
  size_t bytes = count * 2;
  size_t b64 = 0;
  const char *head = "{\"realtimeInput\":{\"audio\":{\"mimeType\":\"audio/pcm;rate=16000\",\"data\":\"";
  const char *tail = "\"}}}";
  size_t headLen = strlen(head);
  size_t need = headLen + (bytes + 2) / 3 * 4 + strlen(tail) + 2;
  if (need > micJsonSize) {
    free(micJson);
    micJson = (char *)ps_malloc(need);
    micJsonSize = micJson ? need : 0;
    if (!micJson) return;
  }
  memcpy(micJson, head, headLen);
  mbedtls_base64_encode((unsigned char *)micJson + headLen, micJsonSize - headLen, &b64,
                        (const unsigned char *)samples, bytes);
  strcpy(micJson + headLen + b64, tail);
  ws.sendTXT(micJson, headLen + b64 + strlen(tail));
}

uint32_t thinkingSinceMs = 0;

void closeGate() {
  if (!gateOpen) return;
  gateOpen = false;
  thinkingSinceMs = millis();
  sendRealtime("\"audioStreamEnd\":true");
  waitingForReply = true;
  turnDone = false;
  setState(State::Thinking);
}

// Hands-free: decide what to do with one finished 100 ms chunk.
void handsFreeChunk() {
  int64_t sum = 0;
  for (size_t i = 0; i < MIC_CHUNK_SAMPLES; i++) sum += (int32_t)micChunk[i] * micChunk[i];
  micLevel = (int)sqrt((double)sum / MIC_CHUNK_SAMPLES);
  uint32_t now = millis();

  bool speakerBusy = !playbackIdle() || radioActive || radioPending || radioStartReq || now - lastPlaybackMs < ECHO_GUARD_MS;
  if (speakerBusy || !sessionReady) {
    // Half duplex: never send our own speaker sound back to Gemini.
    prerollCount = 0;
    if (gateOpen && !sessionReady) gateOpen = false;
    return;
  }

  bool loud = micLevel > settings.micThreshold;
  if (loud) {
    if (!gateOpen) {
      gateOpen = true;
      for (int i = 0; i < prerollCount; i++) {
        int idx = (prerollHead - prerollCount + i + PREROLL_CHUNKS) % PREROLL_CHUNKS;
        sendPcm(preroll[idx], MIC_CHUNK_SAMPLES);
      }
      prerollCount = 0;
      setState(State::Listening);
    }
    lastLoudMs = now;
    sendPcm(micChunk, MIC_CHUNK_SAMPLES);
  } else if (gateOpen) {
    sendPcm(micChunk, MIC_CHUNK_SAMPLES);
    if (now - lastLoudMs > HANG_MS) closeGate();
  } else {
    memcpy(preroll[prerollHead], micChunk, sizeof(micChunk));
    prerollHead = (prerollHead + 1) % PREROLL_CHUNKS;
    if (prerollCount < PREROLL_CHUNKS) prerollCount++;
  }
}

void onMicChunk() {
  if (settings.handsFree) {
    handsFreeChunk();
  } else {
    sendPcm(micChunk, micFill);
  }
  micFill = 0;
}

void readMic() {
  static int32_t raw[512];  // 256 stereo frames
  size_t got = 0;
  if (i2s_read(I2S_MIC, raw, sizeof(raw), &got, pdMS_TO_TICKS(10)) != ESP_OK || got == 0) return;
  size_t frames = got / 8;
  // The INMP441 drives only one slot; use whichever slot carries signal.
  int64_t e0 = 0, e1 = 0;
  for (size_t i = 0; i < frames; i++) {
    e0 += llabs((int64_t)(raw[2 * i] >> 14));
    e1 += llabs((int64_t)(raw[2 * i + 1] >> 14));
  }
  int slot = e1 > e0 ? 1 : 0;
  for (size_t i = 0; i < frames; i++) {
    int32_t s = raw[2 * i + slot] >> 14;
    if (s > 32767) s = 32767;
    if (s < -32768) s = -32768;
    micChunk[micFill++] = (int16_t)s;
    if (micFill == MIC_CHUNK_SAMPLES) onMicChunk();
  }
}

void startTalking() {
  stopRadio();
  flushPlayback = true;  // barge-in: stop whatever Gemini is saying
  micFill = 0;
  i2s_start(I2S_MIC);
  sendRealtime("\"activityStart\":{}");
  vibrate(VIB_TAP);
  recording = true;
  turnDone = false;
  setState(State::Listening);
}

void stopTalking() {
  recording = false;
  readMic();
  sendPcm(micChunk, micFill);
  micFill = 0;
  i2s_stop(I2S_MIC);
  sendRealtime("\"activityEnd\":{}");
  waitingForReply = true;
  setState(State::Thinking);
}

// ---------------------------------------------------------------- reminder ringing
// Queues `count` beeps of the given pitch on the speaker.
void queueBeeps(int count, float freq, int noteMs = 180, int gapMs = 170) {
  static const int RATE = SPK_RATE;
  int note = noteMs * RATE / 1000, gap = gapMs * RATE / 1000;
  size_t samples = (size_t)count * (note + gap) + RATE / 4;
  int16_t *pcm = (int16_t *)ps_calloc(samples, 2);
  if (!pcm) return;
  size_t pos = 0;
  for (int n = 0; n < count; n++) {
    for (int i = 0; i < note; i++) {
      // Flat beep with a short fade in/out so it does not click.
      float env = fminf(1.0f, fminf(i, note - i) / (0.01f * RATE));
      pcm[pos++] = (int16_t)(env * 14000.0f * sinf(2.0f * PI * freq * i / RATE));
    }
    pos += gap;
  }
  queuePlayback((const uint8_t *)pcm, samples * 2);
  free(pcm);
}

// Three clear beeps before a reminder is spoken.
void queueChime() { queueBeeps(3, 1760.0f); }

// One short press after a reminder: ring again in 10 minutes.
void ackSnooze() {
  if (!ackActive) return;
  ackNextMs = millis() + SNOOZE_MS;
  ackRings = 0;
  queueBeeps(1, 880.0f);
  vibrate(VIB_DOUBLE);
  setState(State::Ready, "Snoozed 10 minutes");
  faceSetMood(Mood::Wink, 2500);
}

// Two short presses after a reminder: handled, stop ringing.
void ackDone() {
  if (!ackActive) return;
  ackActive = false;
  queueBeeps(2, 1320.0f, 110, 90);
  vibrate(VIB_DOUBLE);
  setState(State::Ready, "Reminder done");
  faceSetMood(Mood::Happy, 3000);
}

void sendClientText(const String &text) {
  String msg = "{\"clientContent\":{\"turns\":[{\"role\":\"user\",\"parts\":[{\"text\":\"" + sanitize(text) +
               "\"}]}],\"turnComplete\":true}}";
  ws.sendTXT(msg);
}

bool pendingIsRering = false;

void checkReminders() {
  static uint32_t lastCheck = 0;
  if (millis() - lastCheck < 1000) return;
  lastCheck = millis();
  // The countdown timer and re-rings run on the device's own clock.
  if (timerOn && state == State::Ready) screenDirty = true;  // tick the countdown
  if (timerOn && (int32_t)(timerEndMs - millis()) <= 0 && pendingReminder.isEmpty()) {
    timerOn = false;
    screenDirty = true;
    pendingReminder = timerLabel.length() ? "انتهى وقت العداد: " + timerLabel : String("انتهى وقت العداد");
    pendingKind = KIND_NOTE;
    pendingIsRering = false;
  }
  if (ackActive && (int32_t)(millis() - ackNextMs) >= 0 && pendingReminder.isEmpty()) {
    if (ackRings >= MAX_RERINGS) {
      ackActive = false;  // give up after half an hour without an answer
      screenDirty = true;
    } else {
      pendingReminder = ackText;
      pendingKind = ackKind;
      pendingIsRering = true;
    }
  }
  if (pendingReminder.isEmpty() && clockOk()) {
    time_t now = time(nullptr);
    for (int i = 0; i < MAX_REMINDERS; i++) {
      Reminder &r = reminders[i];
      if (!r.used || r.at > now) continue;
      pendingReminder = r.text;
      pendingKind = r.kind;
      pendingIsRering = false;
      if (now - r.at > 120) pendingReminder += " (this reminder was missed while the device was off)";
      time_t next = r.repeat != REPEAT_NONE ? nextOccurrence(r) : 0;
      if (next) {
        r.at = next;
      } else {
        r.used = 0;
      }
      saveReminders();
      break;
    }
  }
  if (pendingReminder.length() && sessionReady && !recording && !gateOpen) {
    stopRadio();
    flushPlayback = true;
    uint32_t t0 = millis();
    while (flushPlayback && millis() - t0 < 500) delay(5);
    queueChime();
    vibrate(VIB_REMINDER);
    turnDone = false;
    lastFiredText = pendingReminder;
    lastFiredKind = pendingKind;
    lastFiredMs = millis();
    // Keep ringing every 5 minutes until the user answers.
    if (!pendingIsRering) ackRings = 0;
    ackRings++;
    ackActive = true;
    ackText = pendingReminder;
    ackKind = pendingKind;
    ackNextMs = millis() + RERING_MS;
    if (pendingKind == KIND_PAYMENT) {
      setState(State::Speaking, "Payment due");
      drawScreen();
      String balance = settings.sheetUrl.length()
                           ? callSheet("action=balance&customer=" + urlEncode(pendingReminder))
                           : String("ledger not connected");
      sendClientText("[Payment due reminder from the device alarm] Tell the user briefly in Egyptian Arabic, "
                     "starting with the word تذكير, that today the customer " + pendingReminder +
                     " is supposed to pay, and how much they owe according to the ledger: " + balance);
    } else {
      setState(State::Speaking, "Reminder");
      sendClientText(
          "[Reminder from the device alarm] Say to the user, in Egyptian Arabic, the word تذكير then exactly this "
          "reminder in the same words, nothing else: " +
          pendingReminder + (pendingIsRering ? " (repeat: the user has not confirmed it yet)" : ""));
    }
    pendingReminder = "";
  }
}

// ---------------------------------------------------------------- setup portal
bool talkPressed() {
  return digitalRead(PIN_TALK) == LOW || digitalRead(PIN_BOOT) == LOW;
}

#include "portal.h"

void setup() {
  Serial.begin(115200);
  pinMode(PIN_TALK, INPUT_PULLUP);
  pinMode(PIN_BOOT, INPUT_PULLUP);

  loadSettings();
  loadReminders();
  loadNeeds();
  loadUsage();
  loadMemory();
  setupVibration();
  vibrate(VIB_TEST);  // a short buzz at power-on shows the motor is wired right

  Wire.begin(PIN_OLED_SDA, PIN_OLED_SCL);
  oled.setBusClock(400000);
  oled.begin();
  if (settings.flip) oled.setDisplayRotation(U8G2_R2);

  uint8_t *storage = (uint8_t *)ps_malloc(PLAY_BUF_BYTES + 1);
  playBuf = xStreamBufferCreateStatic(PLAY_BUF_BYTES, 1, storage, &playBufStruct);
  setupI2S();
  xTaskCreatePinnedToCore(playbackTask, "play", 4096, nullptr, 5, nullptr, 1);
  xTaskCreatePinnedToCore(radioTask, "radio", 16384, nullptr, 1, nullptr, 1);

  // Offer the setup page for 3 seconds after power-on.
  setState(State::Boot, "Press the button now for setup (Wi-Fi, key, update)");
  drawScreen();
  bool wantSetup = false;
  uint32_t t0 = millis();
  while (millis() - t0 < 3000) {
    if (talkPressed()) {
      wantSetup = true;
      break;
    }
    delay(20);
  }
  while (talkPressed()) delay(20);

  WiFi.mode(WIFI_STA);
  loadNets();
  bool firstRun = settings.apiKey.isEmpty() || netCount() == 0;
  if (wantSetup || firstRun) runPortal(firstRun, "Join Wi-Fi 'Gemini-Setup' then open 192.168.4.1");

  // Join the strongest saved network; if none is around, open the setup page and try again.
  while (WiFi.status() != WL_CONNECTED && !connectKnown())
    runPortal(false, "No saved Wi-Fi here. Join 'Gemini-Setup' on your phone");
  WiFi.setSleep(false);  // lower latency for streaming audio
  configTzTime(EGYPT_TZ, "pool.ntp.org", "time.google.com");

  if (settings.apiKey.isEmpty()) {
    setState(State::Error, "No API key. Restart and press the button to set it.");
    drawScreen();
    return;
  }
  connectGemini();
  if (settings.handsFree) i2s_start(I2S_MIC);
}

uint32_t ackPressMs = 0, ackClickMs = 0;
int ackClicks = 0;
bool ackHeld = false;

void loop() {
  if (settings.apiKey.isEmpty()) {
    delay(100);
    return;
  }
  ws.loop();

  static bool lastPressed = false;
  static uint32_t lastChange = 0;
  bool pressed = talkPressed();
  if (pressed != lastPressed && millis() - lastChange > 30) {
    lastChange = millis();
    lastPressed = pressed;
    if (pressed && (radioActive || radioPending) && (settings.handsFree || !sessionReady)) {
      stopRadio();
      setState(State::Ready);
    } else if (pressed && state == State::Error) {
      closeReason = "";
      setState(State::Connecting, "Retrying");
    } else if (ackActive && !recording) {
      // A reminder is waiting for an answer: short presses answer it,
      // holding the button still talks (handled below).
      if (pressed) {
        vibrate(VIB_TAP);
        ackPressMs = millis();
        ackHeld = true;
      } else if (ackHeld) {
        ackHeld = false;
        if (++ackClicks >= 2) {
          ackClicks = 0;
          ackDone();
        } else {
          ackClickMs = millis();
        }
      }
    } else if (settings.handsFree) {
      if (pressed && state == State::Speaking) {
        flushPlayback = true;  // stop talking
        vibrate(VIB_TAP);
      }
    } else if (pressed && sessionReady) {
      startTalking();
    } else if (!pressed && recording) {
      stopTalking();
    }
  }
  if (ackHeld && !settings.handsFree && sessionReady && millis() - ackPressMs > 400) {
    ackHeld = false;  // a long press: the user wants to talk
    ackClicks = 0;
    startTalking();
  }
  if (ackClicks == 1 && !ackHeld && millis() - ackClickMs > 500) {
    ackClicks = 0;
    ackSnooze();
  }
  if (!ackActive) ackClicks = 0, ackHeld = false;

  if (!playbackIdle() || radioActive) lastPlaybackMs = millis();
  if (recording || gateOpen || !turnDone || !playbackIdle() || radioActive || radioPending ||
      pendingReminder.length())
    lastTurnMs = millis();
  if (sessionReady && sessionTurns > 0 && millis() - lastTurnMs > FRESH_SESSION_IDLE_MS) {
    Serial.println("[gemini] idle: starting a fresh session to keep the cost down");
    refreshing = true;
    sessionReady = false;
    closeReason = "";
    ws.disconnect();  // the library reconnects by itself and sends a new setup
  }

  // Start the radio once Gemini has finished announcing it.
  if (radioPending && ((turnDone && playbackIdle()) || millis() - radioPendingMs > 10000)) {
    radioPending = false;
    radioFailed = false;
    radioNote = "";
    radioSamples = radioNetBytes = 0;
    radioHttp = radioRate = 0;
    radioStartedMs = millis();
    radioStartReq = true;
    setState(State::Radio, radioName);
  }
  checkReminders();
  checkUsageWarning(sessionReady && state == State::Ready && turnDone && playbackIdle() && !recording &&
                    !gateOpen && !radioActive && !radioPending && pendingReminder.isEmpty());
  static uint32_t lastClockDraw = 0;
  if ((state == State::Ready || state == State::Connecting) && millis() - lastClockDraw > 5000) {
    lastClockDraw = millis();
    screenDirty = true;
  }

  // While the radio plays, show what is happening; give up if no sound comes.
  static uint32_t lastRadioDraw = 0;
  if (state == State::Radio && millis() - lastRadioDraw > 1000) {
    lastRadioDraw = millis();
    setState(State::Radio, radioName + " " + radioDiag());
    if (radioActive && radioSamples == 0 && millis() - radioStartedMs > 12000) {
      Serial.printf("[radio] no audio: %s\n", radioDiag().c_str());
      stopRadio();
      radioFailed = true;
    }
  }
  if (radioFailed) {
    radioFailed = false;
    String why = radioHttp == 0     ? "could not connect"
                 : radioHttp != 200 ? "station answered HTTP " + String(radioHttp)
                 : radioNetBytes == 0 ? "station sent no data"
                                      : "data came but it is not MP3 audio";
    radioNote = "Radio failed: " + why + " | " + radioDiag();
    setState(State::Ready, radioNote);
    if (sessionReady) {
      turnDone = false;
      sendClientText("[device] The radio station " + radioName + " did not play (" + why +
                     "). Tell the user briefly in Egyptian Arabic that it did not work.");
    }
  }

  if (settings.handsFree) {
    readMic();
  } else if (recording) {
    readMic();
  }
  if (!recording && !gateOpen && sessionReady && turnDone && playbackIdle() &&
      (state == State::Speaking || state == State::Thinking)) {
    setState(State::Ready);
  }
  // Hands-free: a noise that was not speech gets no answer; stop waiting.
  if (settings.handsFree && state == State::Thinking && millis() - thinkingSinceMs > 10000) {
    turnDone = true;
    setState(State::Ready);
    faceSetMood(Mood::Confused, 2500);
  }

  // Hands-free: show the mic level while idle, to help tune the threshold.
  static uint32_t lastLevelDraw = 0;
  if (settings.handsFree && state == State::Ready && !faceVisible && millis() - lastLevelDraw > 500) {
    lastLevelDraw = millis();
    oled.setDrawColor(0);
    oled.drawBox(0, 54, 128, 10);
    oled.setDrawColor(1);
    oled.setFont(u8g2_font_6x10_tr);
    char buf[32];
    snprintf(buf, sizeof(buf), "Mic %d / %d", micLevel, settings.micThreshold);
    oled.drawStr(0, 63, buf);
    oled.sendBuffer();
  }

  if (WiFi.status() != WL_CONNECTED && state != State::Error) {
    setState(State::Wifi, "Wi-Fi lost, reconnecting");
  }

  faceLoop();
  drawScreen();
}
