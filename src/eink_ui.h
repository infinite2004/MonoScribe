#pragma once
#include <Arduino.h>
#include <LittleFS.h>
#include <vector>

// Forward-declare (implemented in eink_ui.cpp)
void einkInit();
void einkShowSplash(const String& title, const String& subtitle);
void einkRenderHome();
void einkRenderCommandGuide();
void einkRenderDeleteConfirm(const String& filename);
void einkRenderStatusMessage(const String& title, const String& body);
void einkRenderFileList(const String& dir, const std::vector<String>& files, int selected, int scroll);
void einkRenderFileView(const String& path, const String& content, int scrollLine);
void einkRenderNotePreview(const String& title, const String& content, int scrollLine);
void einkRenderHelp();

// Helpers
bool fsListTxtFiles(const String& dir, std::vector<String>& out);
bool fsReadTextFile(const String& path, String& out);
