// tesy-esp32 - open replacement Wi-Fi module for TESY BelliSlimo water heaters (ESP32-C3).
//
// The ESP32-C3 is wired to the heater's 4-pin "Wi Fi" socket and talks to the heater's
// controller (a PIC, I2C address 0x05, ~60 kHz) as I2C master, the same way the original
// TESY module does (see docs/PROTOCOL.md). It serves the original module's local HTTP API
// (http://IP/api?name=_all, name=X&set=Y), so the Home Assistant "Tesy" integration works
// unchanged, plus the tank temperatures (tankL/tankR...).
//
// Safety: the module becomes bus master at boot ('auto', on by default) only after it has seen
// no traffic from another master for 3 s. 'ro' (read-only) blocks every write to the
// controller, including the clock and the factory-reset acknowledgement.
//
// Console: TCP port 23 and USB serial; 'help' lists the commands.
// Web: http://IP/ is the Wi-Fi setup wizard (web/index.html, embedded by tools/embed_web.py),
// http://IP/diag the diagnostics. Without a home network the device opens its own access point
// tesy-esp32-XXXX (password TESY_PASSWORD, http://192.168.4.1); phones open the wizard by themselves.

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#include <stdarg.h>
#include <time.h>
#include "driver/i2c.h"
#include "esp_sntp.h"
#include "soc/gpio_struct.h"

#include "config.h"
#include "tesy_logic.h"
#include "web_pages_gz.h"  // generated from web/ by tools/embed_web.py

static const char *FW = FW_VERSION;
static const int PIN_SDA = 6;
static const int PIN_SCL = 7;
static const uint32_t I2C_HZ = 60000;
static uint8_t PIC = 0x05;  // changeable from the I2C scan (another heater model)
static const i2c_port_t PORT = I2C_NUM_0;
static const char *DEFAULT_TZ = "CET-1CEST,M3.5.0,M10.5.0/3";

static WebServer http(80);
static WiFiServer telnet(23);
static WiFiClient client;
static Preferences prefs;

// persisted settings
static bool cfgAuto = true;       // become master at boot
static String cfgTz = DEFAULT_TZ;
// The default password is public; a custom one (build flag) is never shown or logged.
static const char *shownPassword() {
  return strcmp(TESY_PASSWORD, "tesyesp32") == 0 ? TESY_PASSWORD : "(custom, set at build time)";
}
static bool cfgUntestedOk = false;  // user allowed writes to an untested controller
static bool cfgRo = false;        // read-only: never write to the PIC
static String cfgSsid, cfgPass;   // home network (empty: setup access point)
static String host;               // tesy-esp32-XXXX, set in setup()

// ---------------------------------------------------------------- output
// Last console messages, shown on the status page and kept in flash across power cuts.
static char ringLog[6144];
static size_t ringLen = 0;
static void ringAdd(const char *s) {
  char pre[16];
  snprintf(pre, sizeof(pre), "%7lus ", millis() / 1000);
  size_t lp = strlen(pre), ls = strlen(s);
  if (lp + ls >= sizeof(ringLog) / 2) return;
  if (ringLen + lp + ls >= sizeof(ringLog)) {  // drop the oldest half
    size_t cut = ringLen / 2;
    while (cut < ringLen && ringLog[cut - 1] != '\n') cut++;
    memmove(ringLog, ringLog + cut, ringLen - cut);
    ringLen -= cut;
  }
  memcpy(ringLog + ringLen, pre, lp);
  ringLen += lp;
  memcpy(ringLog + ringLen, s, ls);
  ringLen += ls;
}

static bool logI2c = false;
static void out(const char *fmt, ...) {
  static char msg[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  Serial.print(msg);
  if (client && client.connected()) client.print(msg);
  // the ring gets whole lines only (some messages are printed in pieces)
  static char line[600];
  static size_t ll = 0;
  for (const char *p = msg; *p; p++) {
    if (ll < sizeof(line) - 2) line[ll++] = *p;
    if (*p == '\n') { line[ll] = 0; ringAdd(line); ll = 0; }
  }
}

static String prevLog;
static void saveLog() {
  size_t from = ringLen > 3500 ? ringLen - 3500 : 0;
  while (from > 0 && from < ringLen && ringLog[from - 1] != '\n') from++;
  prefs.putString("log", String(ringLog + from, ringLen - from));
}

static const char *resetReasonStr() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "POWERON";
    case ESP_RST_SW: return "SOFTWARE";
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_INT_WDT: return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT: return "WDT";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    default: return "OTHER";
  }
}

// ---------------------------------------------------------------- PIC state
struct Pic {
  bool online = false;
  uint8_t id[3] = {0};
  bool tested = false;  // id is on the tested list (controllerSupported)
  bool idOk = false;
  uint8_t r00 = 0, r01 = 0, r02 = 0, r03 = 0x80, r04 = 0, r1F = 0, r29 = 0, r2E = 0, r2F = 0;
  bool regsOk = false;
  uint8_t clk[7] = {0};  // 16..1C: ss mm hh DD wd(SA=0) MM YY
  bool clkOk = false;
  uint8_t vac[6] = {0};
  bool vacOk = false;
  uint8_t parNF[32] = {0};
  bool parOk = false;
  uint8_t prg[21][24];
  bool prgOk[21] = {false};
  // Tank temperatures, 16-bit little endian, 1/256 degC (found on the BelliSlimo EC heater
  // by unplugging the NTCs). Two sensors, three values each:
  //   right tank: 05-06 measured, 07-08 corrected (always a bit higher), 09-0A derived
  //   left tank:  2A-2B measured, 2C-2D corrected,                        0B-0C derived
  // An unplugged NTC reads 0x00D6 (0.84) / 0 and sets error register 01 (left 50, right 05).
  uint8_t t05[8] = {0};   // 05..0C
  uint8_t t28[8] = {0};   // 28..2F
  bool tOk = false;
} pic;

static bool master = false;
static volatile bool ntpSynced = false;  // set by the SNTP callback

// Writes are refused in read-only mode and, unless the user allowed it, while the controller
// is not on the tested list (or its id is not known yet).
static bool readOnly() { return cfgRo || (!pic.tested && !cfgUntestedOk); }

// Heating element running time, served as pwc_t (total) and pwc_u (since the last reset) like
// the original module, which counts it itself: the controller has no such register. The Tesy
// integration turns the seconds into kWh with the element powers from parNF. Kept in NVS.
static HeatCounter heatTotal, heatSince;
static uint32_t heatLastMs = 0, heatSavedAt = 0;
static bool heatDirty = false;

static void heatSave() {
  if (!heatDirty) return;
  uint32_t b[4] = {heatTotal.sec[0], heatTotal.sec[1], heatSince.sec[0], heatSince.sec[1]};
  prefs.putBytes("heat", b, sizeof(b));
  heatDirty = false;
  heatSavedAt = millis();
}

static void heatLoad() {
  uint32_t b[4] = {0, 0, 0, 0};
  if (prefs.getBytes("heat", b, sizeof(b)) != sizeof(b)) return;
  heatTotal.sec[0] = b[0];
  heatTotal.sec[1] = b[1];
  heatSince.sec[0] = b[2];
  heatSince.sec[1] = b[3];
}

// tank temperature (index into Pic::t05 / t28), NAN if unknown or the NTC is unplugged
static float tankTemp(const uint8_t *b, int off) {
  if (!pic.tOk) return NAN;
  return decodeTemp(b[off], b[off + 1]);
}
static float tankL() { return tankTemp(pic.t28, 2); }     // 2A-2B
static float tankLtop() { return tankTemp(pic.t28, 4); }  // 2C-2D
static float tankLaux() { return tankTemp(pic.t05, 6); }  // 0B-0C
static float tankR() { return tankTemp(pic.t05, 0); }     // 05-06
static float tankRtop() { return tankTemp(pic.t05, 2); }  // 07-08
static float tankRaux() { return tankTemp(pic.t05, 4); }  // 09-0A
static String fmt1(float v) { return isnan(v) ? String("") : String(v, 1); }
static uint32_t okCount = 0, errCount = 0, consecErr = 0;

// ---------------------------------------------------------------- I2C transactions
// Every transaction is built like the original module's (repeated STARTs, read-back).
static esp_err_t run(i2c_cmd_handle_t c, const char *what) {
  i2c_master_stop(c);
  // generous: the PIC stretches SCL while it stores a written setting (EEPROM)
  esp_err_t e = i2c_master_cmd_begin(PORT, c, pdMS_TO_TICKS(250));
  i2c_cmd_link_delete(c);
  if (e == ESP_OK) {
    okCount++;
    consecErr = 0;
    pic.online = true;
  } else {
    errCount++;
    if (++consecErr >= 5) pic.online = false;
    if (logI2c || consecErr == 1) out("# i2c %s failed: %s\n", what, esp_err_to_name(e));
  }
  return e;
}

