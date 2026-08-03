// src/main.cpp — MonoScribe UI update
// Adds beginner-friendly home screen, command guide, readable command aliases,
// safer delete confirmation, and save-without-surprise-preview behavior.

#include <Arduino.h>
#include "secrets.h"
#include <U8g2lib.h>
#include <SPI.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <time.h>
#include "eink_ui.h"

// ===== OLED / EPD SPI pins =====
static const uint8_t OLED_CS  = 5;
static const uint8_t OLED_DC  = 4;
static const uint8_t OLED_RST = 19;
static const uint8_t EPD_CS   = 15;

// ===== UI Modes =====
enum UiMode {
  MODE_HOME,
  MODE_EDIT,
  MODE_FM_LIST,
  MODE_FM_VIEW,
  MODE_NOTE_PREVIEW,
  MODE_HELP,
  MODE_DELETE_CONFIRM
};
UiMode uiMode = MODE_HOME;

// FM State
const String NOTES_DIR = "/notes";
std::vector<String> fmFiles;
int fmSelected = 0;
int fmScroll = 0;
String fmOpenPath = "";
String fmOpenContent = "";
int fmViewScrollLine = 0;
int notePreviewScrollLine = 0;
String pendingDeletePath = "";

// ===== Note buffer =====
String noteText = "";

// Files / active note
String currentNotePath = "/notes/current.txt";

// Command buffer (shared across Serial + Serial2)
String cmdLine = "";
bool inCommandMode = false;

// --- E-ink redraw throttle ---
static bool einkDirty = false;
static unsigned long lastEinkMs = 0;
static unsigned long lastInputMs = 0;
static const unsigned long EINK_MIN_INTERVAL_MS = 1200;
static const unsigned long EINK_IDLE_BEFORE_REFRESH_MS = 300;

// Shared SPI bus pins
static const int SPI_SCK  = 13;
static const int SPI_MISO = 12;
static const int SPI_MOSI = 14;

U8G2_SH1122_256X64_F_4W_HW_SPI u8g2(U8G2_R0, OLED_CS, OLED_DC, OLED_RST);

// ===== Pi UART -> ESP32 Serial2 pins =====
static const int PI_UART_RX = 16; // ESP32 RX2 (connect to Pi TXD0)
static const int PI_UART_TX = 17; // ESP32 TX2 (connect to Pi RXD0)
HardwareSerial &PI_UART = Serial2;

// OLED view state
bool cursorOn = true;
unsigned long lastCursorToggle = 0;
static const int MAX_CHARS_PER_LINE = 28;

// Toast
String toastMsg = "";
unsigned long toastUntil = 0;

// Files
bool fsOK = false;

// ===== WiFi + Time (NTP) =====
const bool USE_WIFI_TIME = true;
const char* WIFI_SSID = MONOSCRIBE_WIFI_SSID;
const char* WIFI_PASS = MONOSCRIBE_WIFI_PASS;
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

// ===== Command UX improvements =====
unsigned long noAutoSessionUntilMs = 0;
static const unsigned long POST_END_GRACE_MS = 2000;
static const int TAB_SPACES = 2;

// ---------- Forward declarations ----------
static void redrawOLED();
static bool saveNote();
static bool loadNote();
static String filenameOnly(String path);
static bool writeEmptyFile(const String& path);
static bool ensureNoteDir();
static void showToast(const String &msg, unsigned long ms = 900);
static void requestEinkRedraw();
static void requestEinkRedrawImmediate();
static void flushEinkIfNeeded();
void fmRefresh();
void fmEnsureDir();

void fmRefresh() {
  fsListTxtFiles(NOTES_DIR, fmFiles);
  if (fmSelected >= (int)fmFiles.size()) fmSelected = 0;
  if (fmSelected < 0) fmSelected = 0;
  fmScroll = 0;
}

