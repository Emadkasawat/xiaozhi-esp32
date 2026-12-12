// Usage meter and personal memory. Included from main.cpp.
//
// Usage meter: Gemini reports token counts (usageMetadata) for every answer.
// We turn them into an estimated cost in US dollars, keep today's, this
// month's and the all-time total in flash, and reset the daily total at
// midnight Egypt time. A daily limit warns the user once when it is passed,
// and an optional "credit left" figure (typed in the setup page) counts down.
//
// Personal memory: short facts about the user (name, preferences...) saved in
// flash and put into Gemini's instructions at the start of every session.

String sanitize(const String &in);
void sendClientText(const String &text);

// ------------------------------------------------------------ prices
// US dollars per 1M tokens, paid tier, Gemini 3.8 Live / Gemini 4 Live
// (aistudio.google.com/docs/pricing, December 2026).
static const double PRICE_IN_TEXT = 0.75;
static const double PRICE_IN_AUDIO = 3.00;
static const double PRICE_OUT_TEXT = 4.50;
static const double PRICE_OUT_AUDIO = 12.00;
static const double PRICE_SEARCH = 0.014;       // per search after the free ones
static const uint32_t FREE_SEARCHES_MONTH = 5000;

struct Usage {
  uint32_t day;        // yyyymmdd of the "today" numbers
  uint32_t month;      // yyyymm of the "month" numbers
  double today;        // dollars
  double monthCost;
  double total;        // since the first boot of this firmware
  uint32_t inTokens;   // today
  uint32_t outTokens;  // today
  uint32_t searches;   // today
  uint32_t monthSearches;
  uint32_t answers;    // today
  uint8_t warned;      // today's limit warning was given
  uint8_t pad[3];
} usage;

float dailyLimit = 0.5f;    // dollars, 0 = no warning
float creditBase = 0.0f;    // credit the user typed in the setup page (0 = not set)
double creditBaseTotal = 0; // usage.total when it was typed
bool limitWarnPending = false;

void loadUsage() {
  prefs.begin("gemini", true);
  memset(&usage, 0, sizeof(usage));
  if (prefs.getBytesLength("usage") == sizeof(usage)) prefs.getBytes("usage", &usage, sizeof(usage));
  dailyLimit = prefs.getFloat("limit", 0.5f);
  creditBase = prefs.getFloat("credit", 0.0f);
  creditBaseTotal = prefs.getDouble("creditat", 0.0);
  prefs.end();
}

void saveUsage() {
  prefs.begin("gemini", false);
  prefs.putBytes("usage", &usage, sizeof(usage));
  prefs.end();
}

void saveUsageSettings() {
  prefs.begin("gemini", false);
  prefs.putFloat("limit", dailyLimit);
  prefs.putFloat("credit", creditBase);
  prefs.putDouble("creditat", creditBaseTotal);
  prefs.end();
}

// The user typed how much credit is left in Google AI Studio.
void setCredit(float dollars) {
  creditBase = dollars;
  creditBaseTotal = usage.total;
  saveUsageSettings();
}

bool haveCredit() { return creditBase > 0; }
double creditLeft() { return creditBase - (usage.total - creditBaseTotal); }

// Starts a new day / month when the date changed (Egypt time).
void rollUsageDay() {
  if (time(nullptr) < 1700000000) return;
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  uint32_t day = (t.tm_year + 1900) * 10000 + (t.tm_mon + 1) * 100 + t.tm_mday;
  uint32_t month = day / 100;
  if (day == usage.day) return;
  if (usage.month != month) {
    usage.month = month;
    usage.monthCost = 0;
    usage.monthSearches = 0;
  }
  usage.day = day;
  usage.today = 0;
  usage.inTokens = usage.outTokens = usage.searches = usage.answers = 0;
  usage.warned = 0;
  saveUsage();
  screenDirty = true;
}

void addCost(double dollars) {
  rollUsageDay();
  usage.today += dollars;
  usage.monthCost += dollars;
  usage.total += dollars;
  if (dailyLimit > 0 && !usage.warned && usage.today >= dailyLimit) {
    usage.warned = 1;
    limitWarnPending = true;
  }
}

// Reads `"key": 123` from a JSON object string.
long jsonNum(const char *obj, const char *key) {
  char k[48];
  snprintf(k, sizeof(k), "\"%s\"", key);
  const char *p = strstr(obj, k);
  if (!p) return 0;
  p += strlen(k);
  while (*p == ' ' || *p == ':' || *p == '\n' || *p == '\r' || *p == '\t' || *p == '"') p++;
  return atol(p);
}