static void addrW(i2c_cmd_handle_t c) { i2c_master_start(c); i2c_master_write_byte(c, PIC << 1, true); }
static void addrR(i2c_cmd_handle_t c) { i2c_master_start(c); i2c_master_write_byte(c, (PIC << 1) | 1, true); }

// S 05W reg Sr 05R d0..dn-1 NACK P
static bool readReg(uint8_t reg, uint8_t *buf, size_t n) {
  if (!master) return false;
  i2c_cmd_handle_t c = i2c_cmd_link_create();
  addrW(c);
  i2c_master_write_byte(c, reg, true);
  addrR(c);
  i2c_master_read(c, buf, n, I2C_MASTER_LAST_NACK);
  char what[16];
  snprintf(what, sizeof(what), "read %02X", reg);
  bool ok = run(c, what) == ESP_OK;
  if (ok && logI2c) {
    out("# rd %02X:", reg);
    for (size_t i = 0; i < n; i++) out(" %02X", buf[i]);
    out("\n");
  }
  return ok;
}

// single: S 05W reg val Sr 05W reg Sr 05R val' NACK P
// block:  S 05W reg len d.. Sr 05W reg Sr 05R d'.. NACK P   (registers 0x90..0xA5)
static bool writeReg(uint8_t reg, const uint8_t *data, size_t n, bool block, uint8_t *back) {
  if (!master) return false;
  if (readOnly()) {
    out("# write %02X blocked: %s\n", reg, cfgRo ? "read-only mode" : "untested controller");
    return false;
  }
  i2c_cmd_handle_t c = i2c_cmd_link_create();
  addrW(c);
  i2c_master_write_byte(c, reg, true);
  if (block) i2c_master_write_byte(c, (uint8_t)n, true);
  i2c_master_write(c, data, n, true);
  addrW(c);
  i2c_master_write_byte(c, reg, true);
  addrR(c);
  i2c_master_read(c, back, n, I2C_MASTER_LAST_NACK);
  char what[16];
  snprintf(what, sizeof(what), "write %02X", reg);
  bool ok = run(c, what) == ESP_OK;
  out("# wr %02X:", reg);
  for (size_t i = 0; i < n; i++) out(" %02X", data[i]);
  out(" -> back");
  for (size_t i = 0; i < n && ok; i++) out(" %02X", back[i]);
  out(ok ? "\n" : " (failed)\n");
  return ok;
}

// S 05W 00 20 Sr 05W 17 mm hh DD wd MM YY Sr 05W 16 ss Sr 05W 2F Sr 05R x NACK P
// The PIC zeroes its seconds when the minutes are written, so - like the original
// module - this is called at hh:mm:59.5 with the time of the next full minute.
static bool setClock(time_t when) {
  struct tm t;
  if (!master || readOnly() || when < 1700000000) return false;
  localtime_r(&when, &t);
  uint8_t wd = (t.tm_wday + 1) % 7;  // tm: Sunday=0; PIC: Saturday=0
  uint8_t d[6] = {(uint8_t)t.tm_min, (uint8_t)t.tm_hour, (uint8_t)t.tm_mday, wd,
                  (uint8_t)(t.tm_mon + 1), (uint8_t)(t.tm_year - 100)};
  uint8_t x = 0;
  i2c_cmd_handle_t c = i2c_cmd_link_create();
  addrW(c); i2c_master_write_byte(c, 0x00, true); i2c_master_write_byte(c, 0x20, true);
  addrW(c); i2c_master_write_byte(c, 0x17, true); i2c_master_write(c, d, 6, true);
  addrW(c); i2c_master_write_byte(c, 0x16, true); i2c_master_write_byte(c, (uint8_t)t.tm_sec, true);
  addrW(c); i2c_master_write_byte(c, 0x2F, true);
  addrR(c); i2c_master_read(c, &x, 1, I2C_MASTER_LAST_NACK);
  bool ok = run(c, "set clock") == ESP_OK;
  out("# clock set to %04d-%02d-%02d %02d:%02d:%02d wd=%d: %s\n", t.tm_year + 1900, t.tm_mon + 1,
      t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, wd, ok ? "ok" : "FAILED");
  return ok;
}

// ---------------------------------------------------------------- polling
// Factory reset on the panel (On/Off 10 s in standby) clears bit2 of register 00. The
// original module acknowledges with 00=04 and opens its pairing access point; we
// acknowledge the same way and open the setup access point for 10 minutes.
static void openSetupAp(uint32_t minutes);
static uint32_t resetSeen = 0;
static void checkResetFlag() {
  if (!master || !pic.regsOk || (pic.r00 & 0x04)) return;
  if (readOnly()) {
    if (!resetSeen) {
      out("# PIC reports a factory reset (00=%02X); read-only: not acknowledged\n", pic.r00);
      openSetupAp(10);
    }
    resetSeen = millis() | 1;
    return;
  }
  out("# PIC reports a factory reset (00=%02X): acknowledging with 00=04\n", pic.r00);
  uint8_t v = 0x04, back = 0;
  if (writeReg(0x00, &v, 1, false, &back)) pic.r00 = back;
  resetSeen = millis() | 1;
  openSetupAp(10);
}

static void pollRegs() {
  struct { uint8_t reg; uint8_t *dst; } list[] = {
      {0x2F, &pic.r2F}, {0x00, &pic.r00}, {0x01, &pic.r01}, {0x02, &pic.r02}, {0x1F, &pic.r1F},
      {0x03, &pic.r03}, {0x04, &pic.r04}, {0x29, &pic.r29}, {0x2E, &pic.r2E}};
  bool all = true;
  for (auto &e : list) {
    uint8_t v;
    if (readReg(e.reg, &v, 1)) *e.dst = v; else all = false;
    delayMicroseconds(1500);
  }
  if (all) pic.regsOk = true;
  uint32_t now = millis();
  if (all && heatLastMs && now - heatLastMs < 10000) {  // no counting across bus outages
    heatTick(heatTotal, pic.r04, now - heatLastMs);
    heatTick(heatSince, pic.r04, now - heatLastMs);
    if (pic.r04 & (HEAT_BIT[0] | HEAT_BIT[1])) heatDirty = true;
  }
  heatLastMs = all ? now : 0;
  if (heatDirty && now - heatSavedAt > 600000UL) heatSave();  // every 10 min while heating
  checkResetFlag();
}

static void readId() {
  pic.idOk = readReg(0x80, pic.id, 3);
  pic.tested = pic.idOk && controllerSupported(pic.id);
  if (pic.idOk && !pic.tested && !cfgUntestedOk)
    out("# untested controller id %02X%02X: read-only (writes can be allowed on the status page)\n",
        pic.id[0], pic.id[1]);
}
static void readClock() { pic.clkOk = readReg(0x16, pic.clk, 7); }
static void readVac() { pic.vacOk = readReg(0x90, pic.vac, 6); }
static void readParNF() { pic.parOk = readReg(0xA6, pic.parNF, 32); }
static void readPrg(int i) { pic.prgOk[i] = readReg(0x91 + i, pic.prg[i], 24); }

static bool clockSetOnce = false;
static uint32_t lastPoll = 0, lastPrg = 0, lastSlow = 0, lastClockSet = 0;
static int prgNext = 0;

static void startupSequence() {  // as the original module after power-on
  uint8_t tmp[2];
  readReg(0x80, tmp, 2);
  readId();
  pollRegs();
  readClock();
  readVac();
  readParNF();
  for (int i = 0; i < 21; i++) { readPrg(i); delay(2); feedLoopWDT(); }
  out("# PIC %s: id=%02X%02X hsw=%02X%02X%02X\n", pic.online ? "online" : "NOT responding", pic.id[0],
      pic.id[1], pic.id[0], pic.id[1], pic.id[2]);
  lastPoll = lastPrg = lastSlow = millis();
}