void fmEnsureDir() {
  if (!LittleFS.exists(NOTES_DIR)) LittleFS.mkdir(NOTES_DIR);
}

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

  digitalWrite(OLED_CS, HIGH);

  if (uiMode == MODE_HOME) {
    einkRenderHome();
  } else if (uiMode == MODE_DELETE_CONFIRM) {
    String name = pendingDeletePath;
    int slash = name.lastIndexOf('/');
    if (slash >= 0) name = name.substring(slash + 1);
    einkRenderDeleteConfirm(name);
  } else if (uiMode == MODE_HELP) {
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

// ---------- Toast ----------
static void showToast(const String &msg, unsigned long ms) {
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
  Serial.println("Commands: :help :save/:s :load/:l :clear/:c :files/:fm :new <name> :open <name> :use <name> :view :edit");
  Serial.println("          :page :rename <name> :del :ip :time :sync :end :export/:ics :dumpics :dumpsess :resetday");
  Serial.println("Home keys: n new, f files, e editor, a AI help, h help");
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
static bool isEpochValid(time_t t) { return (t > 1700000000); }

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

  setenv("TZ", TZ_NY, 1);
  tzset();
  configTime(0, 0, "pool.ntp.org", "time.nist.gov", "time.google.com");

  start = millis();
  while (millis() - start < timeoutMs) {
    time_t now = time(nullptr);
    if (isEpochValid(now)) return true;
    delay(250);
  }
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
  if (!f) return;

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
      Serial.printf("Session ended (%s). %lus\n", reason, activeSec);
    }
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
  ics.print("SUMMARY:"); ics.println("Writing Session (" + String(activeSec / 60UL) + "m)");
  ics.print("DESCRIPTION:"); ics.println("Active seconds: " + String(activeSec) + "\\nChars: " + String(chars));
  ics.println("END:VEVENT");
}

static bool parseJSONLLine(const String &line, long &startE, long &endE, unsigned long &activeSec, unsigned long &chars) {
  long s=0,e=0; unsigned long a=0,c=0;
  int n = sscanf(line.c_str(), "{\"start\":%ld,\"end\":%ld,\"active_sec\":%lu,\"chars\":%lu}", &s, &e, &a, &c);
  if (n == 4) { startE=s; endE=e; activeSec=a; chars=c; return true; }
  return false;
}

static bool generateICSForToday() {
  if (!fsOK || !timeOK) return false;
  String sessionsPath = sessionsPathForToday();
  if (!LittleFS.exists(sessionsPath.c_str())) return false;

  File in = LittleFS.open(sessionsPath.c_str(), "r");
  if (!in) return false;

  File out = LittleFS.open(icsPathForToday().c_str(), "w");
  if (!out) { in.close(); return false; }

  writeICSHeader(out);
  int idx = 0;
  while (in.available()) {
    String line = in.readStringUntil('\n');
    line.trim();
    long sE, eE; unsigned long aSec, ch;
    if (parseJSONLLine(line, sE, eE, aSec, ch)) {
      if (isEpochValid((time_t)sE) && isEpochValid((time_t)eE)) {
        writeVEVENT(out, (time_t)sE, (time_t)eE, aSec, ch, idx++);
      }
    }
  }
  writeICSFooter(out);
  in.close();
  out.close();
  return true;
}

static void resetTodayLogs() {
  if (!fsOK || !timeOK) return;
  String sp = sessionsPathForToday();
  String ip = icsPathForToday();
  if (LittleFS.exists(sp.c_str())) LittleFS.remove(sp.c_str());
  if (LittleFS.exists(ip.c_str())) LittleFS.remove(ip.c_str());
  showToast("Reset");
}

static bool dumpFileToSerial(const String &path, const char* label) {
  if (!fsOK || !LittleFS.exists(path.c_str())) return false;
  File f = LittleFS.open(path.c_str(), "r");
  if (!f) return false;
  Serial.println();
  Serial.print("----- BEGIN "); Serial.print(label); Serial.print(" "); Serial.print(path); Serial.println(" -----");
  while (f.available()) Serial.write((uint8_t)f.read());
  f.close();
  Serial.println();
  Serial.print("----- END "); Serial.print(label); Serial.println(" -----");
  return true;
}

