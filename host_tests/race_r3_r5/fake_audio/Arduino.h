#pragma once
// HOST STUB (not production): Arduino surface for audio_test.cpp.
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
uint32_t millis();
void delay(uint32_t ms);
void hostSerialLine(const char* line);  // audio_test.cpp collects every printed line
struct HostSerial {
  int printf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    hostSerialLine(buf);
    return n;
  }
  void println(const char* s = "") { hostSerialLine(s); }
  void print(const char* s) { hostSerialLine(s); }
};
extern HostSerial Serial;