static void serviceBus() {
  if (!master) return;
  uint32_t now = millis();
  if (!pic.online && now - lastPoll < 5000) return;  // PIC silent: retry slowly
  if (now - lastPoll >= 1000) {
    lastPoll = now;
    if (!pic.idOk) readId();
    pollRegs();
  }
  if (now - lastPrg >= 2000) {  // one program block every 2 s (all within ~42 s)
    lastPrg = now;
    readPrg(prgNext);
    prgNext = (prgNext + 1) % 21;
  }
  static uint32_t lastTemp = 0;
  if (now - lastTemp >= 10000) {
    lastTemp = now;
    pic.tOk = readReg(0x05, pic.t05, 8) && readReg(0x28, pic.t28, 8);
  }
  if (now - lastSlow >= 60000) {
    lastSlow = now;
    readClock();
    readVac();
    if (!pic.parOk) readParNF();
  }
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  bool due = !clockSetOnce || now - lastClockSet >= 3600000UL;
  // only after an NTP sync in this boot: after a software reset the RTC keeps running,
  // and a clock set before that would use whatever time/zone happens to be there
  if (due && ntpSynced && pic.online && tv.tv_sec > 1700000000 && tv.tv_sec % 60 == 59 && tv.tv_usec >= 500000) {
    if (setClock(tv.tv_sec + 1)) clockSetOnce = true;
    lastClockSet = now;
    lastSlow = now - 58000;  // read the PIC clock back ~2 s later
  }
}

// ---------------------------------------------------------------- master on/off
static uint32_t countBusEdges(uint32_t ms) {
  const uint32_t m = (1u << PIN_SDA) | (1u << PIN_SCL);
  uint32_t edges = 0, prev = GPIO.in.val & m, t0 = millis(), lastYield = t0;
  while (millis() - t0 < ms) {
    uint32_t v = GPIO.in.val & m;
    if (v != prev) { edges++; prev = v; }
    if (millis() - lastYield >= 20) { delay(1); lastYield = millis(); }
  }
  return edges;
}

static void masterOff(const char *why) {
  if (master) {
    i2c_driver_delete(PORT);
    master = false;
  }
  pinMode(PIN_SDA, INPUT);
  pinMode(PIN_SCL, INPUT);
  pic.online = false;
  out("# master OFF (%s)\n", why);
}

static bool masterOn() {
  if (master) return true;
  // weak pull-ups during the bus check: without the original module (its pull-ups) the
  // lines would float and noise would look like another master
  pinMode(PIN_SDA, INPUT_PULLUP);
  pinMode(PIN_SCL, INPUT_PULLUP);
  int sda = digitalRead(PIN_SDA), scl = digitalRead(PIN_SCL);
  feedLoopWDT();
  uint32_t edges = countBusEdges(3000);
  feedLoopWDT();
  out("# bus check: SDA=%d SCL=%d idle levels, %u edges in 3 s\n", sda, scl, (unsigned)edges);
  if (edges > 0) {
    masterOff("another master is active on the bus");
    return false;
  }
  if (!sda || !scl) out("# warning: a line idles LOW (missing pull-up?) - trying anyway\n");
  i2c_config_t cfg = {};
  cfg.mode = I2C_MODE_MASTER;
  cfg.sda_io_num = PIN_SDA;
  cfg.scl_io_num = PIN_SCL;
  cfg.sda_pullup_en = true;  // weak internal pull-ups, in parallel with the board's
  cfg.scl_pullup_en = true;
  cfg.master.clk_speed = I2C_HZ;
  cfg.clk_flags = 0;
  esp_err_t e = i2c_param_config(PORT, &cfg);
  if (e == ESP_OK) e = i2c_driver_install(PORT, I2C_MODE_MASTER, 0, 0, 0);
  if (e != ESP_OK) {
    out("# i2c driver init failed: %s\n", esp_err_to_name(e));
    masterOff("driver error");
    return false;
  }
  // Hardware bus timeout: C3 register value n = 2^n I2C source clock cycles (40 MHz):
  // 22 -> ~105 ms, so clock stretching by the PIC during writes does not abort.
  esp_err_t te = i2c_set_timeout(PORT, 22);
  if (te != ESP_OK) out("# i2c_set_timeout failed: %s\n", esp_err_to_name(te));
  master = true;
  consecErr = 0;
  clockSetOnce = false;
  out("# master ON (SDA=GPIO%d SCL=GPIO%d %u Hz)\n", PIN_SDA, PIN_SCL, (unsigned)I2C_HZ);
  startupSequence();
  return true;
}

// Read-only diagnostics for an unknown heater: which addresses answer, register dump.
static String scanResult, dumpResult;
static void i2cScan() {
  if (!master) { scanResult = "master is off - start the test first"; return; }
  scanResult = "";
  int found = 0;
  for (uint8_t a = 0x03; a <= 0x77; a++) {
    i2c_cmd_handle_t c = i2c_cmd_link_create();
    i2c_master_start(c);
    i2c_master_write_byte(c, a << 1, true);  // address only, then STOP: writes no data
    i2c_master_stop(c);
    esp_err_t e = i2c_master_cmd_begin(PORT, c, pdMS_TO_TICKS(30));
    i2c_cmd_link_delete(c);
    if (e == ESP_OK) {
      char b[8];
      snprintf(b, sizeof(b), "0x%02X ", a);
      scanResult += b;
      found++;
    }
    delay(2);
    feedLoopWDT();
  }
  if (!found) scanResult = "no device answered (bus not connected, or no pull-ups / power?)";
  out("# i2c scan: %s\n", scanResult.c_str());
}

static void dumpRegs() {
  if (!master) { dumpResult = "master is off - start the test first"; return; }
  dumpResult = "";
  char b[48];
  for (int r = 0; r <= 0x2F; r++) {
    uint8_t v;
    if (r % 8 == 0) { snprintf(b, sizeof(b), "%s%02X:", r ? "\n" : "", r); dumpResult += b; }
    if (readReg(r, &v, 1)) snprintf(b, sizeof(b), " %02X", v); else snprintf(b, sizeof(b), " --");
    dumpResult += b;
    delayMicroseconds(1500);
    feedLoopWDT();
  }
  uint8_t id[3];
  if (readReg(0x80, id, 3)) snprintf(b, sizeof(b), "\n80: %02X %02X %02X", id[0], id[1], id[2]);
  else snprintf(b, sizeof(b), "\n80: -- -- --");
  dumpResult += b;
  out("# register dump (PIC 0x%02X):\n%s\n", PIC, dumpResult.c_str());
}

// ---------------------------------------------------------------- HTTP API
// tesy-esp32-XXXX: last two bytes of the Wi-Fi MAC (readable before Wi-Fi starts)
static String hostName() {
  uint8_t m[6];
  esp_read_mac(m, ESP_MAC_WIFI_STA);
  char b[20];
  snprintf(b, sizeof(b), "tesy-esp32-%02X%02X", m[4], m[5]);
  return b;
}

static String macStr() {
  String m = WiFi.macAddress();
  m.replace(":", "");
  m.toUpperCase();
  return m;
}

static String hex(const uint8_t *b, size_t n) {
  static const char *H = "0123456789ABCDEF";
  String s;
  s.reserve(n * 2);
  for (size_t i = 0; i < n; i++) { s += H[b[i] >> 4]; s += H[b[i] & 15]; }
  return s;
}

static const char *DAYS[7] = {"MO", "TU", "WE", "TH", "FR", "SA", "SU"};
// API day -> PIC block order SA SU MO TU WE TH FR
static int dayIdx(const String &d) { return dayIndex(d.c_str()); }

static String fmtTime(const struct tm &t) {
  char b[24];
  strftime(b, sizeof(b), "%Y-%m-%d %H:%M:%S", &t);
  return b;
}