// ---------- OLED render ----------
static void redrawOLED() {
  String l1, l2;
  getLastTwoLines(noteText, l1, l2);

  digitalWrite(EPD_CS, HIGH);
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x10_tf);

  unsigned long sessMin  = sessionActive ? (sessionActiveMs / 60000UL) : 0;
  unsigned long todayMin = todayActiveMs / 60000UL;

  String fname = filenameOnly(currentNotePath);

  char header[96];
  if (uiMode == MODE_HOME) {
    snprintf(header, sizeof(header), "HOME: n new  f files  e editor  h help");
  } else if (inCommandMode || cmdLine.length() > 0) {
    snprintf(header, sizeof(header), "COMMAND MODE: type command + Enter");
  } else if (!fsOK) {
    snprintf(header, sizeof(header), "FS FAIL");
  } else if (!timeOK) {
    snprintf(header, sizeof(header), "No Time -> :sync   [%s] %lum", fname.c_str(), todayMin);
  } else if (sessionActive) {
    snprintf(header, sizeof(header), "Writing [%s] Sess %lum Today %lum", fname.c_str(), sessMin, todayMin);
  } else {
    snprintf(header, sizeof(header), "Ready [%s] Today %lum", fname.c_str(), todayMin);
  }

  u8g2.drawStr(0, 12, header);

  if (inCommandMode || cmdLine.length() > 0) {
    u8g2.drawStr(0, 32, "Examples: :save :files :view");
    String cmd = cmdLine;
    if (cursorOn) cmd += "_";
    u8g2.drawStr(0, 52, cmd.c_str());
  } else if (uiMode == MODE_HOME) {
    u8g2.drawStr(0, 32, "n New  f Files  e Editor");
    u8g2.drawStr(0, 52, "a AI help  h Help  : Command");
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
  cmd.replace("\r", "");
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

  } else if (cmd == ":s" || cmd == ":save") {
    bool ok = saveNote();
    showToast(ok ? "Saved" : "SErr");
    Serial.println(ok ? "Saved note." : "Save failed.");
    if (ok) einkRenderStatusMessage("SAVED", filenameOnly(currentNotePath));

  } else if (cmd == ":l" || cmd == ":load") {
    bool ok = loadNote();
    showToast(ok ? "Loaded" : "NFile");
    Serial.println(ok ? "Loaded note." : "No saved note found.");

  } else if (cmd == ":c" || cmd == ":clear") {
    noteText = "";
    showToast("Clr");
    Serial.println("Cleared note.");

  } else if (cmd == ":time") {
    if (!timeOK) {
      Serial.println("Time not synced yet. Do :sync.");
      showToast("NoT");
    } else {
      Serial.print("Local time: "); Serial.println(epochToLocalShort(time(nullptr)));
      Serial.print("Date: "); Serial.println(todayYYYYMMDD());
      showToast("Time");
    }

  } else if (cmd == ":sync") {
    trySyncTimeNow();

  } else if (cmd == ":end") {
    if (!sessionActive) {
      Serial.println("No active session. Start typing to begin one.");
      showToast("NoSess");
    } else {
      sessionEnd("manual");
      noAutoSessionUntilMs = millis() + POST_END_GRACE_MS;
      showToast("Ended");
    }

  } else if (cmd == ":ics" || cmd == ":export") {
    if (!timeOK) {
      Serial.println("Can't export ICS without time. Do :sync first.");
      showToast("NoT");
    } else if (sessionActive) {
      Serial.println("Active session ON. Do :end first, then :export.");
      showToast("End1");
    } else {
      bool ok = generateICSForToday();
      showToast(ok ? "ICS" : "ICSE");
      Serial.println(ok ? "Generated ICS for today." : "ICS failed.");
    }

  } else if (cmd == ":dumpics") {
    if (!timeOK) showToast("NoT");
    else showToast(dumpFileToSerial(icsPathForToday(), "ICS") ? "Dump" : "NoF");

  } else if (cmd == ":dumpsess") {
    if (!timeOK) showToast("NoT");
    else showToast(dumpFileToSerial(sessionsPathForToday(), "SESSIONS") ? "Dump" : "NoF");

  } else if (cmd == ":files" || cmd == ":notes" || cmd == ":fm") {
    (void)ensureNoteDir();
    uiMode = MODE_FM_LIST;
    fmRefresh();
    requestEinkRedrawImmediate();
    showToast("FILES");

  } else if (cmd == ":page") {
    Serial.print("Current note: "); Serial.println(currentNotePath);
    showToast("PAGE");

  } else if (cmd.startsWith(":open ")) {
    String path = normalizeNoteName(cmdArg(cmd, ":open "));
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
    String path = normalizeNoteName(cmdArg(cmd, ":use "));
    if (path.length() == 0) { showToast("Bad"); redrawOLED(); return; }
    saveNote();
    if (!LittleFS.exists(path)) (void)writeEmptyFile(path);
    currentNotePath = path;
    (void)loadNote();
    uiMode = MODE_EDIT;
    showToast("USE");

  } else if (cmd.startsWith(":new ")) {
    String path = normalizeNoteName(cmdArg(cmd, ":new "));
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
      einkRenderStatusMessage("NEW NOTE", filenameOnly(path) + " created. Start typing.");
      showToast("NEW");
    }

  } else if (cmd == ":view") {
    uiMode = MODE_NOTE_PREVIEW;
    notePreviewScrollLine = 0;
    requestEinkRedrawImmediate();
    showToast("VIEW");

  } else if (cmd.startsWith(":rename ")) {
    String path = normalizeNoteName(cmdArg(cmd, ":rename "));
    if (path.length() == 0) { showToast("NoNm"); return; }
    if (!LittleFS.exists(currentNotePath)) showToast("NoF");
    else if (LittleFS.rename(currentNotePath, path)) { currentNotePath = path; showToast("Ren"); }
    else showToast("RenE");

  } else if (cmd == ":del") {
    pendingDeletePath = currentNotePath;
    uiMode = MODE_DELETE_CONFIRM;
    requestEinkRedrawImmediate();
    showToast("Del?");

  } else if (cmd == ":resetday") {
    resetTodayLogs();
    Serial.println("Day reset. Now: type -> :end -> :export");

  } else if (cmd == ":edit") {
    uiMode = MODE_EDIT;
    showToast("Editor");

  } else if (cmd == ":home") {
    uiMode = MODE_HOME;
    requestEinkRedrawImmediate();
    showToast("Home");

  } else {
    Serial.print("Unknown cmd: "); Serial.println(cmd);
    Serial.println("Type :help for commands.");
    showToast("Bad");
  }

  redrawOLED();
}

