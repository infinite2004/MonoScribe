// src/main.cpp — Step 6 (Pi BLE keyboard -> UART -> ESP32)
// Adds:
//  - Serial2 UART input (GPIO16 RX, GPIO17 TX) for Raspberry Pi /dev/serial0 bridge
//  - Unified input processing for Serial (USB) + Serial2 (Pi)
//  - TAB made safe (converted to spaces) to avoid OLED weirdness
//
// Wiring (IMPORTANT):
//   Pi TXD0 (GPIO14, pin 8)  -> ESP32 GPIO16 (RX2)
//   Pi RXD0 (GPIO15, pin 10) <- ESP32 GPIO17 (TX2)
//   Pi GND (pin 6) <-> ESP32 GND
//
// Commands:
//   :help :ip :s :l :c :time :sync :end :ics :dumpics :dumpsess :resetday

#include <Arduino.h>
#include <U8g2lib.h>
#include <SPI.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <time.h>
// #include <WebServer.h>
#include "eink_ui.h"

// ===== OLED / EPD SPI pins =====
static const uint8_t OLED_CS  = 5;
static const uint8_t OLED_DC  = 4;
static const uint8_t OLED_RST = 19;
static const uint8_t EPD_CS   = 15;

// ===== UI Modes =====
enum UiMode { MODE_EDIT, MODE_FM_LIST, MODE_FM_VIEW, MODE_NOTE_PREVIEW, MODE_HELP };
UiMode uiMode = MODE_EDIT; // Start in normal writing mode

// FM State
const String NOTES_DIR = "/notes"; 
std::vector<String> fmFiles;
int fmSelected = 0;
int fmScroll = 0;
String fmOpenPath = "";
String fmOpenContent = "";
int fmViewScrollLine = 0;
int notePreviewScrollLine = 0;

// ===== Note buffer =====
String noteText = "";

// Files / active note
String currentNotePath = "/notes/current.txt";

// Command buffer (shared across Serial + Serial2)
String cmdLine = "";
bool inCommandMode = false;

// Helper to refresh
void fmRefresh() {
  fsListTxtFiles(NOTES_DIR, fmFiles);
  if (fmSelected >= (int)fmFiles.size()) fmSelected = 0;
  fmScroll = 0;
}

void fmEnsureDir() {
  if (!LittleFS.exists(NOTES_DIR)) {
    LittleFS.mkdir(NOTES_DIR);
  }
}

// --- E-ink redraw throttle ---
static bool einkDirty = false;
static unsigned long lastEinkMs = 0;
static unsigned long lastInputMs = 0;

// e-ink should NOT refresh faster than this (reduce flicker + power issues)
static const unsigned long EINK_MIN_INTERVAL_MS = 1200;
// Defer e-ink refresh until user is idle (keeps OLED typing responsive)
static const unsigned long EINK_IDLE_BEFORE_REFRESH_MS = 300;

static void requestEinkRedraw() { einkDirty = true; }
static void requestEinkRedrawImmediate() {
  einkDirty = true;
  lastEinkMs = 0;
}

static void flushEinkIfNeeded() {
  if (!einkDirty) return;
  if (millis() - lastEinkMs < EINK_MIN_INTERVAL_MS) return;
  if (millis() - lastInputMs < EINK_IDLE_BEFORE_REFRESH_MS) return;
  if (inCommandMode || cmdLine.length() > 0) return;

  lastEinkMs = millis();
  einkDirty = false;

  // Ensure OLED is deselected before E-Ink draws
  digitalWrite(OLED_CS, HIGH);

  if (uiMode == MODE_HELP) {
    einkRenderHelp();
  } else if (uiMode == MODE_FM_LIST) {
    einkRenderFileList(NOTES_DIR, fmFiles, fmSelected, fmScroll);
  } else if (uiMode == MODE_FM_VIEW) {
    einkRenderFileView(fmOpenPath, fmOpenContent, fmViewScrollLine);
  } else if (uiMode == MODE_NOTE_PREVIEW) {
    String title = currentNotePath;
    int slash = title.lastIndexOf('/');
    if (slash >= 0) title = title.substring(slash + 1);
    einkRenderNotePreview(title, noteText, notePreviewScrollLine);
  }
}

// Shared SPI bus pins (also used by e-paper board)
// NOTE: Do NOT leave MISO as -1 on ESP32 when you use GPIO19 for OLED_RST,
// because SPI will default MISO to GPIO19 (VSPI) and that can break OLED reset.
static const int SPI_SCK  = 13;
static const int SPI_MISO = 12;   // not wired is OK; keeps SPI from grabbing GPIO19
static const int SPI_MOSI = 14;

U8G2_SH1122_256X64_F_4W_HW_SPI u8g2(U8G2_R0, OLED_CS, OLED_DC, OLED_RST);

// ===== Pi UART -> ESP32 Serial2 pins =====
static const int PI_UART_RX = 16; // ESP32 RX2 (connect to Pi TXD0)
static const int PI_UART_TX = 17; // ESP32 TX2 (connect to Pi RXD0)
HardwareSerial &PI_UART = Serial2;     // dedicated UART for Pi