// Current value of an API field, or "" if unknown.
static String field(const String &n) {
  uint8_t c3 = pic.r03;
  if (n == "wsw") return FW;
  if (n == "prfl") return "X";
  if (n == "id") return pic.online && pic.idOk ? hex(pic.id, 2) : "none";
  if (n == "hsw") return pic.idOk ? hex(pic.id, 3) : "";
  if (n == "tmpMX") return String(pic.r2F);
  if (n == "reset") return pic.regsOk && !(pic.r00 & 0x04) ? "0" : "1";
  if (n == "err") return hex(&pic.r01, 1);
  if (n == "tmpT") return String(pic.r02);
  if (n == "tmpR") return String(pic.r1F);
  if (n == "mode") return String(c3 & 7);
  if (n == "lck") return String((c3 >> 4) & 1);
  if (n == "bst") return String((c3 >> 5) & 1);
  if (n == "vac") return String((c3 >> 6) & 1);
  if (n == "pwr") return String((c3 & 0x80) ? 0 : 1);
  if (n == "ht") return String(pic.r04 & 1);
  if (n == "psn") return "0";
  if (n == "tmpC") return String(pic.r29);
  if (n == "cdt") return String(pic.r2E);
  if (n == "PICTime") {
    if (!pic.clkOk) return "";
    char b[24];
    snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d:%02d", 2000 + pic.clk[6], pic.clk[5], pic.clk[3],
             pic.clk[2], pic.clk[1], pic.clk[0]);
    return b;
  }
  if (n == "prgVac") return pic.vacOk ? hex(pic.vac, 6) : "";
  if (n == "parNF") return pic.parOk ? hex(pic.parNF, 32) : "";
  if (n.length() == 7 && n.startsWith("prgP") && n[4] >= '1' && n[4] <= '3') {
    int d = dayIdx(n.substring(5));
    if (d < 0) return "";
    int i = (n[4] - '1') * 7 + d;
    return pic.prgOk[i] ? hex(pic.prg[i], 24) : "";
  }
  if (n == "wIP") return WiFi.localIP().toString();
  if (n == "wSSID") return WiFi.SSID();
  if (n == "tz") return cfgTz;
  struct tm t;
  bool tOk = getLocalTime(&t, 0) && t.tm_year >= 124;
  if (n == "date") return tOk ? fmtTime(t) : "";
  if (n == "wtstp") return tOk ? String((uint32_t)time(nullptr)) : "0";
  if (n == "wup") return String(millis() / 1000);
  if (n == "wdBm") return String(WiFi.RSSI());
  if (n == "MAC") return macStr();
  if (n == "pwc_t") {
    char b[24];
    pwcPair(heatTotal.sec[0], heatTotal.sec[1], b, sizeof(b));
    return b;
  }
  if (n == "pwc_u") {  // a JSON object, as the original module sends it (see jsonAdd)
    char u[24], d[24] = "";
    pwcPair(heatSince.sec[0], heatSince.sec[1], u, sizeof(u));
    time_t hour = time(nullptr);
    if (hour < 1700000000) hour = 0;
    hour -= hour % 3600;  // the original reports the last full hour, in UTC
    struct tm g;
    if (hour) strftime(d, sizeof(d), "%Y-%m-%d %H:%M:%S", gmtime_r(&hour, &g));
    return String("{\"date\":\"") + d + "\",\"timestamp\":\"" + String((uint32_t)hour) +
           "\",\"utc\":\"" + u + "\"}";
  }
  if (n == "tankL") return fmt1(tankL());
  if (n == "tankLtop") return fmt1(tankLtop());
  if (n == "tankLaux") return fmt1(tankLaux());
  if (n == "tankR") return fmt1(tankR());
  if (n == "tankRtop") return fmt1(tankRtop());
  if (n == "tankRaux") return fmt1(tankRaux());
  if (n == "c3regs") {
    char b[64];
    snprintf(b, sizeof(b), "00=%02X 01=%02X 2F=%02X 04=%02X i2c_ok=%u err=%u", pic.r00, pic.r01,
             pic.r2F, pic.r04, (unsigned)okCount, (unsigned)errCount);
    return b;
  }
  return "";
}

static void jsonAdd(String &j, const char *k, const String &v) {
  if (j.length() > 1) j += ',';
  if (!strcmp(k, "pwc_u")) {  // the only object value; built from numbers only
    j += "\"pwc_u\":";
    j += v;
    return;
  }
  std::string e;
  jsonEscapeTo(v.c_str(), e);
  j += '"'; j += k; j += "\":\""; j += e.c_str(); j += '"';
}

static bool hexToBytes(const String &s, uint8_t *b, size_t n) { return hexToBytes(s.c_str(), b, n); }

static void applyTz() {
  setenv("TZ", cfgTz.c_str(), 1);
  tzset();
}

// Executes a set. Returns false if the name/value is not supported or the PIC failed.
static bool apiSet(const String &n, const String &v) {
  if (n == "tz") {
    if (v.length() < 3 || v.length() > 60) return false;
    cfgTz = v;
    prefs.putString("tz", cfgTz);
    applyTz();
    clockSetOnce = false;  // re-set the PIC clock in the new zone
    return true;
  }
  if (n == "pwc_u") {  // reset of the resettable counter (the integration sends set=0)
    if (v != "0") return false;
    heatSince = HeatCounter();
    heatDirty = true;
    heatSave();
    out("# energy counter since reset cleared\n");
    return true;
  }
  if (!master || !pic.online || readOnly()) return false;
  long x = v.toInt();
  bool num = v.length() > 0 && (isDigit(v[0]));
  uint8_t back[24];
  // Single-register write; if the transaction reports an error, read the register back:
  // the PIC may have stored the value anyway (seen once: timeout, yet applied).
  auto write1 = [&](uint8_t reg, uint8_t val, uint8_t &result) {
    if (writeReg(reg, &val, 1, false, back)) { result = back[0]; return true; }
    delay(20);
    uint8_t now;
    if (readReg(reg, &now, 1) && now == val) {
      out("# write %02X reported an error but the PIC holds %02X: ok\n", reg, now);
      result = now;
      return true;
    }
    return false;
  };
  auto setCtl = [&](uint8_t mask, uint8_t bits) {
    uint8_t cur;
    if (!readReg(0x03, &cur, 1)) return false;
    return write1(0x03, (cur & ~mask) | bits, pic.r03);
  };
  if (n == "pwr" && num && (x == 0 || x == 1)) return setCtl(0x80, x ? 0 : 0x80);
  if (n == "mode" && num && x >= 0 && x <= 6) return setCtl(0x07, (uint8_t)x);
  if (n == "bst" && num && (x == 0 || x == 1)) return setCtl(0x20, x ? 0x20 : 0);
  if (n == "lck" && num && (x == 0 || x == 1)) return setCtl(0x10, x ? 0x10 : 0);
  if (n == "vac" && num && (x == 0 || x == 1)) return setCtl(0x40, x ? 0x40 : 0);
  // showers 0..tmpMX (homeassistant-tesy model 2002: min 0; the EC heater has max 2)
  if (n == "tmpT" && num && x >= 0 && x <= (pic.r2F ? pic.r2F : 4)) {
    return write1(0x02, (uint8_t)x, pic.r02);
  }
  if (n == "prgVac") {
    uint8_t d[6];
    if (!hexToBytes(v, d, 6) || !writeReg(0x90, d, 6, true, back)) return false;
    memcpy(pic.vac, back, 6);
    pic.vacOk = true;
    return true;
  }
  if (n.length() == 7 && n.startsWith("prgP") && n[4] >= '1' && n[4] <= '3') {
    int d = dayIdx(n.substring(5));
    uint8_t b[24];
    if (d < 0 || !hexToBytes(v, b, 24)) return false;
    int i = (n[4] - '1') * 7 + d;
    if (!writeReg(0x91 + i, b, 24, true, back)) return false;
    memcpy(pic.prg[i], back, 24);
    pic.prgOk[i] = true;
    return true;
  }
  return false;
}

static const char *ALL_KEYS[] = {"wsw", "prfl", "id", "hsw", "tmpMX", "reset", "err", "tmpT", "tmpR",
                                 "mode", "lck", "bst", "vac", "pwr", "ht", "psn", "tmpC", "cdt",
                                 "PICTime", "prgVac", "parNF"};
static const char *TAIL_KEYS[] = {"wIP", "wSSID", "date", "wtstp", "wup", "wdBm", "tz", "tankL", "tankLtop",
                                  "tankLaux", "tankR", "tankRtop", "tankRaux", "pwc_t", "pwc_u", "c3regs",
                                  "MAC"};

static void handleApi() {
  String name = http.arg("name");
  String j = "{";
  bool ok = true;
  if (name == "_all") {
    for (auto k : ALL_KEYS) jsonAdd(j, k, field(k));
    for (int p = 1; p <= 3; p++)
      for (auto d : DAYS) {
        char k[8];
        snprintf(k, sizeof(k), "prgP%d%s", p, d);
        jsonAdd(j, k, field(k));
      }
    for (auto k : TAIL_KEYS) jsonAdd(j, k, field(k));
  } else {
    if (http.hasArg("set")) {
      String v = http.arg("set");
      ok = apiSet(name, v);
      out("# api set %s=%s: %s\n", name.c_str(), v.c_str(), ok ? "OK" : "Error");
    }
    String v = field(name);
    if (ok && v.length()) jsonAdd(j, name.c_str(), v); else ok = false;
    jsonAdd(j, "MAC", macStr());
  }
  jsonAdd(j, "api", ok ? "OK" : "Error");
  j += '}';
  http.sendHeader("Access-Control-Allow-Origin", "*");
  http.sendHeader("Access-Control-Allow-Private-Network", "true");
  http.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  http.sendHeader("Pragma", "no-cache");
  http.sendHeader("Expires", "-1");
  http.sendHeader("Connection", "close");
  http.send(200, "application/json", j);
}