// ---------- Unified input processing ----------
static void processIncomingChar(char c) {
  Serial.print("ESP32 RX CHAR: ");

  if (c >= 32 && c <= 126) {
    Serial.print(c);
  } else if (c == '\n') {
    Serial.print("\\n");
  } else if (c == '\r') {
    Serial.print("\\r");
  } else {
    Serial.print(".");
  }

  Serial.print(" HEX: 0x");
  Serial.println((uint8_t)c, HEX);

  if (c == '\r') return;
  lastInputMs = millis();

  if (!inCommandMode && cmdLine.length() == 0 && c == ':') {
    inCommandMode = true;
    cmdLine = ":";
    if (sessionActive) lastActivityMs = millis();
    redrawOLED();
    einkRenderCommandGuide();
    return;
  }

  if (inCommandMode || cmdLine.length() > 0) {
    if (c == '\n') {
      if (isPiAICommand(cmdLine)) {
        showToast("AI", 700);
        Serial.println("Pi AI command detected; waiting for Python output.");

        cmdLine = "";
        inCommandMode = false;

        uiMode = MODE_EDIT;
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

  // HOME MODE INPUT
  if (uiMode == MODE_HOME) {
    if (c == 'n') {
      currentNotePath = "/notes/untitled.txt";
      noteText = "";
      writeEmptyFile(currentNotePath);
      uiMode = MODE_EDIT;
      showToast("NEW");
      redrawOLED();
      einkRenderStatusMessage("NEW NOTE", "Created untitled.txt. Start typing.");
      return;
    }
    if (c == 'f') {
      uiMode = MODE_FM_LIST;
      fmRefresh();
      requestEinkRedrawImmediate();
      showToast("FILES");
      return;
    }
    if (c == 'e') { uiMode = MODE_EDIT; showToast("Edit"); redrawOLED(); return; }
    if (c == 'h') { uiMode = MODE_HELP; requestEinkRedrawImmediate(); showToast("Help"); return; }
    if (c == 'a') {
      einkRenderStatusMessage("AI HELP", ":ai summarize\n:ai rewrite cleaner\n:ai study guide\n:ai model openai\n:ai model claude\n:ai status");
      showToast("AI");
      return;
    }
    return;
  }

  // DELETE CONFIRMATION
  if (uiMode == MODE_DELETE_CONFIRM) {
    if (c == 'y') {
      if (pendingDeletePath.length() && LittleFS.exists(pendingDeletePath)) {
        LittleFS.remove(pendingDeletePath);
        if (pendingDeletePath == currentNotePath) {
          noteText = "";
          currentNotePath = "/notes/current.txt";
          writeEmptyFile(currentNotePath);
        }
        showToast("Deleted");
      } else {
        showToast("NoF");
      }
      pendingDeletePath = "";
      uiMode = MODE_FM_LIST;
      fmRefresh();
      requestEinkRedrawImmediate();
      return;
    }
    if (c == 'n' || c == 'b' || c == 'e') {
      pendingDeletePath = "";
      uiMode = MODE_FM_LIST;
      showToast("Cancel");
      requestEinkRedrawImmediate();
      return;
    }
    return;
  }

  // HELP MODE INPUT
  if (uiMode == MODE_HELP) {
    if (c == 'b') { uiMode = MODE_HOME; showToast("Home"); requestEinkRedrawImmediate(); return; }
    if (c == 'e') { uiMode = MODE_EDIT; showToast("Edit"); redrawOLED(); return; }
    requestEinkRedrawImmediate();
    return;
  }

  // FILE MANAGER MODE INPUT
  if (uiMode == MODE_FM_LIST) {
    if (c == 'j') {
      if (!fmFiles.empty()) fmSelected = min(fmSelected + 1, (int)fmFiles.size() - 1);
    } else if (c == 'k') {
      fmSelected = max(0, fmSelected - 1);
    } else if (c == 'r') {
      fmRefresh();
      showToast("Ref");
    } else if (c == 'n') {
      currentNotePath = "/notes/untitled.txt";
      noteText = "";
      writeEmptyFile(currentNotePath);
      uiMode = MODE_EDIT;
      showToast("NEW");
      redrawOLED();
      return;
    } else if (c == 'd') {
      if (!fmFiles.empty()) {
        pendingDeletePath = fmFiles[fmSelected];
        uiMode = MODE_DELETE_CONFIRM;
        requestEinkRedrawImmediate();
        showToast("Del?");
      }
      return;
    } else if (c == 'e') {
      uiMode = MODE_EDIT;
      showToast("Edit");
      redrawOLED();
      return;
    } else if (c == 'b') {
      uiMode = MODE_HOME;
      showToast("Home");
      requestEinkRedrawImmediate();
      return;
    } else if (c == 'o' || c == '\n') {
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
      return;
    }

    int visibleRows = 10;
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
      pendingDeletePath = fmOpenPath;
      uiMode = MODE_DELETE_CONFIRM;
      requestEinkRedrawImmediate();
      showToast("Del?");
      return;
    } else if (c == 'b') {
      uiMode = MODE_FM_LIST;
      requestEinkRedraw();
      showToast("Back");
      return;
    } else return;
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

  // Normal typing
  unsigned long now = millis();
  if (!sessionActive && now >= noAutoSessionUntilMs) sessionStart();
  if (sessionActive) lastActivityMs = now;

  noteAppendChar(c);
  if (c >= 32 && c <= 126) sessionCharsAdded++;
  redrawOLED();
}

void setup() {
  Serial.begin(9600);
  delay(1200);

  pinMode(OLED_CS, OUTPUT);  digitalWrite(OLED_CS, HIGH);
  pinMode(EPD_CS, OUTPUT);   digitalWrite(EPD_CS, HIGH);
  pinMode(25, INPUT_PULLUP);

  Serial.printf("BUSY raw before init: %d\n", digitalRead(25));

  PI_UART.begin(9600, SERIAL_8N1, PI_UART_RX, PI_UART_TX);
  SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI);

  einkInit();
  Serial.printf("BUSY raw after init: %d\n", digitalRead(25));

  u8g2.setBusClock(1000000);
  u8g2.begin();

  einkShowSplash("MONOSCRIBE", "Starting interface...");
  delay(1000);

  fsOK = LittleFS.begin(false);
  if (!fsOK) {
    Serial.println("LittleFS mount failed. Formatting...");
    LittleFS.format();
    fsOK = LittleFS.begin(false);
  }
  Serial.println(fsOK ? "LittleFS mounted." : "LittleFS FAILED.");

  fmEnsureDir();
  fmRefresh();
  bool loaded = loadNote();
  showToast(loaded ? "Loaded" : "New", 900);

  if (USE_WIFI_TIME) {
    showToast("WiFi", 800);
    timeOK = syncTimeNTP();
    showToast(timeOK ? "Time" : "NoT", 1100);
  } else {
    timeOK = false;
  }

  uiMode = MODE_HOME;
  requestEinkRedrawImmediate();
  lastInputMs = millis() - EINK_IDLE_BEFORE_REFRESH_MS;
  flushEinkIfNeeded();

  Serial.println("MonoScribe UI ready.");
  printQuickHelp();
  redrawOLED();
}

void loop() {
  unsigned long nowMs = millis();

  if (nowMs - lastCursorToggle > 500) {
    lastCursorToggle = nowMs;
    cursorOn = !cursorOn;
    redrawOLED();
  }

  if (sessionActive) {
    if (nowMs - lastActivityMs > IDLE_THRESHOLD_MS) {
      sessionEnd("idle");
      redrawOLED();
    } else {
      sessionTick();
    }
  }

  while (PI_UART.available()) {
    char c = (char)PI_UART.read();
    processIncomingChar(c);
  }

  while (Serial.available()) {
    char c = (char)Serial.read();
    processIncomingChar(c);
  }

  flushEinkIfNeeded();

  if (toastUntil > 0 && toastUntil <= millis()) {
    toastUntil = 0;
    redrawOLED();
  }

  delay(5);
}
