#pragma once
#include <stddef.h>
#include <stdint.h>
struct HostUpdate {
  bool canRollBack() { return false; }
  bool rollBack() { return false; }
  size_t write(uint8_t*, size_t n) { return n; }
  bool end(bool = false) { return true; }
};
extern HostUpdate Update;