// ---------------------------------------------------------------- console
static void printStatus() {
  out("# %s %s ip=%s rssi=%d uptime=%lus master=%d auto=%d ro=%d tz=%s\n", host.c_str(), FW,
      WiFi.localIP().toString().c_str(), WiFi.RSSI(), millis() / 1000, master, cfgAuto,
      cfgRo, cfgTz.c_str());
  out("# PIC online=%d id=%s i2c ok=%u err=%u | 03=%02X 02=%02X 04=%02X 1F=%02X 29=%02X 2E=%02X 00=%02X "
      "01=%02X 2F=%02X | PICTime=%s date=%s\n",
      pic.online, field("id").c_str(), (unsigned)okCount, (unsigned)errCount, pic.r03, pic.r02, pic.r04,
      pic.r1F, pic.r29, pic.r2E, pic.r00, pic.r01, pic.r2F, field("PICTime").c_str(), field("date").c_str());
}

static void printHelp() {
  out("# commands: status | master on|off | auto on|off | ro on|off | log on|off\n"
      "#           r <reg hex> [n] | w <reg hex> <val hex> | scan | dump | clock | reboot\n"
      "#           pwc <s1> <s2> (set the total heating seconds, e.g. from an original module)\n");
}

static bool onOff(const String &a, bool &v) {
  if (a == "on") v = true;
  else if (a == "off") v = false;
  else { out("# usage: <command> on|off\n"); return false; }
  return true;
}

static void command(String line) {
  line.trim();
  if (!line.length()) return;
  out(">>> %s\n", line.c_str());
  int sp = line.indexOf(' ');
  String cmd = sp < 0 ? line : line.substring(0, sp);
  String arg = sp < 0 ? "" : line.substring(sp + 1);
  arg.trim();
  if (cmd == "status") printStatus();
  else if (cmd == "help") printHelp();
  else if (cmd == "master") {
    bool on;
    if (onOff(arg, on)) { if (on) masterOn(); else masterOff("command"); }
  }
  else if (cmd == "auto") { if (onOff(arg, cfgAuto)) { prefs.putBool("auto", cfgAuto); out("# auto=%d\n", cfgAuto); } }
  else if (cmd == "log") { if (onOff(arg, logI2c)) out("# log=%d\n", logI2c); }
  else if (cmd == "ro") { if (onOff(arg, cfgRo)) { prefs.putBool("ro", cfgRo); out("# read-only=%d\n", cfgRo); } }
  else if (cmd == "scan") i2cScan();
  else if (cmd == "dump") dumpRegs();
  else if (cmd == "r") {
    int sp2 = arg.indexOf(' ');
    uint8_t reg = strtol(arg.c_str(), nullptr, 16);
    int n = sp2 < 0 ? 1 : constrain(arg.substring(sp2 + 1).toInt(), 1, 32);
    uint8_t b[32];
    if (readReg(reg, b, n)) out("# %02X = %s\n", reg, hex(b, n).c_str());
    else out("# read failed (master=%d)\n", master);
  }
  else if (cmd == "w") {
    int sp2 = arg.indexOf(' ');
    if (sp2 < 0) { out("# usage: w <reg> <val>\n"); return; }
    uint8_t reg = strtol(arg.c_str(), nullptr, 16);
    uint8_t v = strtol(arg.substring(sp2 + 1).c_str(), nullptr, 16), back;
    writeReg(reg, &v, 1, false, &back);
  }
  else if (cmd == "pwc") {  // carry over the total from an original module (its pwc_t "a;b")
    char *end;
    unsigned long a = strtoul(arg.c_str(), &end, 10), b = 0;
    bool ok = end != arg.c_str() && (*end == ' ' || *end == ';');
    if (ok) {
      const char *p = end + 1;
      b = strtoul(p, &end, 10);
      ok = end != p && !*end;
    }
    if (!ok) { out("# usage: pwc <seconds element 1> <seconds element 2>\n"); return; }
    heatTotal.sec[0] = a;
    heatTotal.sec[1] = b;
    heatDirty = true;
    heatSave();
    out("# pwc_t set to %lu;%lu\n", a, b);
  }
  else if (cmd == "clock") { clockSetOnce = false; out("# PIC clock will be set at the next hh:mm:59.5\n"); }
  else if (cmd == "reboot") { heatSave(); masterOff("reboot"); delay(200); ESP.restart(); }
  else out("# unknown command\n");
}

static void readConsole() {
  static String sbuf, tbuf;
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == '\n' || ch == '\r') { command(sbuf); sbuf = ""; } else if (sbuf.length() < 120) sbuf += ch;
  }
  if (client && client.connected()) {
    while (client.available()) {
      char ch = client.read();
      if (ch == '\n' || ch == '\r') { command(tbuf); tbuf = ""; } else if (tbuf.length() < 120) tbuf += ch;
    }
  }
  WiFiClient c = telnet.available();
  if (c) {
    if (client) client.stop();
    client = c;
    client.setNoDelay(true);
    out("# client connected\n");
    printStatus();
    printHelp();
  }
}

// ---------------------------------------------------------------- network
// ESP32-C3-Zero / Super Mini have poor antenna matching: depending on the board and
// the distance to the router, joining works only at some TX powers (HomeSpan #780,
// sigmdel.ca Super Mini tests), so the attempts walk down a ladder of powers. Each
// attempt first scans and aims at the strongest access point (channel + BSSID).
static DNSServer dns;
static bool httpUp = false;
static bool apOn = false;
static uint32_t apHoldFrom = 0, apHoldMs = 0;  // keep the access point open (setup, reset)
static uint32_t wifiLostAt = 0, lastJoinTry = 0;
static bool joinRequested = false;

static const wifi_power_t TXP[] = {WIFI_POWER_19_5dBm, WIFI_POWER_15dBm, WIFI_POWER_11dBm,
                                   WIFI_POWER_8_5dBm};
static const size_t N_TXP = sizeof(TXP) / sizeof(TXP[0]);
static size_t txpIdx = 0;
static wifi_power_t joinedPower = WIFI_POWER_19_5dBm;
static volatile uint8_t wifiLastReason = 0;
static volatile uint32_t wifiDiscCount = 0;
static volatile bool wifiReasonNew = false;
static int scanRssi = 0, scanChannel = 0;
static bool scanFoundHome = false, scanDone = false;
static uint32_t joinAttempts = 0;
// for the setup page: every joinHome() call gets a number; its result stays until the next one
static uint32_t joinSeq = 0, scanCount = 0;
static bool joinBusy = false;
static int joinState = 0;  // 0 none, 1 connected, 2 network not heard, 3 failed
static String bootHistory;

struct Net { String ssid; int rssi; int ch; bool open; };
static Net nets[24];
static int nNets = 0;

static const char *reasonName(uint8_t r) {
  switch (r) {
    case 0: return "-";
    case 2: return "AUTH_EXPIRE (router did not answer)";
    case 4: return "ASSOC_EXPIRE";
    case 8: return "ASSOC_LEAVE";
    case 15: return "4WAY_HANDSHAKE_TIMEOUT (password?)";
    case 200: return "BEACON_TIMEOUT (signal lost)";
    case 201: return "NO_AP_FOUND (network not heard)";
    case 202: return "AUTH_FAIL (password?)";
    case 203: return "ASSOC_FAIL";
    case 204: return "HANDSHAKE_TIMEOUT (weak signal / password)";
    case 205: return "CONNECTION_FAIL";
    default: return "?";
  }
}

static bool apHeld() { return apHoldMs && millis() - apHoldFrom < apHoldMs; }

static void startAp() {
  if (apOn) return;
  int ch = scanChannel > 0 ? scanChannel : 1;  // the router's channel: no channel hopping
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(host.c_str(), TESY_PASSWORD, ch);
  dns.start(53, "*", WiFi.softAPIP());  // captive portal: phones open the page by themselves
  apOn = true;
  out("# access point '%s' on (password '%s', http://%s, channel %d)\n", host.c_str(), shownPassword(),
      WiFi.softAPIP().toString().c_str(), ch);
}

static void stopAp() {
  if (!apOn) return;
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  apOn = false;
  out("# access point off (home Wi-Fi connected)\n");
}

static void openSetupAp(uint32_t minutes) {
  apHoldFrom = millis();
  apHoldMs = minutes * 60000UL;
  startAp();
}