// Tokens of one modality (AUDIO, TEXT...) in a details array such as
// "promptTokensDetails":[{"modality":"AUDIO","tokenCount":120},...].
long modalityTokens(const String &meta, const char *detailsKey, const char *modality) {
  int i = meta.indexOf(String("\"") + detailsKey + "\"");
  if (i < 0) return 0;
  int end = meta.indexOf(']', i);
  if (end < 0) end = meta.length();
  String arr = meta.substring(i, end);
  String m = String("\"") + modality + "\"";
  int j = arr.indexOf(m);
  if (j < 0) return 0;
  int objEnd = arr.indexOf('}', j);
  int objStart = arr.lastIndexOf('{', j);
  if (objEnd < 0 || objStart < 0) return 0;
  return jsonNum(arr.substring(objStart, objEnd + 1).c_str(), "tokenCount");
}

// One billed request (an answer, or the part of an answer before a tool call).
struct PendingUsage {
  bool have = false;
  long prompt = 0, response = 0;
  double cost = 0;
  long in = 0, out = 0;
} pendingUsage;
bool searchedThisTurn = false;

void commitUsage() {
  if (pendingUsage.have) {
    rollUsageDay();
    usage.inTokens += pendingUsage.in;
    usage.outTokens += pendingUsage.out;
    addCost(pendingUsage.cost);
    pendingUsage = PendingUsage();
  }
  if (searchedThisTurn) {
    searchedThisTurn = false;
    rollUsageDay();
    usage.searches++;
    usage.monthSearches++;
    if (usage.monthSearches > FREE_SEARCHES_MONTH) addCost(PRICE_SEARCH);
  }
  saveUsage();
  screenDirty = true;
}

// Called for every message from Gemini.
void noteUsage(const char *msg, bool turnComplete) {
  if (strstr(msg, "\"webSearchQueries\"") || strstr(msg, "\"groundingMetadata\"")) searchedThisTurn = true;
  const char *u = strstr(msg, "\"usageMetadata\"");
  if (u) {
    // Cut out the usageMetadata object.
    const char *s = strchr(u, '{');
    int depth = 0;
    const char *e = s;
    for (; e && *e; e++) {
      if (*e == '{') depth++;
      else if (*e == '}' && --depth == 0) break;
    }
    if (s && e && *e) {
      String meta(s);
      meta = meta.substring(0, e - s + 1);
      long prompt = jsonNum(meta.c_str(), "promptTokenCount");
      long response = jsonNum(meta.c_str(), "responseTokenCount");
      long thoughts = jsonNum(meta.c_str(), "thoughtsTokenCount");
      long toolUse = jsonNum(meta.c_str(), "toolUsePromptTokenCount");
      long inText = modalityTokens(meta, "promptTokensDetails", "TEXT");
      long inAudio = max(0L, prompt - inText);  // audio, plus any tokens Gemini left unclassified
      long outAudio = modalityTokens(meta, "responseTokensDetails", "AUDIO");
      if (outAudio == 0 && modalityTokens(meta, "responseTokensDetails", "TEXT") == 0) outAudio = response;
      long outText = max(0L, response - outAudio) + thoughts;
      double cost = (inText + toolUse) * PRICE_IN_TEXT / 1e6 + inAudio * PRICE_IN_AUDIO / 1e6 +
                    outText * PRICE_OUT_TEXT / 1e6 + outAudio * PRICE_OUT_AUDIO / 1e6;
      // The same request may be reported more than once while it grows; a new
      // prompt size means a new billed request.
      if (pendingUsage.have && (prompt != pendingUsage.prompt || response < pendingUsage.response)) commitUsage();
      pendingUsage.have = true;
      pendingUsage.prompt = prompt;
      pendingUsage.response = response;
      pendingUsage.cost = cost;
      pendingUsage.in = prompt + toolUse;
      pendingUsage.out = response + thoughts;
      Serial.printf("[usage] in %ld (audio %ld) out %ld (audio %ld) = $%.5f\n", prompt + toolUse, inAudio,
                    response + thoughts, outAudio, cost);
    }
  }
  if (turnComplete) {
    if (pendingUsage.have) usage.answers++;
    commitUsage();
  }
}

String money(double d) {
  char buf[16];
  snprintf(buf, sizeof(buf), d < 10 ? "$%.3f" : "$%.2f", d);
  return buf;
}

// Short text for the screen, e.g. "$0.123".
String usageShort() {
  rollUsageDay();
  return money(usage.today);
}

String usageReport() {
  rollUsageDay();
  String r = "today (since midnight Egypt time): " + money(usage.today) + " in " + String(usage.answers) +
             " answers, " + String(usage.inTokens) + " input tokens, " + String(usage.outTokens) +
             " output tokens, " + String(usage.searches) + " Google searches. This month: " + money(usage.monthCost) +
             " (" + String(usage.monthSearches) + " searches, first " + String(FREE_SEARCHES_MONTH) +
             " a month are free). ";
  if (dailyLimit > 0) r += "Daily warning limit: " + money(dailyLimit) + ". ";
  if (haveCredit()) r += "Estimated credit left: " + money(max(0.0, creditLeft())) + ". ";
  else r += "Credit left is unknown (the user can type it in the setup page). ";
  r += "These are estimates from Gemini's token counts; the exact bill is in Google AI Studio. "
       "Say amounts in dollars and also roughly in Egyptian pounds if helpful.";
  return r;
}

