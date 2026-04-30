#include "eink_ui.h"

// =======================
// E-INK DISPLAY SELECTION
// =======================
// You MUST pick the correct display class for your exact 7.5" panel.
// In GxEPD2, different 7.5" panels map to different classes.
//
// Common ones (depending on your panel):
//  - GxEPD2_750      (typically 800x480)
//  - GxEPD2_750_T7   (typically 880x528 "HD")
//
// If compile fails here, open:
// .pio/libdeps/<env>/GxEPD2/src/epd/
// and pick the exact 7.5" class name that matches your Waveshare panel.

#define SPI_SPEED 2000000 // Slow down SPI for stability
static const bool EINK_USE_PARTIAL_REFRESH = true; // faster updates, lower contrast

#include <GxEPD2_BW.h>
#include <Fonts/FreeMono9pt7b.h>
#include <Fonts/FreeMonoBold9pt7b.h>
// #include <Fonts/FreeMono12pt7b.h>

// =======================
// YOUR E-INK PINS (EDIT)
// =======================
// These MUST match your ESP32 e-paper driver board wiring.
static const int EPD_CS   = 15;
static const int EPD_DC   = 27;
static const int EPD_RST  = 26;
static const int EPD_BUSY = 25;

// =======================
// DISPLAY OBJECT (CHOOSE ONE)
// =======================

// Option A: 7.5" 800x480 (paged, low-RAM)
GxEPD2_BW<GxEPD2_750_GDEY075T7, 16> display(GxEPD2_750_GDEY075T7(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));

static void refreshPanelFull() {
  display.refresh(false);
}

static void refreshPanelPartial() {
  display.refresh(true);
}

static uint32_t uiRefreshCount = 0;

static void refreshPanelUi() {
  uiRefreshCount++;

  // Every ~20 UI updates, do a full refresh to de-ghost + re-sync panel
  if (uiRefreshCount % 20 == 0) {
    refreshPanelFull();
    return;
  }

  if (EINK_USE_PARTIAL_REFRESH) refreshPanelPartial();
  else refreshPanelFull();
}

static void drawHeader(const String& title) {
  const int barH = 30;
  display.fillRect(0, 0, display.width(), barH, GxEPD_BLACK);
  display.setFont(&FreeMonoBold9pt7b);
  display.setTextColor(GxEPD_WHITE);
  display.setCursor(10, 22);
  display.print(title);
  display.setTextColor(GxEPD_BLACK);
}

static void drawFooter(const String& hint) {
  int h = display.height();
  const int barH = 26;
  display.fillRect(0, h - barH, display.width(), barH, GxEPD_BLACK);
  display.setFont(&FreeMono9pt7b);
  display.setTextColor(GxEPD_WHITE);
  display.setCursor(10, h - 8);
  display.print(hint);
  display.setTextColor(GxEPD_BLACK);
}

void einkInit() {
  display.init(115200, true, 50, false);

  display.setRotation(0);  // <-- rotate 90° (try 0/1/2/3)
  display.setTextColor(GxEPD_BLACK);
  display.setFullWindow();

  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.drawRect(0, 0, display.width(), display.height(), GxEPD_BLACK);
    display.setFont(&FreeMonoBold9pt7b);
    display.setCursor(12, 40);
    display.print("E-INK OK");
  } while (display.nextPage());

  refreshPanelFull(); // force full refresh for strong black text
}

void einkShowSplash(const String& title, const String& subtitle) {
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setFont(&FreeMonoBold9pt7b);
    display.setCursor(20, 60);
    display.print(title);

    display.setFont(&FreeMono9pt7b);
    display.setCursor(20, 90);
    display.print(subtitle);

    display.setCursor(20, 130);
    display.print("Loading...");
  } while (display.nextPage());

  refreshPanelFull(); // force full refresh for strong black text
}

bool fsListTxtFiles(const String& dir, std::vector<String>& out) {
  out.clear();
  if (!LittleFS.exists(dir)) return false;

  File root = LittleFS.open(dir, "r");
  if (!root || !root.isDirectory()) return false;

  File f = root.openNextFile();
  while (f) {
    if (!f.isDirectory()) {
      String name = String(f.name());
      if (name.endsWith(".txt")) out.push_back(name);
    }
    f = root.openNextFile();
  }
  return true;
}

bool fsReadTextFile(const String& path, String& out) {
  out = "";
  if (!LittleFS.exists(path)) return false;

  File f = LittleFS.open(path, "r");
  if (!f) return false;

  while (f.available()) out += (char)f.read();
  f.close();
  return true;
}

