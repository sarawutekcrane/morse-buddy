#pragma once
// HOST STUB (not production): the Preferences calls ota_manager.cpp makes.
#include <stdint.h>
#include <map>
#include <string>
class Preferences {
 public:
  std::map<std::string, uint32_t> kv;
  bool isKey(const char* k) { return kv.count(k) != 0; }
  bool getBool(const char* k, bool d = false) { return isKey(k) ? kv[k] != 0 : d; }
  size_t putBool(const char* k, bool v) { kv[k] = v; return 1; }
  uint32_t getUInt(const char* k, uint32_t d = 0) { return isKey(k) ? kv[k] : d; }
  size_t putUInt(const char* k, uint32_t v) { kv[k] = v; return 4; }
};