// Scan; remember all networks (for the setup page) and the strongest home AP. ~2-4 s.
static bool scanHome(uint8_t *bssid) {
  disableLoopWDT();
  int n = WiFi.scanNetworks();
  enableLoopWDT();
  nNets = 0;
  int best = -1;
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    if (cfgSsid.length() && s == cfgSsid && (best < 0 || WiFi.RSSI(i) > WiFi.RSSI(best))) best = i;
    if (!s.length()) continue;
    int k = 0;
    while (k < nNets && nets[k].ssid != s) k++;
    if (k < nNets) {
      if (WiFi.RSSI(i) > nets[k].rssi) { nets[k].rssi = WiFi.RSSI(i); nets[k].ch = WiFi.channel(i); }
    } else if (nNets < 24) {
      nets[nNets++] = {s, WiFi.RSSI(i), WiFi.channel(i), WiFi.encryptionType(i) == WIFI_AUTH_OPEN};
    }
  }
  for (int a = 0; a < nNets; a++)  // strongest first
    for (int b = a + 1; b < nNets; b++)
      if (nets[b].rssi > nets[a].rssi) std::swap(nets[a], nets[b]);
  scanDone = true;
  scanCount++;
  scanFoundHome = best >= 0;
  if (scanFoundHome) {
    scanRssi = WiFi.RSSI(best);
    scanChannel = WiFi.channel(best);
    memcpy(bssid, WiFi.BSSID(best), 6);
  }
  out("# Wi-Fi scan: %d networks, '%s' %s (rssi %d, channel %d)\n", n, cfgSsid.c_str(),
      scanFoundHome ? "found" : "NOT FOUND", scanFoundHome ? scanRssi : 0, scanFoundHome ? scanChannel : 0);
  WiFi.scanDelete();
  return scanFoundHome;
}

static void ledService();

// One join attempt at the next TX power of the ladder. Keeps the bus, the web page and
// the LED serviced while it waits. Returns 1 connected, 2 network not heard, 3 failed.
static int joinOnce(uint32_t timeoutMs) {
  uint8_t bssid[6];
  WiFi.disconnect(false);
  delay(100);
  bool found = scanHome(bssid);
  if (!found) {
    // Not in range: do not even try. A station that keeps connecting to a missing
    // network scans all channels non-stop, and the own access point then hardly sends
    // beacons - phones do not see the setup access point.
    static int notFoundSaves = 0;
    out("# Wi-Fi: '%s' not in range, not trying to join\n", cfgSsid.c_str());
    if (notFoundSaves++ < 10) saveLog();
    return 2;
  }
  wifi_power_t p = TXP[txpIdx];
  txpIdx = (txpIdx + 1) % N_TXP;
  joinAttempts++;
  out("# Wi-Fi: join attempt %u to '%s' at %.1f dBm\n", (unsigned)joinAttempts, cfgSsid.c_str(), p / 4.0);
  WiFi.begin(cfgSsid.c_str(), cfgPass.c_str(), scanChannel, bssid);
  WiFi.setTxPower(p);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < timeoutMs) {
    delay(5);
    serviceBus();
    if (httpUp) http.handleClient();
    if (apOn) dns.processNextRequest();
    ledService();
    feedLoopWDT();
  }
  if (WiFi.status() != WL_CONNECTED) {
    WiFi.disconnect(false);  // stop the station's own retries until the next attempt
    out("# Wi-Fi: attempt %u failed, status %d, last reason %u %s\n", (unsigned)joinAttempts,
        (int)WiFi.status(), wifiLastReason, reasonName(wifiLastReason));
    if (joinAttempts <= 40) saveLog();  // limit flash writes
    return 3;
  }
  joinedPower = p;
  WiFi.setSleep(false);
  out("# Wi-Fi: connected to '%s' at %.1f dBm, ip %s, rssi %d\n", cfgSsid.c_str(), p / 4.0,
      WiFi.localIP().toString().c_str(), WiFi.RSSI());
  saveLog();
  return 1;
}

// One numbered join for the setup page: up to `tries` rungs of the TX-power ladder (new settings
// and boot use all of them, as the first power often fails), stopping early when the network is
// not heard at all. The result stays in joinState until the next call.
static bool joinHome(uint32_t timeoutMs, size_t tries = 1) {
  if (!cfgSsid.length()) return false;
  joinSeq++;
  joinBusy = true;
  wifiLastReason = 0;  // the result must not show the reason of an older attempt
  int r = 3;
  for (size_t i = 0; i < tries; i++) {
    r = joinOnce(timeoutMs);
    if (r != 3) break;
  }
  joinState = r;
  joinBusy = false;
  return r == 1;
}

static void serviceWifi() {
  static bool wasConn = false;
  if (wifiReasonNew) {
    wifiReasonNew = false;
    out("# Wi-Fi: disconnected, reason %u %s (total %u)\n", wifiLastReason, reasonName(wifiLastReason),
        (unsigned)wifiDiscCount);
  }
  if (apOn) dns.processNextRequest();
  bool conn = WiFi.isConnected();
  if (!conn && wasConn) wifiLostAt = millis();
  wasConn = conn;
  if (conn) {
    if (apOn && !apHeld() && WiFi.softAPgetStationNum() == 0) stopAp();
    if (joinRequested) {  // new settings while connected: switch networks
      joinRequested = false;
      joinHome(15000, N_TXP);
      lastJoinTry = millis();
    }
    return;
  }
  if (!apOn && millis() - wifiLostAt > 60000) startAp();
  if (!cfgSsid.length()) return;
  // slower retries while a phone uses the access point (a scan disturbs it) or while
  // the network is not in range at all
  uint32_t interval = apOn && WiFi.softAPgetStationNum() > 0 ? 300000 : scanFoundHome ? 30000 : 120000;
  if (joinRequested || millis() - lastJoinTry > interval) {
    size_t tries = joinRequested ? N_TXP : 1;  // new settings: the whole ladder, like at boot
    joinRequested = false;
    joinHome(15000, tries);
    lastJoinTry = millis();
  }
}

// ---------------------------------------------------------------- LED (WS2812 on GPIO10)
// Colour = network: blue = home Wi-Fi, yellow = own access point (setup),
//                   white = no network yet (connecting).
// Pattern = heater bus: steady = this module controls the heater and the PIC answers,
//                       slow blink = listen only (not controlling the heater),
//                       double flash = this module is master but the PIC does not answer.
// Only blue / yellow / white are used: they look the same whether the LED takes RGB or
// GRB order.
static const int PIN_LED = 10;
static void ledService() {
  static uint32_t last = 0, shown = 0xFFFFFFFF;
  uint32_t now = millis();
  if (now - last < 40) return;
  last = now;
  uint8_t r, g, b;
  if (WiFi.isConnected()) { r = 0; g = 0; b = 40; }
  else if (apOn) { r = 30; g = 30; b = 0; }
  else { r = 20; g = 20; b = 20; }
  uint32_t ph = now % 2000;
  bool on;
  if (!master) on = ph < 1000;
  else if (pic.online) on = true;
  else on = ph < 150 || (ph >= 300 && ph < 450);
  uint32_t rgb = on ? ((uint32_t)r << 16 | g << 8 | b) : 0;
  if (rgb != shown) {
    neopixelWrite(PIN_LED, rgb >> 16, (rgb >> 8) & 0xFF, rgb & 0xFF);
    shown = rgb;
  }
}

// ---------------------------------------------------------------- status page + setup
static String esc(const String &v) {
  std::string r;
  htmlEscapeTo(v.c_str(), r);
  return String(r.c_str());
}

static String head(int refresh) {
  String s = "<!DOCTYPE html><html><head><meta charset='utf-8'>"
             "<meta name='viewport' content='width=device-width,initial-scale=1'><title>" + host + "</title>";
  if (refresh > 0) s += "<meta http-equiv='refresh' content='" + String(refresh) + "'>";
  s += "<style>body{font-family:sans-serif;margin:8px;max-width:640px}h1{font-size:22px}"
       "h2{margin:16px 0 4px;font-size:18px;border-bottom:1px solid #ccc}"
       ".b{display:block;box-sizing:border-box;margin:6px 0;padding:12px;background:#1565c0;color:#fff;"
       "text-align:center;text-decoration:none;border-radius:6px;border:0;width:100%;font-size:16px}"
       ".g{background:#616161}.ok{color:#2e7d32;font-weight:bold}.bad{color:#c62828;font-weight:bold}"
       "pre{font-size:11px;white-space:pre-wrap;word-break:break-all;background:#eee;padding:4px}"
       "td{padding:2px 8px 2px 0;vertical-align:top}input[type=text],input[type=password]{width:100%;"
       "font-size:16px;padding:8px;box-sizing:border-box}label{display:block;padding:7px 0}</style></head><body>";
  return s;
}

static void row(String &s, const char *k, const String &v) {
  s += "<tr><td>";
  s += k;
  s += "</td><td>";
  s += v;
  s += "</td></tr>";
}

static String pending, lastAction;
// Per-boot random key in every action link and form. A web page on another site cannot read it,
// so it cannot trigger actions (allow writes, run, Wi-Fi change) through the user's browser.
static String token;
static const char *MODES[7] = {"0 manual", "1 P1", "2 P2", "3 P3", "4 eco", "5 eco comfort", "6 eco night"};