static std::vector<String> wrapLines(const String& text, int maxChars) {
  std::vector<String> lines;
  String cur = "";
  String word = "";

  auto flushWord = [&]() {
    if (word.length() == 0) return;

    if (cur.length() == 0) cur = word;
    else if ((int)(cur.length() + 1 + word.length()) <= maxChars) cur += " " + word;
    else { lines.push_back(cur); cur = word; }

    word = "";
  };

  for (size_t i = 0; i < text.length(); i++) {
    char c = text[i];
    if (c == '\r') continue;

    if (c == '\n') {
      flushWord();
      lines.push_back(cur);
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
  if (cur.length()) lines.push_back(cur);
  return lines;
}

void einkRenderFileList(const String& dir, const std::vector<String>& files, int selected, int scroll) {
  const int rowH = 26;
  const int topY = 42;
  const int listLeft = 10;
  const int listRight = display.width() - 16;

  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);

    String header = "FILES (" + String((int)files.size()) + ")  " + dir;
    drawHeader(header);
    drawFooter("j/k move  o open  d del  b back  r refresh");

    display.setFont(&FreeMono9pt7b);

    int visibleRows = (display.height() - 26 - topY) / rowH;
    if (visibleRows < 1) visibleRows = 1;

    if (files.empty()) {
      display.setTextColor(GxEPD_BLACK);
      display.setCursor(listLeft, topY + 12);
      display.print("(no .txt files)");
    }

    for (int i = 0; i < visibleRows; i++) {
      int idx = scroll + i;
      if (idx >= (int)files.size()) break;

      int y = topY + i * rowH;

      bool isSel = (idx == selected);
      if (isSel) {
        display.fillRect(0, y - 18, display.width(), rowH, GxEPD_BLACK);
        display.setTextColor(GxEPD_WHITE);
      } else {
        display.setTextColor(GxEPD_BLACK);
      }

      // Show just the filename tail
      String name = files[idx];
      int slash = name.lastIndexOf('/');
      if (slash >= 0) name = name.substring(slash + 1);

      display.setCursor(listLeft, y);
      display.print(String(idx + 1) + ". " + name);

      if (isSel) display.setTextColor(GxEPD_BLACK);
    }

    // Scroll indicator
    if (!files.empty()) {
      int barX = display.width() - 10;
      int barTop = topY - 18;
      int barH = display.height() - 26 - (topY - 18);
      display.drawRect(barX, barTop, 6, barH, GxEPD_BLACK);

      float frac = (float)selected / max(1, (int)files.size() - 1);
      int knobY = barTop + (int)(frac * (barH - 18));
      display.fillRect(barX + 1, knobY, 4, 18, GxEPD_BLACK);
    }

  } while (display.nextPage());

  refreshPanelUi(); // partial by default for speed

  // display.hibernate(); // Disabled for faster refresh (optional: use powerOff() or just nothing)
}

void einkRenderFileView(const String& path, const String& content, int scrollLine) {
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);

    // Header
    String name = path;
    int slash = name.lastIndexOf('/');
    if (slash >= 0) name = name.substring(slash + 1);
    drawHeader("OPEN  " + name);
    drawFooter("j/k scroll  e edit  d del  b back");

    display.setFont(&FreeMono9pt7b);
    display.setTextColor(GxEPD_BLACK);

    // Wrap text (roughly)
    int maxChars = 80; // adjust if font/rotation changes
    auto lines = wrapLines(content, maxChars);

    int y = 44;
    int lineH = 18;
    int maxLines = (display.height() - 26 - y) / lineH;

    for (int i = 0; i < maxLines; i++) {
      int li = scrollLine + i;
      if (li >= (int)lines.size()) break;
      display.setCursor(10, y + i * lineH);
      display.print(lines[li]);
    }

    if (!lines.empty()) {
      int total = (int)lines.size();
      int cur = min(total, max(1, scrollLine + 1));
      display.setTextColor(GxEPD_WHITE);
      display.setFont(&FreeMono9pt7b);
      String pos = String(cur) + "/" + String(total);
      int h = display.height();
      int w = display.width();
      display.setCursor(w - 70, h - 8);
      display.print(pos);
      display.setTextColor(GxEPD_BLACK);
    }

  } while (display.nextPage());

  refreshPanelUi(); // partial by default for speed

  // display.hibernate();
}

void einkRenderNotePreview(const String& title, const String& content, int scrollLine) {
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);

    drawHeader("NOTE  " + title);
    drawFooter("j/k scroll  e edit  :edit back");

    display.setFont(&FreeMono9pt7b);
    display.setTextColor(GxEPD_BLACK);

    int maxChars = 80;
    auto lines = wrapLines(content, maxChars);

    int y = 44;
    int lineH = 18;
    int maxLines = (display.height() - 26 - y) / lineH;

    for (int i = 0; i < maxLines; i++) {
      int li = scrollLine + i;
      if (li >= (int)lines.size()) break;
      display.setCursor(10, y + i * lineH);
      display.print(lines[li]);
    }
  } while (display.nextPage());

  refreshPanelUi(); // partial by default for speed
}

void einkRenderHelp() {
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    drawHeader("HELP / COMMANDS");
    drawFooter("b back   :edit back   e edit");

    display.setFont(&FreeMono9pt7b);
    display.setTextColor(GxEPD_BLACK);

    int y = 50;
    int lh = 18;

    display.setCursor(10, y);           display.print("ESP32 Commands:");
    display.setCursor(10, y += lh);     display.print(":help  :files/:fm  :open <name>");
    display.setCursor(10, y += lh);     display.print(":use <name>  :new <name>  :rename <name>");
    display.setCursor(10, y += lh);     display.print(":del  :view  :edit");
    display.setCursor(10, y += lh);     display.print(":s(save)  :l(load)  :c(clear)");
    display.setCursor(10, y += lh);     display.print(":sync  :time  :end  :ics  :dumpics  :dumpsess");
    y += lh;

    display.setCursor(10, y += lh);     display.print("File Manager keys (on e-ink):");
    display.setCursor(10, y += lh);     display.print("j/k move   o open   d delete   r refresh   e edit");
    y += lh;

    display.setCursor(10, y += lh);     display.print("AI (runs on Raspberry Pi):");
    display.setCursor(10, y += lh);     display.print(":ai summarize");
    display.setCursor(10, y += lh);     display.print(":ai rewrite concise");
    display.setCursor(10, y += lh);     display.print(":ai summarize file <name>  (if enabled)");
  } while (display.nextPage());

  refreshPanelUi();
}