// OLED view state
bool cursorOn = true;
unsigned long lastCursorToggle = 0;

// Display tuning
static const int MAX_CHARS_PER_LINE = 28;

// Toast
String toastMsg = "";
unsigned long toastUntil = 0;

// Files
bool fsOK = false;

// ===== WiFi + Time (NTP) =====
const bool USE_WIFI_TIME = true;           // set false for fully offline
const char* WIFI_SSID = "Abdulq";
const char* WIFI_PASS = "osmk37xxaagqk";

// America/New_York timezone (EST/EDT with DST rules)
const char* TZ_NY = "EST5EDT,M3.2.0/2,M11.1.0/2";
bool timeOK = false;

// ===== Session tracking =====
static const unsigned long IDLE_THRESHOLD_MS = 90UL * 1000UL;

bool sessionActive = false;
unsigned long lastActivityMs = 0;
unsigned long sessionActiveMs = 0;
unsigned long todayActiveMs = 0;
unsigned long lastSessionTickMs = 0;
uint32_t sessionCharsAdded = 0;

time_t sessionStartEpoch = 0;
time_t sessionEndEpoch   = 0;

// ===== Web server =====
// WebServer server(80);
bool webStarted = false;

// ===== Command UX improvements =====
unsigned long noAutoSessionUntilMs = 0;
static const unsigned long POST_END_GRACE_MS = 2000; // 2 seconds

// ===== TAB safety =====
static const int TAB_SPACES = 2;

// ---------- Toast ----------
static void showToast(const String &msg, unsigned long ms = 900) {
  toastMsg = msg;
  toastUntil = millis() + ms;
}

// ---------- Status helpers ----------
static void printStatusLine() {
  Serial.print("Status: FS=");
  Serial.print(fsOK ? "OK" : "FAIL");
  Serial.print("  WIFI=");
  Serial.print(WiFi.status() == WL_CONNECTED ? "OK" : "NO");
  Serial.print("  TIME=");
  Serial.print(timeOK ? "OK" : "NO");
  Serial.print("  SESSION=");
  Serial.println(sessionActive ? "ON" : "OFF");
}

static void printQuickHelp() {
  Serial.println("Commands: :help :files/:fm :open <name> :use <name> :new <name> :view :edit");
  Serial.println("          :page :rename <name> :del :ip :s :l :c :time :sync :end :ics :dumpics :dumpsess :resetday");
  Serial.println("Quick flow:");
  Serial.println("  1) :sync   (get time)");
  Serial.println("  2) type notes (from BLE keyboard via Pi -> UART)");
  Serial.println("  3) :end    (log session now)");
  Serial.println("  4) :ics    (export calendar)");
  Serial.println("Tip: commands can be uppercase/lowercase. Must be exact like ':time' (no extra words).");
  Serial.println("Web:");
  Serial.println("  Use :ip then open http://<ip>/ping from a device on the SAME hotspot/WiFi.");
}

static void printIPAndURLs() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi not connected. Use :sync (hotspot ON).");
    return;
  }
  IPAddress ip = WiFi.localIP();
  Serial.print("IP: ");
  Serial.println(ip);

  Serial.println("Download URLs:");
  Serial.println("  /            (status page)");
  Serial.println("  /ping        (health check)");
  Serial.println("  /worklog/today.ics");
  Serial.println("  /sessions/today.jsonl");
  Serial.println("  /note/current.txt");
}

static String normalizeNoteName(String name) {
  name.trim();
  if (name.length() == 0) return "";
  if (!name.endsWith(".txt")) name += ".txt";
  if (!name.startsWith("/")) name = "/" + name;
  if (!name.startsWith(NOTES_DIR + "/")) name = NOTES_DIR + name;
  return name;
}

static String cmdArg(const String& cmd, const String& prefix) {
  if (!cmd.startsWith(prefix)) return "";
  String a = cmd.substring(prefix.length());
  a.trim();
  return a;
}

static bool ensureNoteDir() {
  if (LittleFS.exists(NOTES_DIR)) return true;
  return LittleFS.mkdir(NOTES_DIR);
}

static bool writeEmptyFile(const String& path) {
  File f = LittleFS.open(path, "w");
  if (!f) return false;
  f.print("");
  f.close();
  return true;
}

static String filenameOnly(String path) {
  int slash = path.lastIndexOf('/');
  if (slash >= 0) return path.substring(slash + 1);
  return path;
}

// ---------- Time helpers ----------
static bool isEpochValid(time_t t) { return (t > 1700000000); } // ~2023+

static String todayYYYYMMDD() {
  if (!timeOK) return "1970-01-01";
  time_t now = time(nullptr);
  struct tm lt;
  localtime_r(&now, &lt);
  char buf[16];
  strftime(buf, sizeof(buf), "%Y-%m-%d", &lt);
  return String(buf);
}

