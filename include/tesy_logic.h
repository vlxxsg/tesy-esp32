// Pure helpers of the firmware (decoding, parsing, escaping). No Arduino includes.
#pragma once

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>

// Tank temperature register pair, 16-bit little endian in 1/256 degC.
// NAN below 1.0: an unplugged NTC reads 0x00D6 (0.84) or 0.
inline float decodeTemp(uint8_t lo, uint8_t hi) {
  float v = (uint16_t)(lo | (hi << 8)) / 256.0f;
  return v < 1.0f ? NAN : v;
}

// Exactly 2*n hex digits -> n bytes. False on a wrong length or a non-hex character.
inline bool hexToBytes(const char *s, uint8_t *out, size_t n) {
  if (!s || strlen(s) != n * 2) return false;
  for (size_t i = 0; i < n; i++) {
    char tmp[3] = {s[2 * i], s[2 * i + 1], 0};
    char *end;
    long v = strtol(tmp, &end, 16);
    if (*end || tmp[0] == '-' || tmp[0] == '+' || tmp[0] == ' ') return false;
    out[i] = (uint8_t)v;
  }
  return true;
}

// API day name (MO..SU) -> index in the controller's program block order
// SA SU MO TU WE TH FR (the day's block is 0x91 + index for P1). -1 if unknown.
inline int dayIndex(const char *two) {
  static const char *ORDER[7] = {"SA", "SU", "MO", "TU", "WE", "TH", "FR"};
  if (!two || strlen(two) != 2) return -1;
  for (int i = 0; i < 7; i++)
    if (two[0] == ORDER[i][0] && two[1] == ORDER[i][1]) return i;
  return -1;
}

// Controllers this firmware was tested with (register 80, first two bytes).
// BelliSlimo: id 2002 (hsw 200216 and 200217).
inline bool controllerSupported(const uint8_t id[2]) { return id[0] == 0x20 && id[1] == 0x02; }

// Heating element running time, like the original module's pwc_t / pwc_u counters
// ("seconds element 1;seconds element 2"). Register 04 has one "element on" bit per element.
// The Tesy integration multiplies element 1 by parNF byte 19 x 20 W and element 2 by byte 20 x 20 W.
// Measured on a BelliSlimo EC with a power meter: bit1 (right tank) draws ~1160 W = byte 19 (0x3C,
// 1200 W); the other element draws ~2120 W = byte 20 (0x6E, 2200 W). The two never run together.
static const uint8_t HEAT_BIT[2] = {0x02, 0x04};

struct HeatCounter {
  uint32_t sec[2] = {0, 0};    // whole seconds per element
  uint32_t carryMs[2] = {0, 0};  // part of a second not counted yet
};

// Adds `ms` of running time to every element whose bit is set in `reg04`.
inline void heatTick(HeatCounter &c, uint8_t reg04, uint32_t ms) {
  for (int i = 0; i < 2; i++) {
    if (!(reg04 & HEAT_BIT[i])) continue;
    uint32_t t = c.carryMs[i] + ms;
    c.sec[i] += t / 1000;
    c.carryMs[i] = t % 1000;
  }
}

// "a;b", the format of pwc_t and of pwc_u.utc
inline void pwcPair(uint32_t a, uint32_t b, char *out, size_t n) {
  snprintf(out, n, "%lu;%lu", (unsigned long)a, (unsigned long)b);
}

// Appends `in` to `out`, escaped for a JSON string value (", \ and control characters).
inline void jsonEscapeTo(const char *in, std::string &out) {
  static const char *HEX_DIGITS = "0123456789abcdef";
  for (const char *p = in; p && *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (c == '"' || c == '\\') {
      out += '\\';
      out += (char)c;
    } else if (c < 0x20) {
      out += "\\u00";
      out += HEX_DIGITS[c >> 4];
      out += HEX_DIGITS[c & 15];
    } else {
      out += (char)c;
    }
  }
}

// Appends `in` to `out`, escaped for HTML text and attribute values.
inline void htmlEscapeTo(const char *in, std::string &out) {
  for (const char *p = in; p && *p; p++) {
    switch (*p) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out += *p;
    }
  }
}

// Result of the last Wi-Fi join attempt for the setup page. state: 0 none, 1 connected,
// 2 network not heard in the scan, 3 failed (reason = the last disconnect reason).
inline const char *joinResultName(int state, uint8_t reason) {
  switch (state) {
    case 0: return "";
    case 1: return "ok";
    case 2: return "notfound";
    default: break;
  }
  if (reason == 15 || reason == 202 || reason == 204) return "password";
  if (reason == 2) return "noanswer";
  return "failed";
}