static void handleDiag() {
  String s;
  s.reserve(20000);
  s += head(pending.length() ? 4 : 15);
  s += "<p><a href='/'>&larr; Wi-Fi setup</a></p><h1>" + host + " <small>" + String(FW) + "</small></h1>";
  if (pending.length()) s += "<p class=bad>Running: " + pending + " ... (the page refreshes by itself)</p>";
  if (lastAction.length()) s += "<p>Last action: " + esc(lastAction) + "</p>";

  s += "<h2>Heater controller</h2><table>";
  row(s, "I2C bus", master ? "controlled by this module" : "listening only (this module sends nothing)");
  row(s, "Writes to the controller", cfgRo        ? "blocked (read-only)"
                                     : readOnly() ? "blocked (untested controller)"
                                                  : "allowed");
  row(s, "Take control at boot", cfgAuto ? "yes" : "no");
  if (master) {
    char a[8];
    snprintf(a, sizeof(a), "0x%02X", PIC);
    row(s, "Controller answers", String(pic.online ? "<span class=ok>YES</span>" : "<span class=bad>NO</span>") +
                                     " (address " + a + ")");
    row(s, "Controller id (reg. 80)", pic.idOk ? hex(pic.id, 3) : String("none"));
    row(s, "I2C transactions", String(okCount) + " ok, " + String(errCount) + " errors");
    if (pic.regsOk) {
      uint8_t c3 = pic.r03;
      row(s, "Power", (c3 & 0x80) ? "standby (off)" : "on");
      String m = MODES[c3 & 7];
      if (c3 & 0x20) m += ", BOOST";
      if (c3 & 0x40) m += ", vacation";
      if (c3 & 0x10) m += ", child lock";
      row(s, "Mode", m);
      row(s, "Setpoint, showers (tmpT)", String(pic.r02));
      row(s, "Hot water, showers (tmpC)", String(pic.r29));
      row(s, "Heating", (pic.r04 & 4) ? "element on" : (pic.r04 & 1) ? "requested" : "no");
      row(s, "Reset flag (reg. 00)", hex(&pic.r00, 1) + ((pic.r00 & 4) ? " ok" : " <b>after a factory reset</b>"));
      row(s, "Controller clock", field("PICTime"));
      int np = 0;
      for (int i = 0; i < 21; i++) np += pic.prgOk[i];
      row(s, "Programs read", String(np) + " / 21");
      auto t3 = [](float a, float b, float c) {
        return (isnan(a) ? String("sensor unplugged?") : String(a, 1) + " &deg;C") + "  (corrected " + fmt1(b) +
               ", aux " + fmt1(c) + ")";
      };
      row(s, "Left tank", t3(tankL(), tankLtop(), tankLaux()));
      row(s, "Right tank", t3(tankR(), tankRtop(), tankRaux()));
    }
  }
  s += "</table>";
  if (pic.idOk && !pic.tested) {
    s += "<p class=bad>Untested controller (id " + hex(pic.id, 2) + "): ";
    if (cfgUntestedOk) s += "writes allowed at your own risk.</p>";
    else
      s += "read-only. This firmware was only tested with id 2002 (BelliSlimo). Please report your "
           "model on GitHub.</p><a class=b href='/act?k=" + token + "&do=allowuntested'>Allow writes at your own risk</a>";
  }
  s += "<a class=b href='/act?k=" + token + "&do=run'>Run: control the heater (read and write, also after a reboot)</a>";
  s += "<a class=b href='/act?k=" + token + "&do=test'>Test: take the bus, read-only</a>";
  s += "<a class='b g' href='/act?k=" + token + "&do=release'>Stop: release the bus</a>";
  s += "<a class='b g' href='/act?k=" + token + "&do=scan'>Scan I2C addresses</a>";
  s += "<a class='b g' href='/act?k=" + token + "&do=dump'>Dump registers 00-2F and 80</a>";
  if (scanResult.length()) s += "<p>I2C scan: " + esc(scanResult) + "</p>";
  s += "<form action='/act'><input type=hidden name=k value='" + token + "'><input type=hidden name=do value=addr>Controller address (hex): "
       "<input name=a size=4 value='" + String(PIC, HEX) + "'> <button>Set</button></form>";
  if (dumpResult.length()) s += "<pre>" + esc(dumpResult) + "</pre>";

  s += "<h2>Wi-Fi</h2><table>";
  if (!cfgSsid.length()) row(s, "Home network", "<span class=bad>not set</span>");
  else if (WiFi.isConnected())
    row(s, "Home network", esc(cfgSsid) + " - <span class=ok>connected</span>, IP <b>" +
                               WiFi.localIP().toString() + "</b>, signal " + String(WiFi.RSSI()) + " dBm");
  else row(s, "Home network", esc(cfgSsid) + " - <span class=bad>not connected</span>");
  row(s, "Last scan", !scanDone ? String("-") : scanFoundHome ? "network in range, " + String(scanRssi) +
                                     " dBm, channel " + String(scanChannel) : String("network not in range"));
  row(s, "Attempts / disconnects", String(joinAttempts) + " / " + String(wifiDiscCount));
  row(s, "Last error", String(wifiLastReason) + " " + reasonName(wifiLastReason));
  row(s, "Access point", apOn ? esc(host) + " on (http://192.168.4.1), clients: " +
                                    String(WiFi.softAPgetStationNum()) : String("off"));
  s += "</table><a class=b href='/'>Set up Wi-Fi</a>";

  s += "<h2>System</h2><table>";
  row(s, "Uptime", String(millis() / 1000) + " s");
  row(s, "Reset reason", resetReasonStr());
  row(s, "Recent boots", bootHistory);
  row(s, "Time", field("date").length() ? field("date") : String("unknown (no internet)"));
  s += "</table><a class='b g' href='/act?k=" + token + "&do=reboot'>Reboot</a>";
  s += "<h2>Log</h2><pre>" + esc(String(ringLog, ringLen)) + "</pre>";
  s += "<h2>Previous session</h2><pre>" + esc(prevLog) + "</pre></body></html>";
  http.sendHeader("Cache-Control", "no-cache");
  http.send(200, "text/html; charset=utf-8", s);
}

static bool tokenOk(const char *back) {
  if (token.length() && http.arg("k") == token) return true;
  http.send(403, "text/html; charset=utf-8",
            head(0) + "<p class=bad>This link has expired (the module restarted). Open the page again.</p>"
                      "<a class=b href='" + String(back) + "'>Open</a></body></html>");
  return false;
}

// ---- setup wizard (web/index.html) and its JSON endpoints. None of them sends CORS headers:
// /wifi/status carries the key, and other sites must not be able to read it.
static String jstr(const String &v) {
  std::string e;
  jsonEscapeTo(v.c_str(), e);
  return "\"" + String(e.c_str()) + "\"";
}

static void sendJson(int code, const String &j) {
  http.sendHeader("Cache-Control", "no-cache, no-store");
  http.send(code, "application/json", j);
}

static bool tokenOkJson() {
  if (token.length() && http.arg("k") == token) return true;
  sendJson(403, "{\"ok\":false,\"err\":\"expired\"}");
  return false;
}

static void sendIndex() {
  http.sendHeader("Content-Encoding", "gzip");
  http.sendHeader("Cache-Control", "no-cache");
  http.send_P(200, "text/html; charset=utf-8", (const char *)INDEX_HTML_GZ, INDEX_HTML_GZ_LEN);
}

static void handleWifiStatus() {
  bool conn = WiFi.isConnected();
  String j = "{\"k\":" + jstr(token) + ",\"host\":" + jstr(host) + ",\"fw\":" + jstr(FW) +
             ",\"ssid\":" + jstr(cfgSsid) + ",\"conn\":" + (conn ? "true" : "false") +
             ",\"ip\":" + jstr(conn ? WiFi.localIP().toString() : String("")) +
             ",\"rssi\":" + String(conn ? WiFi.RSSI() : 0) + ",\"ap\":" + (apOn ? "true" : "false") +
             ",\"viaAp\":" + (apOn && http.client().localIP() == WiFi.softAPIP() ? "true" : "false") +
             ",\"join\":{\"seq\":" + String(joinSeq) + ",\"busy\":" + (joinBusy ? "true" : "false") +
             ",\"res\":" + jstr(joinResultName(joinState, wifiLastReason)) + "}" +
             ",\"scan\":{\"busy\":" + (pending == "wscan" ? "true" : "false") +
             ",\"done\":" + (scanDone ? "true" : "false") + ",\"n\":" + String(scanCount) + "}}";
  sendJson(200, j);
}