static String sessionsPathForToday() { return "/sessions-" + todayYYYYMMDD() + ".jsonl"; }
static String icsPathForToday()      { return "/worklog-" + todayYYYYMMDD() + ".ics"; }

static String epochToICS(time_t t) {
  struct tm g;
  gmtime_r(&t, &g);
  char buf[32];
  strftime(buf, sizeof(buf), "%Y%m%dT%H%M%SZ", &g);
  return String(buf);
}

static String epochToLocalShort(time_t t) {
  struct tm lt;
  localtime_r(&t, &lt);
  char buf[16];
  strftime(buf, sizeof(buf), "%H:%M", &lt);
  return String(buf);
}

// ---------- Word wrap helpers ----------
static void pushWrappedLine(String &prev, String &cur, const String &newLine) { prev = cur; cur = newLine; }

static void addWordToWrappedLines(String &prev, String &cur, const String &word) {
  const int MAX = MAX_CHARS_PER_LINE;
  if (word.length() == 0) return;

  if ((int)word.length() > MAX) {
    int i = 0;
    while (i < (int)word.length()) {
      int take = min(MAX, (int)word.length() - i);
      String part = word.substring(i, i + take);

      if (cur.length() > 0) {
        pushWrappedLine(prev, cur, cur);
        cur = "";
      }
      pushWrappedLine(prev, cur, part);
      i += take;
    }
    return;
  }

  if (cur.length() == 0) { cur = word; return; }

  if ((int)(cur.length() + 1 + word.length()) <= MAX) {
    cur += " ";
    cur += word;
  } else {
    pushWrappedLine(prev, cur, cur);
    cur = word;
  }
}

static void getLastTwoLines(const String &text, String &out1, String &out2) {
  String prev = "", cur = "", word = "";

  auto flushWord = [&]() {
    addWordToWrappedLines(prev, cur, word);
    word = "";
  };

  for (size_t i = 0; i < text.length(); i++) {
    char c = text[i];
    if (c == '\r') continue;

    if (c == '\n') {
      flushWord();
      pushWrappedLine(prev, cur, cur);
      cur = "";
      continue;
    }
    if (c == ' ' || c == '\t') {
      flushWord();
      continue;
    }
    if (c >= 32 && c <= 126) word += c;
  }
  flushWord();

  out1 = prev;
  out2 = cur;
}

// ---------- Note editing ----------
static void noteAppendChar(char c) {
  if (c == '\n') { noteText += '\n'; return; }

  // TAB safety: convert to spaces so OLED never freaks out
  if (c == '\t') {
    for (int i = 0; i < TAB_SPACES; i++) noteText += ' ';
    return;
  }

  if (c == '\b' || (uint8_t)c == 127) {
    if (noteText.length() > 0) noteText.remove(noteText.length() - 1);
    return;
  }
  if (c >= 32 && c <= 126) noteText += c;
}

// ---------- LittleFS ----------
static bool saveNote() {
  if (!fsOK) return false;
  File f = LittleFS.open(currentNotePath, "w");
  if (!f) return false;
  f.print(noteText);
  f.close();
  return true;
}

static bool loadNote() {
  if (!fsOK) return false;
  if (!LittleFS.exists(currentNotePath)) { noteText = ""; return false; }
  File f = LittleFS.open(currentNotePath, "r");
  if (!f) return false;
  noteText = "";
  while (f.available()) noteText += (char)f.read();
  f.close();
  return true;
}

// ---------- WiFi + NTP time sync ----------
static bool syncTimeNTP(unsigned long timeoutMs = 20000) {
  if (!USE_WIFI_TIME) return false;

  Serial.println("NTP: starting WiFi...");
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);

  if (WiFi.status() != WL_CONNECTED) WiFi.begin(WIFI_SSID, WIFI_PASS);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    Serial.print(".");
    delay(300);
  }
  Serial.println();

  if (WiFi.status() != WL_CONNECTED) {
    Serial.print("WiFi connect failed. Status=");
    Serial.println((int)WiFi.status());
    return false;
  }

  Serial.print("WiFi connected. IP: ");
  Serial.print(WiFi.localIP());
  Serial.print(" RSSI=");
  Serial.println(WiFi.RSSI());

  setenv("TZ", TZ_NY, 1);
  tzset();

  Serial.println("NTP: requesting time...");
  configTime(0, 0, "pool.ntp.org", "time.nist.gov", "time.google.com");

  start = millis();
  while (millis() - start < timeoutMs) {
    time_t now = time(nullptr);
    if (isEpochValid(now)) {
      Serial.println("Time synced.");
      return true;
    }
    delay(250);
  }

  Serial.println("NTP sync timed out.");
  return false;
}

static void trySyncTimeNow() {
  showToast("WiFi", 800);
  bool ok = syncTimeNTP();
  timeOK = ok;
  showToast(ok ? "Time" : "NoT", 1200);
  Serial.println(ok ? "Time synced now." : "Time sync failed.");
}

