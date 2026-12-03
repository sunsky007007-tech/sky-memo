#pragma once
#include <stdint.h>

// Copyright (c) 2026 孙凯意 (Kaiyi Sun). SPDX-License-Identifier: MIT
// See LICENSE and NOTICE at the repository root.

// Waveshare ESP32-S3-ePaper-1.54 / 1.54G (ESP32-S3-PICO-1-N8R8).
// E-paper rail and codec rail are P-MOSFET enables: active low.

static const int PIN_EPD_PWR = 6;
static const int PIN_EPD_BUSY = 8;
static const int PIN_EPD_RST = 9;
static const int PIN_EPD_DC = 10;
static const int PIN_EPD_CS = 11;
static const int PIN_EPD_SCK = 12;
static const int PIN_EPD_MOSI = 13;

static const int PIN_BAT_ADC = 4;
static const int PIN_BAT_LATCH = 17;
static const int PIN_PWR = 18;
static const int PIN_BOOT = 0;

static const int PIN_I2C_SDA = 47;
static const int PIN_I2C_SCL = 48;
static const int PIN_RTC_INT = 5;

static const int PIN_I2S_MCLK = 14;
static const int PIN_I2S_BCLK = 15;
static const int PIN_I2S_DIN = 16;   // codec ASDOUT -> ESP
static const int PIN_I2S_WS = 38;
static const int PIN_I2S_DOUT = 45;  // ESP -> codec DSDIN
static const int PIN_AUDIO_PWR = 42; // active low
static const int PIN_PA = 46;        // speaker amp, active high

static const int PIN_SD_CLK = 39;
static const int PIN_SD_CMD = 41;
static const int PIN_SD_D0 = 40;

static const uint8_t ES8311_ADDR = 0x18;
static const int EPD_W = 200;
static const int EPD_H = 200;
static const int EPD_BYTES = EPD_W * EPD_H / 8;

static const char *kVersion = "0.1.0";
static const char *kDeviceName = "SKY";