static void handleWifiNets() {
  String j = "{\"busy\":";
  j += pending == "wscan" ? "true" : "false";
  j += ",\"nets\":[";
  for (int i = 0; i < nNets; i++) {
    if (i) j += ',';
    j += "{\"s\":" + jstr(nets[i].ssid) + ",\"r\":" + String(nets[i].rssi) + ",\"l\":" + (nets[i].open ? "0" : "1") + "}";
  }
  j += "]}";
  sendJson(200, j);
}

static void handleWifiScan() {
  if (!tokenOkJson()) return;
  if (pending.length() && pending != "wscan") {  // another action runs first
    sendJson(409, "{\"ok\":false,\"err\":\"busy\"}");
    return;
  }
  pending = "wscan";  // runs in loop(); the page waits for scan.n to grow
  sendJson(200, "{\"ok\":true}");
}

static void handleWifiSave() {
  if (!tokenOkJson()) return;
  String ss = http.arg("ssid"), pw = http.arg("pass");
  String trimmed = ss;  // only for the emptiness check: spaces are valid in an SSID
  trimmed.trim();
  if (!trimmed.length() || ss.length() > 32 || pw.length() > 63 || (pw.length() && pw.length() < 8)) {
    sendJson(400, "{\"ok\":false,\"err\":\"Invalid network name or password (password: 8-63 characters).\"}");
    return;
  }
  if (!pw.length() && ss == cfgSsid) pw = cfgPass;
  cfgSsid = ss;
  cfgPass = pw;
  prefs.putString("ssid", cfgSsid);
  prefs.putString("pass", cfgPass);
  out("# Wi-Fi settings changed: network '%s'\n", cfgSsid.c_str());
  joinRequested = true;
  if (apOn) openSetupAp(5);  // keep the access point so the result can be read
  sendJson(200, "{\"ok\":true,\"seq\":" + String(joinSeq + 1) + "}");
}

static void handleAct() {
  if (!tokenOk("/diag")) return;
  String a = http.arg("do");
  if (a == "addr") {
    long v = strtol(http.arg("a").c_str(), nullptr, 16);
    if (v >= 3 && v <= 0x77) {
      PIC = (uint8_t)v;
      pic.idOk = false;
      pic.regsOk = false;
      pic.tested = false;  // writes blocked until the new id is read
      pic.online = false;
      lastAction = "controller address set to 0x" + String(PIC, HEX);
      out("# PIC address set to 0x%02X\n", PIC);
    }
  } else if (a == "allowuntested") {
    cfgUntestedOk = true;
    prefs.putBool("untested_ok", true);
    lastAction = "writes to the untested controller allowed";
    out("# writes to an untested controller allowed on the status page\n");
  } else if (a == "test" || a == "run" || a == "release" || a == "scan" || a == "dump" || a == "wscan" ||
             a == "reboot") {
    pending = a;
  }
  http.sendHeader("Location", "/diag");
  http.send(303, "text/plain", "");
}

static void runPending() {
  if (!pending.length()) return;
  String a = pending;
  if (a == "test") {
    cfgRo = true;
    prefs.putBool("ro", true);
    bool ok = masterOn();
    lastAction = String("test (read-only): ") + (!ok ? "bus busy or error, see the log"
                                                 : pic.online ? "the controller answers" : "the controller does NOT answer");
  } else if (a == "run") {
    cfgRo = false;
    cfgAuto = true;
    prefs.putBool("ro", false);
    prefs.putBool("auto", true);
    bool ok = masterOn();
    lastAction = String("run: ") + (ok ? "controlling the heater" : "bus busy or error, see the log");
  } else if (a == "release") {
    cfgAuto = false;
    prefs.putBool("auto", false);
    masterOff("status page");
    lastAction = "bus released (not controlling the heater)";
  } else if (a == "scan") {
    i2cScan();
    lastAction = "I2C scan";
  } else if (a == "dump") {
    dumpRegs();
    lastAction = "register dump";
  } else if (a == "wscan") {
    uint8_t b[6];
    scanHome(b);
    lastAction = "Wi-Fi scan";
  } else if (a == "reboot") {
    pending = "";
    saveLog();
    heatSave();
    masterOff("reboot");
    delay(300);
    ESP.restart();
  }
  pending = "";
  saveLog();
}

static void recordBoot() {
  String h = prefs.getString("boots", "");
  h = String(resetReasonStr()) + (h.length() ? " " + h : "");
  int spaces = 0;
  for (int i = 0; i < (int)h.length(); i++)
    if (h[i] == ' ' && ++spaces == 8) { h = h.substring(0, i); break; }
  prefs.putString("boots", h);
  bootHistory = h;
}

static void startNetwork() {
  WiFi.persistent(false);
  WiFi.setHostname(host.c_str());
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
    wifiLastReason = info.wifi_sta_disconnected.reason;
    wifiDiscCount++;
    wifiReasonNew = true;
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.mode(WIFI_STA);
  // The core's auto-reconnect re-joins forever after NO_AP_FOUND / BEACON_TIMEOUT, which
  // keeps the radio scanning and silences our access point. serviceWifi() retries instead.
  WiFi.setAutoReconnect(false);
  // boot: up to 4 attempts, but stop early if the network is not in range at all
  joinHome(12000, N_TXP);
  lastJoinTry = millis();
  if (!WiFi.isConnected()) {
    out("# Wi-Fi: could not join '%s' (last reason %u %s)\n", cfgSsid.c_str(), wifiLastReason,
        reasonName(wifiLastReason));
    wifiLostAt = millis();
    startAp();
  }
  sntp_set_time_sync_notification_cb([](struct timeval *) { ntpSynced = true; });
  configTzTime(cfgTz.c_str(), "pool.ntp.org", "time.google.com");
  MDNS.begin(host.c_str());
  MDNS.addService("http", "tcp", 80);
  ArduinoOTA.setHostname(host.c_str());
  ArduinoOTA.setPassword(TESY_PASSWORD);
  ArduinoOTA.onStart([]() {
    heatSave();
    masterOff("OTA update");
  });
  ArduinoOTA.onError([](ota_error_t e) {
    out("# OTA update failed (%d)\n", (int)e);
    if (cfgAuto) masterOn();
  });
  ArduinoOTA.onProgress([](unsigned int, unsigned int) { feedLoopWDT(); });
  ArduinoOTA.begin();
  http.on("/", sendIndex);
  http.on("/diag", handleDiag);
  http.on("/api", handleApi);
  http.on("/wifi", HTTP_GET, sendIndex);
  http.on("/wifi", HTTP_POST, handleWifiSave);
  http.on("/wifi/status", HTTP_GET, handleWifiStatus);
  http.on("/wifi/nets", HTTP_GET, handleWifiNets);
  http.on("/wifi/scan", HTTP_POST, handleWifiScan);
  http.on("/act", handleAct);
  http.onNotFound([]() {
    // captive portal: any other host name (phone connectivity checks) -> our page
    String h = http.hostHeader();
    bool viaAp = apOn && http.client().localIP() == WiFi.softAPIP();
    if (viaAp && h != WiFi.softAPIP().toString()) {
      http.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/");
      http.send(302, "text/plain", "");
    } else {
      http.send(404, "text/plain", "not found");
    }
  });
  token = String(esp_random(), HEX) + String(esp_random(), HEX);
  http.begin();
  httpUp = true;
  telnet.begin();
  telnet.setNoDelay(true);
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_SDA, INPUT);  // listen-only until master is switched on
  pinMode(PIN_SCL, INPUT);
  prefs.begin("tesyc3", false);  // namespace kept: settings survive an update
  host = hostName();
  cfgAuto = prefs.getBool("auto", true);
  cfgRo = prefs.getBool("ro", false);
  cfgUntestedOk = prefs.getBool("untested_ok", false);
  heatLoad();
  cfgTz = prefs.getString("tz", DEFAULT_TZ);
  applyTz();  // at once: after a software reset the RTC still runs and is read in UTC otherwise
  cfgSsid = prefs.getString("ssid", "");
  cfgPass = prefs.getString("pass", "");
  neopixelWrite(PIN_LED, 20, 20, 20);  // white: alive, starting
  prevLog = prefs.getString("log", "");
  recordBoot();
  delay(500);
  Serial.printf("\n===== previous session log =====\n%s===== end of previous session =====\n", prevLog.c_str());
  out("\n# %s %s starting, reset %s, boots: %s, auto=%d ro=%d\n", host.c_str(), FW, resetReasonStr(),
      bootHistory.c_str(), cfgAuto, cfgRo);
  enableLoopWDT();  // once here; scans disable/re-enable it around themselves
  if (cfgAuto) masterOn();  // before the network: the heater is served even without Wi-Fi
  startNetwork();
}

void loop() {
  ArduinoOTA.handle();
  readConsole();
  http.handleClient();
  serviceBus();
  serviceWifi();
  runPending();
  ledService();
  delay(1);
}