// ---------- Session logging ----------
static void sessionStart() {
  sessionActive = true;
  sessionActiveMs = 0;
  sessionCharsAdded = 0;
  lastActivityMs = millis();
  lastSessionTickMs = millis();
  sessionStartEpoch = (timeOK ? time(nullptr) : 0);

  showToast("Sess+");
  Serial.println("Session started.");
}

static void sessionTick() {
  unsigned long now = millis();
  unsigned long dt = now - lastSessionTickMs;
  lastSessionTickMs = now;
  sessionActiveMs += dt;
  todayActiveMs += dt;
}

static void appendSessionJSONL(time_t startE, time_t endE, unsigned long activeSec, uint32_t chars) {
  if (!fsOK || !timeOK) return;
  if (!isEpochValid(startE) || !isEpochValid(endE)) return;

  String path = sessionsPathForToday();
  File f = LittleFS.open(path.c_str(), "a");
  if (!f) {
    Serial.print("LOG open failed: ");
    Serial.println(path);
    return;
  }

  f.printf("{\"start\":%ld,\"end\":%ld,\"active_sec\":%lu,\"chars\":%lu}\n",
           (long)startE, (long)endE, (unsigned long)activeSec, (unsigned long)chars);
  f.close();
}

static void sessionEnd(const char* reason) {
  if (!sessionActive) return;

  sessionTick();
  unsigned long activeSec = sessionActiveMs / 1000UL;

  if (timeOK) {
    sessionEndEpoch = time(nullptr);

    if (isEpochValid(sessionStartEpoch) && isEpochValid(sessionEndEpoch)) {
      appendSessionJSONL(sessionStartEpoch, sessionEndEpoch, activeSec, sessionCharsAdded);

      Serial.printf("Session ended (%s). %lus  %s-%s\n",
                    reason, activeSec,
                    epochToLocalShort(sessionStartEpoch).c_str(),
                    epochToLocalShort(sessionEndEpoch).c_str());
      Serial.println("Session logged.");
    } else {
      Serial.printf("Session ended (%s). %lus (not logged: invalid time)\n", reason, activeSec);
    }
  } else {
    Serial.printf("Session ended (%s). %lus (no time; not logged)\n", reason, activeSec);
  }

  sessionActive = false;
  showToast("Sess-");
}

// ---------- ICS export ----------
static void writeICSHeader(File &ics) {
  ics.println("BEGIN:VCALENDAR");
  ics.println("VERSION:2.0");
  ics.println("PRODID:-//EInkNotes//Worklog//EN");
  ics.println("CALSCALE:GREGORIAN");
}

static void writeICSFooter(File &ics) { ics.println("END:VCALENDAR"); }

static void writeVEVENT(File &ics, time_t startE, time_t endE, unsigned long activeSec, unsigned long chars, int idx) {
  String uid = String((long)startE) + "-" + String(idx) + "@eink-notes";

  ics.println("BEGIN:VEVENT");
  ics.print("UID:"); ics.println(uid);
  ics.print("DTSTAMP:"); ics.println(epochToICS(time(nullptr)));
  ics.print("DTSTART:"); ics.println(epochToICS(startE));
  ics.print("DTEND:");   ics.println(epochToICS(endE));

  unsigned long mins = activeSec / 60UL;
  String summary = "Writing Session (" + String(mins) + "m)";
  ics.print("SUMMARY:"); ics.println(summary);

  String desc = "Active seconds: " + String(activeSec) + "\\nChars: " + String(chars);
  ics.print("DESCRIPTION:"); ics.println(desc);

  ics.println("END:VEVENT");
}

static bool parseJSONLLine(const String &line, long &startE, long &endE, unsigned long &activeSec, unsigned long &chars) {
  long s=0,e=0; unsigned long a=0,c=0;
  int n = sscanf(line.c_str(),
                 "{\"start\":%ld,\"end\":%ld,\"active_sec\":%lu,\"chars\":%lu}",
                 &s, &e, &a, &c);
  if (n == 4) { startE=s; endE=e; activeSec=a; chars=c; return true; }
  return false;
}

static bool generateICSForToday() {
  if (!fsOK || !timeOK) return false;

  String sessionsPath = sessionsPathForToday();
  if (!LittleFS.exists(sessionsPath.c_str())) return false;

  File in = LittleFS.open(sessionsPath.c_str(), "r");
  if (!in) return false;

  String outPath = icsPathForToday();
  File out = LittleFS.open(outPath.c_str(), "w");
  if (!out) { in.close(); return false; }

  writeICSHeader(out);

  int idx = 0;
  while (in.available()) {
    String line = in.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;

    long sE, eE; unsigned long aSec, ch;
    if (parseJSONLLine(line, sE, eE, aSec, ch)) {
      if (!isEpochValid((time_t)sE) || !isEpochValid((time_t)eE)) continue;
      writeVEVENT(out, (time_t)sE, (time_t)eE, aSec, ch, idx++);
    }
  }

  writeICSFooter(out);

  in.close();
  out.close();
  return true;
}

