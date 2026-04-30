#include <Arduino.h>
#include <U8g2lib.h>
#include <SPI.h>

static const uint8_t OLED_CS  = 5;
static const uint8_t OLED_DC  = 4;
static const uint8_t OLED_RST = 19;

static const int SPI_SCK  = 13;
static const int SPI_MISO = 12;
static const int SPI_MOSI = 14;

U8G2_SH1122_256X64_F_4W_HW_SPI u8g2(U8G2_R0, OLED_CS, OLED_DC, OLED_RST);

void setup() {
  SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI);
  u8g2.setBusClock(1000000);
  u8g2.begin();

  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x10_tf);
  u8g2.drawStr(0, 12, "OLED OK");
  u8g2.drawStr(0, 32, "SCK=13 MOSI=14");
  u8g2.drawStr(0, 52, "CS=5 DC=4 RST=19");
  u8g2.sendBuffer();
}

void loop() {}