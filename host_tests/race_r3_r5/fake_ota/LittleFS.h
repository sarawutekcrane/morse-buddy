#pragma once
#include <stddef.h>
struct HostLittleFS { size_t totalBytes() { return 1024 * 1024; } };
extern HostLittleFS LittleFS;