// ---------- Reset day logs ----------
static void resetTodayLogs() {
  if (!fsOK) { Serial.println("reset: FS not OK"); return; }
  if (!timeOK) { Serial.println("reset: time not OK (run :sync first)"); return; }

  String sp = sessionsPathForToday();
  String ip = icsPathForToday();

  bool a = LittleFS.exists(sp.c_str()) ? LittleFS.remove(sp.c_str()) : true;
  bool b = LittleFS.exists(ip.c_str()) ? LittleFS.remove(ip.c_str()) : true;

  Serial.print("reset sessions: "); Serial.println(a ? "ok" : "fail");
  Serial.print("reset ics: ");      Serial.println(b ? "ok" : "fail");

  showToast("Reset");
}

// ---------- Dump file to Serial ----------
static bool dumpFileToSerial(const String &path, const char* label) {
  if (!fsOK) { Serial.println("Dump: FS not OK"); return false; }
  if (!LittleFS.exists(path.c_str())) {
    Serial.print("Dump missing: "); Serial.println(path);
    return false;
  }
  File f = LittleFS.open(path.c_str(), "r");
  if (!f) {
    Serial.print("Dump open failed: "); Serial.println(path);
    return false;
  }

  Serial.println();
  Serial.print("----- BEGIN "); Serial.print(label); Serial.print(" "); Serial.print(path); Serial.println(" -----");
  while (f.available()) Serial.write((uint8_t)f.read());
  f.close();
  Serial.println();
  Serial.print("----- END "); Serial.print(label); Serial.println(" -----");
  Serial.println();
  return true;
}


// ---------- OLED render ----------
static void redrawOLED() {
  String l1, l2;
  getLastTwoLines(noteText, l1, l2);

  // Ensure E-Ink is deselected before OLED draws
  digitalWrite(EPD_CS, HIGH);

  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x10_tf);

  unsigned long sessMin  = sessionActive ? (sessionActiveMs / 60000UL) : 0;
  unsigned long todayMin = todayActiveMs / 60000UL;

  String fname = currentNotePath;
  int slash = fname.lastIndexOf('/');
  if (slash >= 0) fname = fname.substring(slash + 1);

  char header[96];
  if (inCommandMode || cmdLine.length() > 0) {
    snprintf(header, sizeof(header), "CMD: :help :files :open :use :new :del :rename :view :edit");
  } else if (!fsOK) {
    snprintf(header, sizeof(header), "FS FAIL");
  } else if (!timeOK) {
    snprintf(header, sizeof(header), "No Time → :sync   [%s]  %lum", fname.c_str(), todayMin);
  } else if (sessionActive) {
    snprintf(header, sizeof(header), "Writing… [%s]  Sess %lum  Today %lum", fname.c_str(), sessMin, todayMin);
  } else {
    snprintf(header, sizeof(header), "Ready [%s]  Today %lum", fname.c_str(), todayMin);
  }

  u8g2.drawStr(0, 12, header);

  if (inCommandMode || cmdLine.length() > 0) {
    u8g2.drawStr(0, 32, l1.c_str());
    String cmd = cmdLine;
    if (cursorOn) cmd += "_";
    u8g2.drawStr(0, 52, cmd.c_str());
  } else {
    u8g2.drawStr(0, 32, l1.c_str());

    String l2c = l2;
    if (cursorOn) l2c += "_";
    u8g2.drawStr(0, 52, l2c.c_str());
  }

  if (toastUntil > millis()) {
    u8g2.drawBox(206, 0, 50, 14);
    u8g2.setDrawColor(0);
    u8g2.drawStr(210, 12, toastMsg.c_str());
    u8g2.setDrawColor(1);
  }

  u8g2.sendBuffer();
}

// ---------- Commands ----------

static bool isPiAICommand(const String& cmd) {
  String c = cmd;
  c.trim();
  c.toLowerCase();
  return c.startsWith(":ai");
}

