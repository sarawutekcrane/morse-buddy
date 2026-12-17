#pragma once
// HOST STUB (not production): the Arduino surface ota_manager.cpp uses, for
// ota_test.cpp only. Serial output is captured into g_otaLog.
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include "freertos/task.h"  // on target Arduino.h brings FreeRTOS in
uint32_t millis();
void delay(uint32_t ms);
void yield();
extern std::string g_otaLog;
struct HostSerial {
  int printf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_otaLog += buf;
    return n;
  }
  void println(const char* s = "") { g_otaLog += s; g_otaLog += "\n"; }
  void print(const char* s) { g_otaLog += s; }
};
extern HostSerial Serial;
struct EspRestart {};  // thrown by ESP.restart(): the test catches it
struct HostEsp {
  uint32_t getFreeHeap();
  [[noreturn]] void restart() { throw EspRestart{}; }
};
extern HostEsp ESP;