// Tells the user once when today's cost passes the limit.
void checkUsageWarning(bool canSpeak) {
  if (!limitWarnPending || !canSpeak) return;
  limitWarnPending = false;
  vibrate(VIB_DOUBLE);
  String text = "[device] Today's Gemini cost is now about " + money(usage.today) + ", above the daily limit of " +
                money(dailyLimit) + ". Tell the user briefly in Egyptian Arabic, so they can slow down.";
  if (haveCredit()) text += " Estimated credit left: " + money(max(0.0, creditLeft())) + ".";
  turnDone = false;
  sendClientText(text);
}

// ------------------------------------------------------------ memory
static const int MAX_FACTS = 20;
static const int MAX_FACT_LEN = 150;
static const int MAX_MEMORY_BYTES = 1500;  // keeps every session cheap
String memory;  // one fact per line

void loadMemory() {
  prefs.begin("gemini", true);
  memory = prefs.getString("memory", "");
  prefs.end();
}

void saveMemory() {
  prefs.begin("gemini", false);
  prefs.putString("memory", memory);
  prefs.end();
}

std::vector<String> memoryFacts() {
  std::vector<String> out;
  int start = 0;
  while (start < (int)memory.length()) {
    int nl = memory.indexOf('\n', start);
    if (nl < 0) nl = memory.length();
    String f = memory.substring(start, nl);
    f.trim();
    if (f.length()) out.push_back(f);
    start = nl + 1;
  }
  return out;
}

void setMemoryFacts(const std::vector<String> &facts) {
  memory = "";
  for (auto &f : facts) {
    if (memory.length()) memory += "\n";
    memory += f;
  }
  saveMemory();
}

// Text the setup page saved (one fact per line).
void setMemoryText(String text) {
  text.replace("\r", "");
  memory = text;
  std::vector<String> facts = memoryFacts();
  while ((int)facts.size() > MAX_FACTS) facts.erase(facts.begin());
  setMemoryFacts(facts);
}

String cleanFact(String f) {
  f.replace("\n", " ");
  f.replace("\r", " ");
  f = sanitize(f);
  f.trim();
  if ((int)f.length() > MAX_FACT_LEN) f = f.substring(0, MAX_FACT_LEN);
  return f;
}

String listMemory() {
  std::vector<String> facts = memoryFacts();
  if (facts.empty()) return "memory is empty";
  String r;
  for (size_t i = 0; i < facts.size(); i++) r += String(i + 1) + ". " + facts[i] + "\n";
  return r;
}

// replaces: number of an old fact this one updates (0 = add a new one).
String rememberFact(const String &fact, int replaces) {
  String f = cleanFact(fact);
  if (f.isEmpty()) return "need the fact";
  std::vector<String> facts = memoryFacts();
  if (replaces >= 1 && replaces <= (int)facts.size()) {
    facts[replaces - 1] = f;
  } else {
    for (auto &old : facts)
      if (old == f) return "already remembered";
    facts.push_back(f);
  }
  String note;
  while ((int)facts.size() > MAX_FACTS) {
    facts.erase(facts.begin());
    note = " (memory full: the oldest fact was dropped)";
  }
  size_t bytes = 0;
  for (auto &x : facts) bytes += x.length() + 1;
  while (bytes > MAX_MEMORY_BYTES && facts.size() > 1) {
    bytes -= facts.front().length() + 1;
    facts.erase(facts.begin());
    note = " (memory full: the oldest fact was dropped)";
  }
  setMemoryFacts(facts);
  return "saved" + note;
}

String forgetFact(int number) {
  std::vector<String> facts = memoryFacts();
  if (number == 0) {
    setMemoryFacts({});
    return "memory cleared";
  }
  if (number < 1 || number > (int)facts.size()) return "no fact with that number";
  facts.erase(facts.begin() + number - 1);
  setMemoryFacts(facts);
  return "forgotten";
}

// Appended to the system instruction (already JSON-safe: sanitize drops quotes).
String memoryPrompt() {
  std::vector<String> facts = memoryFacts();
  String p = " حاجات المستخدم طلب منك تفتكرها أو قالها عن نفسه قبل كده (ذاكرتك الدايمة): ";
  if (facts.empty()) {
    p += "لسه مفيش. ";
  } else {
    for (size_t i = 0; i < facts.size(); i++) p += String(i + 1) + ") " + sanitize(facts[i]) + ". ";
    p += "استخدمها بشكل طبيعي، ونادي المستخدم باسمه لو تعرفه، من غير ما تقراله القايمة. ";
  }
  return p;
}

bool usageOverLimit() { return dailyLimit > 0 && usage.today >= dailyLimit; }