static void handleCommand(String cmd) {
  cmd.trim();
  cmd.replace("\r","");
  cmd.toLowerCase();

  printStatusLine();

  if (cmd == ":help" || cmd == ":h") {
    printQuickHelp();
    uiMode = MODE_HELP;
    requestEinkRedrawImmediate();
    showToast("Help");

  } else if (cmd == ":ip") {
    printIPAndURLs();
    showToast("IP");

  } else if (cmd == ":s") {
    bool ok = saveNote();
    showToast(ok ? "Saved" : "SErr");
    Serial.println(ok ? "Saved note." : "Save failed.");
    if (ok) {
      uiMode = MODE_NOTE_PREVIEW;
      notePreviewScrollLine = 0;
      lastInputMs = millis() - EINK_IDLE_BEFORE_REFRESH_MS; // bypass idle check
      requestEinkRedrawImmediate();
      redrawOLED();
    }

  } else if (cmd == ":l") {
    bool ok = loadNote();
    showToast(ok ? "Loaded" : "NFile");
    Serial.println(ok ? "Loaded note." : "No saved note found.");

  } else if (cmd == ":c") {
    noteText = "";
    showToast("Clr");
    Serial.println("Cleared note.");

  } else if (cmd == ":time") {
    if (!timeOK) {
      Serial.println("Time not synced yet. Do :sync (hotspot ON).");
      showToast("NoT");
    } else {
      time_t now = time(nullptr);
      Serial.print("Local time: ");
      Serial.println(epochToLocalShort(now));
      Serial.print("Date: ");
      Serial.println(todayYYYYMMDD());
      showToast("Time");
    }

  } else if (cmd == ":sync") {
    Serial.println("Syncing time… (open links from device on same hotspot/WiFi)");
    trySyncTimeNow();
    // if (timeOK) startWebServerIfNeeded();

  } else if (cmd == ":end") {
    if (!sessionActive) {
      Serial.println("No active session. Start typing to begin one.");
      showToast("NoSess");
    } else {
      sessionEnd("manual");
      noAutoSessionUntilMs = millis() + POST_END_GRACE_MS;
      Serial.println("Session ended (manual). If time was OK it was logged.");
      showToast("Ended");
    }

  } else if (cmd == ":ics") {
    if (!timeOK) {
      Serial.println("Can't export ICS without time. Do :sync first.");
      showToast("NoT");
      redrawOLED();
      return;
    }
    if (sessionActive) {
      Serial.println("Active session ON. Do :end first, then :ics.");
      showToast("End1");
      redrawOLED();
      return;
    }

    String sp = sessionsPathForToday();
    Serial.print("ICS: sessions file: "); Serial.println(sp);
    Serial.print("ICS: exists? "); Serial.println(LittleFS.exists(sp.c_str()) ? "yes" : "no");

    if (!LittleFS.exists(sp.c_str())) {
      Serial.println("No sessions logged yet. Type → :end → :ics");
      showToast("NoLog");
      redrawOLED();
      return;
    }

    bool ok = generateICSForToday();
    showToast(ok ? "ICS" : "ICSE");
    Serial.println(ok ? "Generated ICS for today." : "ICS failed (read/write error).");
    if (ok) {
      Serial.print("ICS path: ");
      Serial.println(icsPathForToday());
      Serial.println("Open /worklog/today.ics or use :dumpics");
    }

  } else if (cmd == ":dumpics") {
    if (!timeOK) {
      Serial.println("dumpics needs time. Run :sync first.");
      showToast("NoT");
    } else {
      String icsP = icsPathForToday();
      if (!LittleFS.exists(icsP.c_str())) (void)generateICSForToday();
      bool ok = dumpFileToSerial(icsP, "ICS");
      showToast(ok ? "Dump" : "NoF");
    }

  } else if (cmd == ":dumpsess") {
    if (!timeOK) {
      Serial.println("dumpsess needs time. Run :sync first.");
      showToast("NoT");
    } else {
      bool ok = dumpFileToSerial(sessionsPathForToday(), "SESSIONS");
      showToast(ok ? "Dump" : "NoF");
    }

  } else if (cmd == ":files" || cmd == ":notes" || cmd == ":fm") {
    (void)ensureNoteDir();
    uiMode = MODE_FM_LIST;
    fmRefresh();
    requestEinkRedrawImmediate();
    showToast("FILES");

  } else if (cmd == ":page") {
    Serial.print("Current note: ");
    Serial.println(currentNotePath);
    showToast("PAGE");

  } else if (cmd.startsWith(":open ")) {
    String name = cmdArg(cmd, ":open ");
    String path = normalizeNoteName(name);
    if (path.length() == 0) { showToast("Bad"); redrawOLED(); return; }

    if (!LittleFS.exists(path)) {
      Serial.println("open: file not found");
      showToast("NoF");
    } else {
      fmOpenPath = path;
      fmOpenContent = "";
      (void)fsReadTextFile(fmOpenPath, fmOpenContent);
      fmViewScrollLine = 0;
      uiMode = MODE_FM_VIEW;
      requestEinkRedrawImmediate();
      showToast("OPEN");
    }

  } else if (cmd.startsWith(":use ")) {
    String name = cmdArg(cmd, ":use ");
    String path = normalizeNoteName(name);
    if (path.length() == 0) { showToast("Bad"); redrawOLED(); return; }

    saveNote();
    if (!LittleFS.exists(path)) (void)writeEmptyFile(path);
    currentNotePath = path;
    (void)loadNote();
    uiMode = MODE_EDIT;
    showToast("USE");
    redrawOLED();

  } else if (cmd.startsWith(":new ")) {
    String name = cmdArg(cmd, ":new ");
    String path = normalizeNoteName(name);
    if (path.length() == 0) { showToast("Bad"); redrawOLED(); return; }

    if (LittleFS.exists(path)) {
      Serial.println("new: already exists");
      showToast("EXST");
    } else {
      (void)writeEmptyFile(path);
      currentNotePath = path;
      noteText = "";
      (void)saveNote();
      uiMode = MODE_EDIT;
      showToast("NEW");
    }
    redrawOLED();

  } else if (cmd == ":view") {
    uiMode = MODE_NOTE_PREVIEW;
    notePreviewScrollLine = 0;
    requestEinkRedrawImmediate();
    showToast("VIEW");

  } else if (cmd.startsWith(":rename ")) {
    String name = cmdArg(cmd, ":rename ");
    String path = normalizeNoteName(name);
    if (path.length() == 0) { showToast("NoNm"); return; }

    if (!LittleFS.exists(currentNotePath)) {
      showToast("NoF");
    } else if (LittleFS.rename(currentNotePath, path)) {
      currentNotePath = path;
      showToast("Ren");
    } else {
      showToast("RenE");
    }

  } else if (cmd == ":del") {
    if (LittleFS.exists(currentNotePath) && LittleFS.remove(currentNotePath)) {
      noteText = "";
      showToast("Del");
    } else {
      showToast("NoF");
    }

  } else if (cmd == ":resetday") {
    resetTodayLogs();
    Serial.println("Day reset. Now: type → :end → :ics");
    showToast("Reset");

  } else if (cmd == ":edit") {
    uiMode = MODE_EDIT;
    showToast("Editor");
    redrawOLED();

  } else {
    Serial.print("Unknown cmd: ");
    Serial.println(cmd);
    Serial.println("Type :help for commands.");
    showToast("Bad");
  }

  redrawOLED();
}

