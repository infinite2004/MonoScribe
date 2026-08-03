# MonoScribe

> A distraction-free E-Ink note-taking device powered by an ESP32 with
> optional Raspberry Pi AI integration.

## Overview

MonoScribe is a custom-built note-taking system designed to recreate the
focus of paper while adding modern digital capabilities. The project
combines an ESP32-S3, a 7.5-inch Waveshare E-Ink display, a 256×64 OLED
status display, LittleFS storage, and an optional Raspberry Pi bridge
that enables Bluetooth keyboard input and cloud AI assistance.

### Features

-   Focused writing experience
-   7.5-inch E-Ink display
-   OLED status display
-   LittleFS persistent storage
-   File manager
-   Writing session tracking
-   UART communication
-   Optional AI summaries, rewriting, and study guides

## Architecture

``` text
Bluetooth Keyboard
        |
        v
 Raspberry Pi (optional/private bridge)
        |
       UART
        |
        v
     ESP32-S3
      |- OLED UI
      |- E-Ink UI
      |- LittleFS
      |- File Manager
      |- Session Tracking
```

## Repository

-   `src/main.cpp` --- Main firmware
-   `src/eink_ui.cpp` --- E-Ink rendering
-   `src/eink_ui.h` --- UI interface

## Building

1.  Install PlatformIO.
2.  Clone the repository.
3.  Open in VS Code.
4.  Build and upload.
5.  Connect the hardware.

## AI Integration

The Raspberry Pi bridge is intentionally private. It manages Bluetooth
keyboard input, note synchronization, and AI requests to OpenAI and
Claude.

If you are interested in the complete system or collaborating, feel free
to reach out.

## Security

This repository excludes:

-   API keys
-   Wi-Fi credentials
-   Environment files
-   Raspberry Pi bridge source code
-   Personal notes

## License

Add your preferred open-source license before publishing.