// ---------- Unified input processing (Serial + Pi UART) ----------
static void processIncomingChar(char c) {
  if (c == '\r') return;
  lastInputMs = millis();

  // Enter command mode ':' (does NOT start session)
  if (!inCommandMode && cmdLine.length() == 0 && c == ':') {
    inCommandMode = true;
    cmdLine = ":";
    if (sessionActive) lastActivityMs = millis();
    redrawOLED();
    return;
  }

  // If building a command, collect until Enter (still no session start)
if (inCommandMode || cmdLine.length() > 0) {
  if (c == '\n') {

    // ✅ RESERVED: let the Pi handle :ai commands (no "Unknown cmd")
    if (isPiAICommand(cmdLine)) {
      showToast("AI", 700);
      Serial.println("Pi AI command detected; ignoring on ESP32.");
      // just exit command mode; do not run handleCommand()
      cmdLine = "";
      inCommandMode = false;
      redrawOLED();
      return;
    }

    handleCommand(cmdLine);
    cmdLine = "";
    inCommandMode = false;
  } else if (c == '\b' || (uint8_t)c == 127) {
    if (cmdLine.length() > 0) cmdLine.remove(cmdLine.length() - 1);
    redrawOLED();
  } else if (c >= 32 && c <= 126) {
    cmdLine += c;
    redrawOLED();
  }
  if (sessionActive) lastActivityMs = millis();
  return;
}

  // =========================
  // HELP MODE INPUT
  // =========================
  if (uiMode == MODE_HELP) {
    if (c == 'b' || c == 'e') { uiMode = MODE_EDIT; showToast("Edit"); redrawOLED(); }
    requestEinkRedrawImmediate();
    return;
  }

  // =========================
  // FILE MANAGER MODE INPUT
  // =========================
  if (uiMode == MODE_FM_LIST) {
    if (c == 'j') { // down
      if (!fmFiles.empty()) fmSelected = min(fmSelected + 1, (int)fmFiles.size() - 1);
    } else if (c == 'k') { // up
      fmSelected = max(0, fmSelected - 1);
    } else if (c == 'r') { // refresh
      fmRefresh();
      showToast("Ref");
    } else if (c == 'd') { // delete selected
      if (!fmFiles.empty()) {
        String path = fmFiles[fmSelected];
        if (LittleFS.exists(path) && LittleFS.remove(path)) showToast("Del");
        else showToast("NoF");
        fmRefresh();
      }
      requestEinkRedraw();
      return;
    } else if (c == 'e') { // exit to editor
      uiMode = MODE_EDIT;
      showToast("Edit");
      redrawOLED();
      return;
    } else if (c == 'o') { // open
      if (!fmFiles.empty()) {
        saveNote();
        currentNotePath = fmFiles[fmSelected];
        (void)loadNote();
        uiMode = MODE_EDIT;
        showToast("Open");
        redrawOLED();
      }
      return;
    } else {
      // ignore other keys
      return;
    }

    // keep selected visible (simple scroll)
    int visibleRows = 10; // rough; eink_ui also computes its own
    if (fmSelected < fmScroll) fmScroll = fmSelected;
    if (fmSelected >= fmScroll + visibleRows) fmScroll = fmSelected - visibleRows + 1;

    requestEinkRedraw();
    return;
  }

  if (uiMode == MODE_FM_VIEW) {
    if (c == 'j') fmViewScrollLine++;
    else if (c == 'k') fmViewScrollLine = max(0, fmViewScrollLine - 1);
    else if (c == 'e') {
      saveNote();
      currentNotePath = fmOpenPath;
      (void)loadNote();
      uiMode = MODE_EDIT;
      showToast("Edit");
      redrawOLED();
      return;
    } else if (c == 'd') {
      if (LittleFS.exists(fmOpenPath) && LittleFS.remove(fmOpenPath)) {
        fmOpenContent = "";
        showToast("Del");
        uiMode = MODE_FM_LIST;
        fmRefresh();
        requestEinkRedraw();
      } else {
        showToast("NoF");
      }
      return;
    }
    else if (c == 'b') {
      uiMode = MODE_FM_LIST;
      requestEinkRedraw();
      showToast("Back");
      return;
    } else {
      return;
    }
    requestEinkRedraw();
    return;
  }

  if (uiMode == MODE_NOTE_PREVIEW) {
    if (c == 'j') notePreviewScrollLine++;
    else if (c == 'k') notePreviewScrollLine = max(0, notePreviewScrollLine - 1);
    else if (c == 'e') { uiMode = MODE_EDIT; showToast("Edit"); redrawOLED(); return; }
    else return;
    requestEinkRedraw();
    return;
  }

  // Normal typing: starts sessions (respect post-end grace window)
  unsigned long now = millis();
  if (!sessionActive && now >= noAutoSessionUntilMs) {
    sessionStart();
  }
  if (sessionActive) lastActivityMs = now;

  noteAppendChar(c);

  // count printable chars (TAB converted to spaces inside noteAppendChar)
  if (c >= 32 && c <= 126) sessionCharsAdded++;

  redrawOLED();
}

void setup() {
  Serial.begin(9600);
  delay(1200);

  // Debug pins
  pinMode(OLED_CS, OUTPUT);  digitalWrite(OLED_CS, HIGH);   // OLED_CS (deselect)
  pinMode(EPD_CS, OUTPUT);   digitalWrite(EPD_CS, HIGH);    // EPD_CS (deselect)
  pinMode(25, INPUT_PULLUP);                    // EPD_BUSY (monitor)

  Serial.printf("BUSY raw before init: %d\n", digitalRead(25));

  // Start Pi UART (Serial2)
  PI_UART.begin(9600, SERIAL_8N1, PI_UART_RX, PI_UART_TX);

  // Init SPI (Shared) - Reverted to custom pins (SCK=13, MISO=12, MOSI=14)
  SPI.begin(13, 12, 14);

  // Init E-Ink FIRST (sensitive)
  einkInit();
  Serial.printf("BUSY raw after init: %d\n", digitalRead(25));

  // Init OLED SECOND
  u8g2.setBusClock(1000000);
  u8g2.begin();

  einkShowSplash("HELLO", "7IN5 V2 test");
  delay(1000); // Give splash time to finish before FS ops

  fsOK = LittleFS.begin(false);
  if (!fsOK) {
    Serial.println("LittleFS mount failed. Formatting...");
    LittleFS.format();
    fsOK = LittleFS.begin(false);
  }
  Serial.println(fsOK ? "LittleFS mounted." : "LittleFS FAILED.");

  fmEnsureDir();
  fmRefresh();
  // One-time E-Ink render so the screen stays on with UI
  UiMode prevMode = uiMode;
  uiMode = MODE_FM_LIST;
  requestEinkRedraw();
  flushEinkIfNeeded();
  uiMode = prevMode;

  bool loaded = loadNote();
  showToast(loaded ? "Loaded" : "New", 900);

  if (USE_WIFI_TIME) {
    showToast("WiFi", 800);
    timeOK = syncTimeNTP();
    showToast(timeOK ? "Time" : "NoT", 1100);
    // if (timeOK) startWebServerIfNeeded();
  } else {
    timeOK = false;
  }

  Serial.println("Step 6 ready (Pi UART keyboard):");
  printQuickHelp();
  Serial.println("Input sources: USB Serial + Pi UART (GPIO16/17).");
  if (!timeOK) Serial.println("Tip: run :sync first (hotspot ON).");

  redrawOLED();
}

void loop() {
  // Handle web requests ASAP
  // if (webStarted) server.handleClient();

  unsigned long nowMs = millis();

  // Cursor blink
  if (nowMs - lastCursorToggle > 500) {
    lastCursorToggle = nowMs;
    cursorOn = !cursorOn;
    redrawOLED();
  }

  // Session logic
  if (sessionActive) {
    if (nowMs - lastActivityMs > IDLE_THRESHOLD_MS) {
      sessionEnd("idle");
      redrawOLED();
    } else {
      sessionTick();
    }
  }

  // Read from Pi UART (keyboard bridge)
  while (PI_UART.available()) {
    char c = (char)PI_UART.read();
    processIncomingChar(c);
  }

  // Read from USB Serial too (debug/backup)
  while (Serial.available()) {
    char c = (char)Serial.read();
    processIncomingChar(c);
  }

  flushEinkIfNeeded();

  // Toast timeout
  if (toastUntil > 0 && toastUntil <= millis()) {
    toastUntil = 0;
    redrawOLED();
  }

  delay(5);
}