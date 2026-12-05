// board_health_test v1.0 - ESP32-S3 board health test: CPU (core 0 and 1), PSRAM, Wi-Fi, with an HTML report.
//
// How to use
//  1. Copy wifi_settings_example.h to wifi_settings.h and login_example.h to login.h (same folder), and fill them in.
//  2. Tools: PSRAM "OPI PSRAM", Flash Size 16MB, Partition Scheme "16M Flash (3MB APP/9.9MB FATFS)"
//     (it has a coredump partition, so crash details are saved). Upload, open http://<board IP>/
//  3. Choose the length (5-15 min, or 30/60 min soak) and press Start test. The board first restarts
//     BOOT_RESTARTS times (the page is offline for 1-2 minutes; hold the BOOT button during a restart to cancel),
//     then runs the main test. At the end the page shows HEALTHY / NOT HEALTHY and the report (HTML) to view or download.
//  4. The log (test_log.txt) has every step; after a crash the next start adds the crash details (reset reason,
//     the last steps from RTC memory, the core dump and the addr2line command) to the log and the report.
//  The web pages are in web_pages.h on purpose: the Arduino IDE adds its own lines to the .ino while building,
//  and those could end up inside page text kept in the .ino (Firefox then reports "private names aren't valid").
//  Serial monitor: 115200. Compare the report's benchmark numbers between boards built from the same firmware.
#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <FFat.h>
#include <SPI.h>
#include <SD.h>
#include <Update.h>
#include <ArduinoOTA.h>
#include <time.h>
#include <math.h>
#include <stdarg.h>
#include <sdkconfig.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_vfs_fat.h>                  // the SD card's real size and free space
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_chip_info.h>
#include <esp_idf_version.h>
#include <esp_partition.h>
#include <esp_flash.h>
#include <esp_psram.h>
#include <mbedtls/sha256.h>
#if __has_include(<esp_core_dump.h>)
#include <esp_core_dump.h>                // crash details saved in flash by the system (needs a coredump partition)
#define HAVE_COREDUMP_H 1
#endif

// Settings files, kept private next to the sketch (copy the _example.h files and fill them in; never share the real ones)
#include "wifi_settings.h"        // WIFI_SSID, WIFI_PASS, the static IP (USE_STATIC_IP, CFG_IP ...), and optionally
                                  // a backup network: WIFI_SSID2, WIFI_PASS2
#include "login.h"                // WEB_USER, ACCESS_CODE
#include "web_pages.h"            // the web pages (PAGE_MAIN, PAGE_ADMIN), kept out of the .ino on purpose (see ver 6 below)

// The backup network is optional: when wifi_settings.h has no WIFI_SSID2, these empty stand-ins are used
#ifndef WIFI_SSID2
extern const char *WIFI_SSID2 __attribute__((weak));
extern const char *WIFI_PASS2 __attribute__((weak));
#define WIFI2_OPTIONAL 1
#endif

// ================= Settings =================
// Web login: the browser asks for the user name and access code once when you open the page
#define REQUIRE_LOGIN  1          // 0 = no login (anyone on your network can use the page; the firmware update page always asks)

// If the board cannot join your Wi-Fi it starts its own network with these details
#define AP_SSID        "BoardTest"
#define AP_PASS        "boardtest123" // at least 8 characters - change it

// ---------------- Switches: 1 = on, 0 = off ----------------
#define WIFI_RESTART      1   // no Wi-Fi for a while: restart the board to try again (never while a test runs)
#define SDCARD            1   // SD card: 1 = available (log and reports on the card), 0 = off (they go to board flash)
#define OTA_WEB           1   // firmware upload on the Admin page
#define OTA_ARDUINO       1   // the board appears as a network port in the Arduino IDE (Tools > Port)
#define LOG_SYSTEM_ERRORS 1   // also copy the ESP32 system's own error and warning messages into the log
// -------------------------------------------------------------

// Health test
#define BOOT_RESTARTS     50          // restart test: software restarts before the main test ("PSRAM found X of Y starts"); 0 = skip, at most 100
#define TEST_MINUTES      10          // length chosen first on the web page (5, 10, 15, 30 or 60)
#define EXPECT_PSRAM_MB   8           // PSRAM this board should have (N16R8 = 8); 0 = any size
#define EXPECT_FLASH_MB   16          // flash this board should have (N16R8 = 16); 0 = any size
#define EXPECT_CPU_MHZ    240         // CPU speed set in Tools > CPU Frequency
#define WEB_CHECK_MINUTES 5           // the web server checks itself this often; the result goes to the log
#define MONITOR_SECONDS   10          // during the test: heap check and a status line in the log this often
#define TEMP_WARN_C       85          // chip temperature that gives a warning
#define PS_RESERVE_KB     768         // PSRAM left free for Wi-Fi and the network while PSRAM is tested

// Downloads for the Wi-Fi part: plain HTTP test files of about 10 MB (when one fails the next one is used)
#define DL_URL1  "http://speedtest.tele2.net/10MB.zip"
#define DL_URL2  "http://ipv4.download.thinkbroadband.com/10MB.zip"
#define DL_URL3  "http://proof.ovh.net/files/10Mb.dat"

// Internet time servers given as IP addresses (time.google.com and time.cloudflare.com). With names, the time
// lookup can clash with other name lookups (Arduino core 3.3.12 bug in NetworkManager::hostByName).
#define NTP1     "216.239.35.0"
#define NTP2     "216.239.35.4"
#define NTP3     "162.159.200.1"

// Wi-Fi watchdog (WIFI_RESTART 1): with no Wi-Fi for WIFI_RESTART_MINUTES the board restarts to try again.
// After every WIFI_RESTART_TRIES restarts it waits WIFI_PAUSE_MINUTES instead. Never while a test runs.
#define WIFI_RESTART_MINUTES 5
#define WIFI_RESTART_TRIES   3
#define WIFI_PAUSE_MINUTES   10

// Backup Wi-Fi (only when wifi_settings.h has WIFI_SSID2 and WIFI_PASS2)
#define WIFI_SWITCH_SECONDS     60
#define WIFI_MAIN_CHECK_MINUTES 15

// Time zone for the clock
#define TZ_INFO        "EST5EDT,M3.2.0,M11.1.0"

#define WEB_TITLE      "Board health test"
#define FW_VERSION     "board_health_test v1.0"   // shown on the web page and in the report
#define OTA_HOSTNAME   "boardtest"    // name of the network port in the Arduino IDE

// SD card pins (switched on and off with SDCARD above)
#define SD_MOSI        13
#define SD_MISO        12
#define SD_SCLK        14
#define SD_CS          10
// ============================================

#define LOG_PATH    "/test_log.txt"
#define REPORT_DIR  "/reports"
#define REC_MAGIC   0x48543031          // "HT01": the saved test record is valid
#define TRAIL_MAGIC 0x54524C31          // "TRL1": the crash trail in RTC memory is valid
#define BOOT_MAX    100
#define NSTAGE      9
#define TRAIL_N     24
#define PAT_KINDS   9

#if BOOT_RESTARTS > BOOT_MAX
#error "BOOT_RESTARTS can be at most 100"
#endif

// Golden answers for the CPU test (worked out on a PC with the same code)
#define GOLD_INT    0xF6B7E337u         // intMix(12345, 200000)
#define GOLD_PRIMES 41538               // primes below 500000
#define GOLD_FSUM   1.64488411f         // sum of 1/k^2 for k = 20000 down to 1, in float
const uint8_t GOLD_CHACHA[64] = {       // RFC 8439 section 2.3.2 ChaCha20 block
  0x10, 0xf1, 0xe7, 0xe4, 0xd1, 0x3b, 0x59, 0x15, 0x50, 0x0f, 0xdd, 0x1f, 0xa3, 0x20, 0x71, 0xc4,
  0xc7, 0xd1, 0xf4, 0xc7, 0x33, 0xc0, 0x68, 0x03, 0x04, 0x22, 0xaa, 0x9a, 0xc3, 0xd4, 0x6c, 0x4e,
  0xd2, 0x82, 0x64, 0x46, 0x07, 0x9f, 0xaa, 0x09, 0x14, 0xc2, 0xd7, 0x05, 0xd9, 0x8b, 0x02, 0xa2,
  0xb5, 0x12, 0x9c, 0xd1, 0xde, 0x16, 0x4e, 0xb9, 0xcb, 0xd0, 0x83, 0xe8, 0xa2, 0x50, 0x3c, 0x4e };
const uint8_t GOLD_SHA[32] = {          // SHA-256 of the 4 KB test data
  0xd2, 0x4a, 0xc4, 0x4c, 0x83, 0xcc, 0xe8, 0x42, 0xb6, 0x7a, 0x82, 0xd2, 0xf7, 0x7b, 0xcb, 0xe5,
  0xe4, 0x1d, 0xbd, 0x55, 0x56, 0x05, 0xc9, 0x28, 0x32, 0xd6, 0x09, 0xe2, 0x9c, 0x5a, 0x99, 0x7c };

#define ROTL32(a, b) (((a) << (b)) | ((a) >> (32 - (b))))
#define CHACHA_QR(a, b, c, d) a += b; d ^= a; d = ROTL32(d, 16); c += d; b ^= c; b = ROTL32(b, 12); \
                              a += b; d ^= a; d = ROTL32(d, 8);  c += d; b ^= c; b = ROTL32(b, 7);

// ---------- Test stages, results and the saved test record ----------
enum { S_BOOT = 0, S_INFO, S_CPU, S_BENCH, S_IRAM, S_PSDATA, S_PSCACHE, S_WIFI, S_STABLE };
enum { ST_NOTRUN = 0, ST_PASS, ST_FAIL, ST_WARN, ST_SKIP, ST_RUN };
enum { PH_IDLE = 0, PH_BOOT, PH_MAIN, PH_DONE };
enum { OUT_NONE = 0, OUT_HEALTHY, OUT_BAD, OUT_STOPPED, OUT_CRASH };

const char *const STAGE_NAME[NSTAGE] = {
  "PSRAM found at every start (restart test)",
  "Chip, flash and PSRAM size",
  "CPU core 0 and core 1 (both at once)",
  "CPU speed (benchmarks)",
  "Internal RAM",
  "PSRAM data patterns",
  "PSRAM through the cache (both cores)",
  "PSRAM while Wi-Fi downloads",
  "Stability (heap checks, stacks, system errors)" };
const char *const STAGE_KEY[NSTAGE] = { "boot", "info", "cpu", "bench", "iram", "psdata", "pscache", "wifi", "stable" };
const char *const STATE_NAME[6] = { "NOT RUN", "PASS", "FAIL", "WARN", "SKIPPED", "RUNNING" };
const char *const PAT_NAME[PAT_KINDS] = { "all zeros", "all ones", "0x55555555", "0xAAAAAAAA", "walking ones",
                                          "walking zeros", "own address", "inverted address", "random (LFSR)" };

struct StageRes {
  uint8_t state;                        // ST_...
  uint32_t ms;                          // time it took
  uint32_t errors;
  char detail[220];
};

// Everything about the test that must survive a restart or a crash (kept in NVS)
struct TestRec {
  uint32_t magic;
  uint8_t phase;                        // PH_...
  uint8_t outcome;                      // OUT_...
  uint8_t curStage;                     // stage running now (255 = none)
  uint16_t minutes;                     // main test length
  uint8_t bootTarget, bootDone, bootFound, bootCrash;
  uint8_t bootReason[BOOT_MAX];         // reset reason of every start in the restart test
  uint8_t bootPsram[BOOT_MAX];          // 1 = PSRAM found at that start
  uint32_t bootPsMin, bootPsMax;        // smallest and largest PSRAM size seen
  uint32_t pressEpoch, mainEpoch, endEpoch;
  uint32_t logStart;                    // log size when the test was started (the report shows the log from here)
  StageRes st[NSTAGE];
  float bench[2][4];                    // per core: ChaCha20 MB/s, SHA-256 MB/s, integer M loops/s, float MFLOPS
  float psWr, psRd, psCopy;             // PSRAM speed, MB/s
  float dlMbps;
  uint32_t dlOk, dlFail, dlBad, dlKB;
  int8_t rssiMin, rssiMax;
  uint16_t wifiDrops;
  uint32_t heapMin, psFreeMin;          // lowest free internal RAM and PSRAM seen during the test
  float tempMax;
  uint8_t loadMax[2];
  uint32_t integChecks, integFails, sysErrors;
  char report[48];                      // file name of the report
};

// First wrong value found by a memory test
struct MemErr {
  uint32_t count;
  uint32_t addr, exp, got, again;
  uint8_t width;
  char test[28];
};

struct CpuJob { int core; uint32_t deadline; uint32_t rounds, errors, floatBits; char first[120]; volatile bool done; };
struct BenchJob { int core; float res[4]; volatile bool done; };
struct PsJob {
  int core;
  size_t bytes;
  uint32_t deadline;
  uint64_t moved;
  uint32_t rounds;
  int64_t activeUs;
  bool allocFail;
  MemErr err;
  volatile bool done;
};
struct DlJob {
  uint32_t deadline;
  uint32_t ok, fail, bad;
  uint64_t bytes;
  uint32_t activeMs;
  char note[200];
  volatile bool done;
};

// Crash trail: the last steps, in RTC memory that keeps its contents through a crash or a software restart
struct TrailItem { uint32_t ms; uint8_t core; char txt[47]; };
struct TrailMem { uint32_t magic; uint32_t pos; uint32_t mainMs; TrailItem it[TRAIL_N]; };

typedef void (*StageFn)(StageRes &, uint32_t);   // one test stage: fills in its result, may use budget ms


// ---------- Globals ----------
WebServer server(80);
SPIClass sdSPI(HSPI);                   // SD card bus
Preferences prefs;                      // the test record in the board's memory (NVS)
SemaphoreHandle_t logMutex = NULL, prefsMutex = NULL;

TestRec R;                              // the test record (saved with recSave)
RTC_NOINIT_ATTR TrailMem trailMem;      // crash trail
RTC_NOINIT_ATTR uint32_t wdMagic, wdTries, wdDownSec;   // Wi-Fi watchdog counters (kept through a restart)
RTC_NOINIT_ATTR uint32_t guardMagic, guardCount;        // restart test safety: counts its restarts outside NVS
portMUX_TYPE trailMux = portMUX_INITIALIZER_UNLOCKED;

String lastTrail = "";                  // trail of the run before this start (for the log and the report)
uint32_t lastTrailEndMs = 0, lastTrailMainMs = 0;
String coreDumpInfo = "", coreDumpAddrs = "";   // core dump found in flash at this start
String stackText = "";                  // stack headroom table, made at the end of the test
String crashText = "";                  // what is known about a crash during the test (saved as its own NVS key)

volatile bool testRunning = false;      // the main test task is working
volatile bool testAbort = false;        // Stop pressed on the web page
volatile uint32_t sysErrCount = 0;      // system error lines ("E (...)") since start
volatile uint32_t wifiDropCount = 0;    // Wi-Fi disconnects since start
volatile uint64_t dlLive = 0;           // bytes downloaded by the Wi-Fi stage (for the monitor line)
uint32_t mainStartMs = 0;               // millis() when the main test started
uint32_t sysErrAtStart = 0, dropsAtStart = 0;

bool ffOk = false, sdActive = false, storeOk = false;
uint64_t storeFree = 0, storeTotal = 0;
volatile bool storeDirty = true;
String ipText = "";
bool apMode = false;
int wifiNet = 0;                        // 0 = main network, 1 = backup
bool wifiFoundAtStart = false;
volatile bool restartRequest = false;
unsigned long restartAt = 0, lastUi = 0, lastStore = 0, lastSysLog = 0;
uint32_t lifeBoots = 0, lifePon = 0, lifeMiss = 0, lifeMissPon = 0, lifeCrash = 0;

// System messages waiting to be written to the log file
char sysLogBuf[2048];
int sysLogLen = 0;
portMUX_TYPE sysLogMux = portMUX_INITIALIZER_UNLOCKED;
vprintf_like_t oldVprintf = NULL;

// CPU load per core and chip temperature (the monitor task measures them)
volatile int cpuLoad[2] = { -1, -1 };
volatile float chipTemp = 0;

// Web server self-check: the web task and the request handlers leave a trace here
volatile unsigned long webBeat = 0, webRequests = 0, webLastAt = 0;
char webLastFrom[16] = "";
TaskHandle_t webTaskHandle = NULL;
volatile int webStep = 0;                       // the step /status is in now (0 = not in /status)
volatile unsigned long webStepAt = 0;           // when that request started
const char *const WEB_STEP_NAME[] = { "-", "login checked", "stage names", "stage results", "clock", "board values (snprintf)",
                                      "joining the reply", "sending the reply", "writing the first-answer log line" };

// Board facts that do not change, read once at start (the web page asks for them every second)
char chipModel[24] = "";
unsigned chipRev = 0, chipCores = 0;
uint32_t flashBytes = 0, psramBytes = 0;
char startReason[64] = "";
char lifeBuf[120] = "";
char namesJson[600] = "";

// Firmware update state
bool updateOk = false, updateAuthed = false, updateFirst = true;
String updateError = "";

// ---------- Code ----------
// Print target that collects text in memory (the report when there is no storage)
class StrPrint : public Print {
public:
  String s;
  size_t write(uint8_t c) override { s += (char)c; return 1; }
  size_t write(const uint8_t *b, size_t n) override { for (size_t i = 0; i < n; i++) s += (char)b[i]; return n; }
};
StrPrint memReport;                     // the report when there is no storage at all

// ---------- Small helpers ----------
bool timeValid() { return time(nullptr) > 1700000000; }

String nowString() {
  if (!timeValid()) return "t+" + String(millis() / 1000.0, 1) + "s";
  struct tm t;
  getLocalTime(&t, 100);
  char b[24];
  strftime(b, sizeof(b), "%d-%m-%Y %H:%M:%S", &t);
  return String(b);
}

// Date and time from a saved clock value ("2026-12-03 14:05:09")
String epochText(uint32_t e) {
  if (!e) return "unknown (no internet time)";
  time_t t = e;
  struct tm tm;
  localtime_r(&t, &tm);
  char b[32];
  strftime(b, sizeof(b), "%Y-%m-%d %H:%M:%S", &tm);
  return String(b);
}

String durText(uint32_t s) {
  char b[24];
  if (s >= 3600) snprintf(b, sizeof(b), "%lu h %lu min %lu s", (unsigned long)(s / 3600), (unsigned long)(s % 3600 / 60), (unsigned long)(s % 60));
  else snprintf(b, sizeof(b), "%lu min %lu s", (unsigned long)(s / 60), (unsigned long)(s % 60));
  return String(b);
}

String jsonSafe(String s) {
  s.replace("\\", "/");
  s.replace("\"", "'");
  s.replace("\r", " ");
  s.replace("\n", " ");
  s.replace("\t", " ");
  return s;
}

String hex32(uint32_t v) {
  char b[12];
  snprintf(b, sizeof(b), "0x%08X", (unsigned)v);
  return String(b);
}

String sizeText(uint64_t bytes) {
  if (bytes >= 1073741824ULL) return String((double)bytes / 1073741824.0, 1) + " GB";
  if (bytes >= 1048576ULL) return String((double)bytes / 1048576.0, 1) + " MB";
  return String((double)bytes / 1024.0, 0) + " KB";
}

// Adds text to a fixed char field without running past its end
void addText(char *dst, size_t size, const char *more) {
  size_t n = strlen(dst);
  if (n + 1 < size) strncat(dst, more, size - n - 1);
}

// ---------- Storage (SD card or board flash) ----------
fs::FS &store() {
  if (sdActive) return SD;
  return FFat;
}

bool sdSpace(uint64_t &total, uint64_t &freeB) {
  total = freeB = 0;
  if (!sdActive) return false;
  if (esp_vfs_fat_info("/sd", &total, &freeB) == ESP_OK && total) return true;   // the SD library's mount point
  total = SD.totalBytes();
  uint64_t used = SD.usedBytes();
  freeB = total > used ? total - used : 0;
  return total > 0;
}

void storeRefresh() {
  if (sdActive) {
    uint64_t t = 0, f = 0;
    sdSpace(t, f);
    storeTotal = t;
    storeFree = f;
  } else if (ffOk) {
    storeTotal = FFat.totalBytes();
    storeFree = FFat.freeBytes();
  }
  storeDirty = false;
}

// Starts the SD card on its own SPI bus; tries several speeds
bool sdStart() {
  Serial.println("SD: starting SPI bus...");
  sdSPI.begin(SD_SCLK, SD_MISO, SD_MOSI, SD_CS);
  pinMode(SD_CS, OUTPUT);
  digitalWrite(SD_CS, HIGH);
  delay(50);
  const uint32_t freqs[] = { 20000000, 10000000, 4000000 };
  for (int i = 0; i < 3; i++) {
    SD.end();
    if (SD.begin(SD_CS, sdSPI, freqs[i]) && SD.cardType() != CARD_NONE) {
      Serial.printf("SD: card ready at %u Hz\n", (unsigned)freqs[i]);
      return true;
    }
    Serial.printf("SD: init failed at %u Hz\n", (unsigned)freqs[i]);
    delay(50);
  }
  SD.end();
  return false;
}

// Size of the log file now
size_t logSize() {
  if (!storeOk) return 0;
  size_t n = 0;
  if (logMutex) xSemaphoreTake(logMutex, portMAX_DELAY);
  File f = store().open(LOG_PATH, "r");
  if (f) { n = f.size(); f.close(); }
  if (logMutex) xSemaphoreGive(logMutex);
  return n;
}

// Adds one line with a time stamp to the log file (and the serial port). The file is closed after every
// line, so everything written before a crash is kept.
void logLine(const String &text) {
  String line = "[" + nowString() + "] " + text;
  Serial.println(line);
  if (!storeOk) return;
  if (logMutex) xSemaphoreTake(logMutex, portMAX_DELAY);
  File f = store().open(LOG_PATH, FILE_APPEND);
  if (f) {
    f.println(line);
    f.close();
    storeDirty = true;
  }
  if (logMutex) xSemaphoreGive(logMutex);
}

void logF(const char *fmt, ...) {
  char b[320];
  va_list a;
  va_start(a, fmt);
  vsnprintf(b, sizeof(b), fmt, a);
  va_end(a);
  logLine(String(b));
}

// ---------- Crash trail (RTC memory) ----------
// Short notes of what the test is doing. They survive a crash, so the next start can say what was running.
void trail(const char *fmt, ...) {
  char b[47];
  va_list a;
  va_start(a, fmt);
  vsnprintf(b, sizeof(b), fmt, a);
  va_end(a);
  uint32_t now = millis();
  uint8_t core = (uint8_t)xPortGetCoreID();
  portENTER_CRITICAL(&trailMux);
  TrailItem &t = trailMem.it[trailMem.pos % TRAIL_N];
  t.ms = now;
  t.core = core;
  memcpy(t.txt, b, sizeof(b));
  trailMem.pos++;
  portEXIT_CRITICAL(&trailMux);
}

// Called first thing at start: keeps the trail of the run before (when there is one), then starts a new one
void trailBoot() {
  lastTrail = "";
  if (trailMem.magic == TRAIL_MAGIC && trailMem.pos > 0 && trailMem.pos < 50000000) {
    uint32_t n = trailMem.pos < TRAIL_N ? trailMem.pos : TRAIL_N;
    uint32_t from = trailMem.pos - n;
    char line[96];
    for (uint32_t k = 0; k < n; k++) {
      TrailItem &t = trailMem.it[(from + k) % TRAIL_N];
      t.txt[sizeof(t.txt) - 1] = 0;
      snprintf(line, sizeof(line), "  %9.1f s  core %u  %s\n", t.ms / 1000.0, (unsigned)t.core, t.txt);
      lastTrail += line;
      lastTrailEndMs = t.ms;
    }
    lastTrailMainMs = trailMem.mainMs;
  }
  trailMem.magic = TRAIL_MAGIC;
  trailMem.pos = 0;
  trailMem.mainMs = 0;
}

// ---------- System messages into the log ----------
int sysLogHook(const char *fmt, va_list args) {
  char line[200];
  va_list copy;
  va_copy(copy, args);
  int n = vsnprintf(line, sizeof(line), fmt, copy);
  va_end(copy);
  if (n > 0) {
    const char *p = line;
    while (*p == '\033') { while (*p && *p != 'm') p++; if (*p) p++; }   // skip color codes
    if ((p[0] == 'E' || p[0] == 'W') && p[1] == ' ' && p[2] == '(') {
      if (p[0] == 'E') sysErrCount++;
      int len = strlen(p);
      portENTER_CRITICAL(&sysLogMux);
      if (sysLogLen + len + 1 < (int)sizeof(sysLogBuf)) {
        memcpy(sysLogBuf + sysLogLen, p, len);
        sysLogLen += len;
        if (sysLogBuf[sysLogLen - 1] != '\n') sysLogBuf[sysLogLen++] = '\n';
      }
      portEXIT_CRITICAL(&sysLogMux);
    }
  }
  return oldVprintf ? oldVprintf(fmt, args) : vprintf(fmt, args);
}

void sysLogFlush() {
  if (sysLogLen == 0) return;
  static char copy[sizeof(sysLogBuf) + 1];
  int len;
  portENTER_CRITICAL(&sysLogMux);
  len = sysLogLen;
  memcpy(copy, sysLogBuf, len);
  sysLogLen = 0;
  portEXIT_CRITICAL(&sysLogMux);
  copy[len] = 0;
  char *line = copy;
  while (*line) {
    char *end = strchr(line, '\n');
    if (end) *end = 0;
    char *esc = strchr(line, '\033');
    if (esc) *esc = 0;
    if (*line) logLine(String("System: ") + line);
    if (!end) break;
    line = end + 1;
  }
}

// ---------- Board information ----------
String resetReasonText(int r) {
  switch (r) {
    case ESP_RST_POWERON:   return "power on";
    case ESP_RST_SW:        return "restart by the sketch";
    case ESP_RST_PANIC:     return "CRASH (software error / exception)";
    case ESP_RST_INT_WDT:   return "CRASH (interrupt watchdog)";
    case ESP_RST_TASK_WDT:  return "CRASH (task watchdog - something hung)";
    case ESP_RST_WDT:       return "CRASH (watchdog)";
    case ESP_RST_BROWNOUT:  return "power dipped too low (brownout)";
    case ESP_RST_DEEPSLEEP: return "wake from deep sleep";
    case ESP_RST_EXT:       return "reset pin";
    case ESP_RST_USB:       return "reset by USB";
    default:                return "other (" + String(r) + ")";
  }
}

// Short name for the restart test table
const char *resetShort(int r) {
  switch (r) {
    case ESP_RST_POWERON:  return "power on";
    case ESP_RST_SW:       return "software restart";
    case ESP_RST_PANIC:    return "crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:      return "watchdog";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_EXT:      return "reset pin";
    case ESP_RST_USB:      return "USB reset";
    default:               return "other";
  }
}

bool isCrashReason(int r) {
  return r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT || r == ESP_RST_BROWNOUT;
}

String memoryText() {
  char b[240];
  snprintf(b, sizeof(b), "internal free %u (largest block %u, lowest ever %u), DMA free %u (largest %u), PSRAM free %u of %u (largest %u)",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
  return String(b);
}

// Real size of the PSRAM chip (0 when it was not found at this start)
uint32_t psramChipSize() {
  if (!psramFound()) return 0;
  return (uint32_t)esp_psram_get_size();
}

// Real size of the flash chip (read from the chip), and the size set in Tools > Flash Size
uint32_t flashChipSize() {
  static uint32_t sz = 0;                       // read from the chip once (setup), then kept: no flash access per web request
  if (sz) return sz;
  uint32_t v = 0;
  if (esp_flash_get_physical_size(esp_flash_default_chip, &v) != ESP_OK) v = 0;
  sz = v;
  return sz;
}

// A number for JSON: "nan" or "inf" would make the whole reply unreadable for the web page
String jnum(float v, int decimals) {
  if (isnan(v) || isinf(v)) return "0";
  return String(v, decimals);
}

String coreVersionText() {
  return String("Arduino core ") + ESP_ARDUINO_VERSION_MAJOR + "." + ESP_ARDUINO_VERSION_MINOR + "." + ESP_ARDUINO_VERSION_PATCH +
         ", ESP-IDF " + esp_get_idf_version();
}

bool coreDumpPartition() {
  return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL) != NULL;
}

// Name of this sketch's .elf file, for the addr2line command (from __FILE__: ".../test_ver1.ino.cpp")
String elfName() {
  String f = __FILE__;
  int sl = f.lastIndexOf('/');
  if (sl < 0) sl = f.lastIndexOf('\\');
  if (sl >= 0) f = f.substring(sl + 1);
  if (f.endsWith(".cpp")) f = f.substring(0, f.length() - 4);
  if (!f.endsWith(".ino")) f = "board_health_test.ino";
  return f + ".elf";
}

String addr2lineCmd(const String &addrs) {
  return "~/.arduino15/packages/esp32/tools/esp-x32/2601/bin/xtensa-esp32s3-elf-addr2line -pfiaC -e /tmp/arduino_build_*/" +
         elfName() + " " + addrs;
}

const char *excName(uint32_t c) {
  switch (c) {
    case 0:  return "IllegalInstruction";
    case 2:  return "InstructionFetchError";
    case 3:  return "LoadStoreError";
    case 6:  return "IntegerDivideByZero";
    case 9:  return "LoadStoreAlignment";
    case 20: return "InstFetchProhibited";
    case 28: return "LoadProhibited (bad pointer read)";
    case 29: return "StoreProhibited (bad pointer write)";
    default: return "see the Xtensa exception list";
  }
}

// Reads the crash summary the system saved in flash at the last crash (then erases it, so it is shown once)
String coreDumpRead(String &addrs) {
  addrs = "";
#if defined(HAVE_COREDUMP_H) && defined(CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH) && defined(CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF)
  size_t at = 0, sz = 0;
  if (esp_core_dump_image_get(&at, &sz) != ESP_OK || sz == 0) return "";
  esp_core_dump_summary_t *s = (esp_core_dump_summary_t *)malloc(sizeof(esp_core_dump_summary_t));
  if (!s) return "";
  String t;
  if (esp_core_dump_get_summary(s) == ESP_OK) {
    s->exc_task[sizeof(s->exc_task) - 1] = 0;
    t = String("task \"") + s->exc_task + "\", PC " + hex32(s->exc_pc);
#if CONFIG_IDF_TARGET_ARCH_XTENSA
    t += ", exception cause " + String((unsigned)s->ex_info.exc_cause) + " " + excName(s->ex_info.exc_cause) +
         ", address " + hex32(s->ex_info.exc_vaddr);
#endif
    addrs = hex32(s->exc_pc);
    uint32_t depth = s->exc_bt_info.depth;
    if (depth > 16) depth = 16;
    for (uint32_t i = 0; i < depth; i++) addrs += " " + hex32(s->exc_bt_info.bt[i]);
    t += "; backtrace " + addrs + (s->exc_bt_info.corrupted ? " (backtrace damaged)" : "");
  } else {
    t = "a core dump is stored in flash but its summary could not be read";
  }
  free(s);
  esp_core_dump_image_erase();
  return t;
#else
  return "";
#endif
}

// ---------- Saved test record (NVS) ----------
bool recSave() {
  if (prefsMutex) xSemaphoreTake(prefsMutex, portMAX_DELAY);
  bool ok = prefs.putBytes("rec", &R, sizeof(R)) == sizeof(R);
  if (prefsMutex) xSemaphoreGive(prefsMutex);
  if (!ok) Serial.println("ERROR: the test record could not be saved in NVS");
  return ok;
}

void crashSave() {
  if (prefsMutex) xSemaphoreTake(prefsMutex, portMAX_DELAY);
  if (crashText.length()) prefs.putString("crash", crashText);
  else prefs.remove("crash");
  if (prefsMutex) xSemaphoreGive(prefsMutex);
}

void recLoad() {
  memset(&R, 0, sizeof(R));
  if (prefs.getBytesLength("rec") == sizeof(R)) prefs.getBytes("rec", &R, sizeof(R));
  if (R.magic != REC_MAGIC) { memset(&R, 0, sizeof(R)); R.curStage = 255; }
  crashText = prefs.getString("crash", "");
}

// Counts every start since this firmware was installed: how often PSRAM was missing (also after power-on)
void lifeUpdate(int why, bool ps) {
  Preferences lp;
  lp.begin("life", false);
  lifeBoots = lp.getUInt("boots", 0) + 1;
  lifePon = lp.getUInt("pon", 0) + (why == ESP_RST_POWERON ? 1 : 0);
  lifeMiss = lp.getUInt("miss", 0) + (ps ? 0 : 1);
  lifeMissPon = lp.getUInt("misspon", 0) + ((!ps && why == ESP_RST_POWERON) ? 1 : 0);
  lifeCrash = lp.getUInt("crash", 0) + (isCrashReason(why) ? 1 : 0);
  lp.putUInt("boots", lifeBoots);
  lp.putUInt("pon", lifePon);
  lp.putUInt("miss", lifeMiss);
  lp.putUInt("misspon", lifeMissPon);
  lp.putUInt("crash", lifeCrash);
  lp.end();
}

String lifeText() {
  return String(lifeBoots) + " (" + lifePon + " power-on) · PSRAM missing " + lifeMiss + " time(s)" +
         (lifeMiss ? " (" + String(lifeMissPon) + " after power-on)" : String("")) + " · crashes " + lifeCrash;
}

// ---------- CPU load (monitor task) ----------
void cpuSample() {
  static uint32_t lastIdle[2] = { 0, 0 }, lastWall = 0;
  static bool primed = false;
  static int tempTick = 0;
  uint32_t now = (uint32_t)esp_timer_get_time();
  uint32_t idle[2] = { (uint32_t)ulTaskGetIdleRunTimeCounterForCore(0), (uint32_t)ulTaskGetIdleRunTimeCounterForCore(1) };
  if (primed) {
    uint32_t wall = now - lastWall;
    if (wall > 0) {
      for (int c = 0; c < 2; c++) {
        uint64_t idlePct = (uint64_t)(uint32_t)(idle[c] - lastIdle[c]) * 100 / wall;
        cpuLoad[c] = idlePct >= 100 ? 0 : (int)(100 - idlePct);
      }
    }
  }
  lastIdle[0] = idle[0];
  lastIdle[1] = idle[1];
  lastWall = now;
  primed = true;
  if (tempTick-- <= 0) {
    tempTick = 4;
    chipTemp = temperatureRead();
  }
}

// ---------- Test building blocks ----------
static inline uint32_t xs32(uint32_t r) {
  r ^= r << 13;
  r ^= r >> 17;
  r ^= r << 5;
  return r;
}

// Gives the other tasks on this core a moment (keeps the idle task and its watchdog happy)
void yieldTick(uint32_t &t) {
  uint32_t now = millis();
  if (now - t >= 15) {
    vTaskDelay(1);
    t = millis();
  }
}

bool timeLeft(uint32_t deadline) {
  return (int32_t)(deadline - millis()) > 0;
}

// Integer workout: shifts, multiplies, adds and divides; the answer is known (GOLD_INT)
uint32_t intMix(uint32_t seed, uint32_t n) {
  uint32_t a = seed, b = 0x9E3779B9u, c = 0;
  for (uint32_t i = 0; i < n; i++) {
    a ^= a << 13; a ^= a >> 17; a ^= a << 5;
    b = b * 1664525u + 1013904223u;
    c += (a ^ b) * (i | 1u);
    c = (c << 7) | (c >> 25);
    c ^= a / ((b & 0xFFFFu) | 1u);
  }
  return c ^ a ^ b;
}

// Counts the primes below limit (odd numbers only, one bit each); bits needs limit/16 + 1 bytes
int sieveCount(uint32_t limit, uint8_t *bits) {
  uint32_t nOdd = limit / 2;
  memset(bits, 0, (nOdd + 7) / 8);
  for (uint32_t i = 1; (2 * i + 1) * (2 * i + 1) < limit; i++)
    if (!(bits[i >> 3] & (1 << (i & 7))))
      for (uint32_t j = (2 * i + 1) * (2 * i + 1) / 2; j < nOdd; j += 2 * i + 1) bits[j >> 3] |= 1 << (j & 7);
  int c = 1;                            // the prime 2
  for (uint32_t i = 1; i < nOdd; i++)
    if (!(bits[i >> 3] & (1 << (i & 7)))) c++;
  return c;
}

float floatSum() {
  float s = 0;
  for (int k = 20000; k >= 1; k--) s += 1.0f / ((float)k * (float)k);
  return s;
}

// Largest error of sin^2 + cos^2 = 1 and sqrt(x)^2 = x in double (done in software on this chip)
double doubleCheck() {
  double worst = 0;
  for (int i = 1; i <= 200; i++) {
    double x = i * 0.0314159;
    double s = sin(x), c = cos(x);
    double e1 = fabs(s * s + c * c - 1.0);
    double r = sqrt(x);
    double e2 = fabs(r * r - x) / x;
    if (e1 > worst) worst = e1;
    if (e2 > worst) worst = e2;
  }
  return worst;
}

// ChaCha20 (RFC 8439), the cipher WireGuard uses; done in software here
void chachaBlock(const uint32_t key[8], uint32_t counter, const uint32_t nonce[3], uint8_t out[64]) {
  uint32_t s[16] = { 0x61707865, 0x3320646e, 0x79622d32, 0x6b206574, key[0], key[1], key[2], key[3],
                     key[4], key[5], key[6], key[7], counter, nonce[0], nonce[1], nonce[2] };
  uint32_t x[16];
  memcpy(x, s, sizeof(x));
  for (int i = 0; i < 10; i++) {
    CHACHA_QR(x[0], x[4], x[8], x[12]) CHACHA_QR(x[1], x[5], x[9], x[13])
    CHACHA_QR(x[2], x[6], x[10], x[14]) CHACHA_QR(x[3], x[7], x[11], x[15])
    CHACHA_QR(x[0], x[5], x[10], x[15]) CHACHA_QR(x[1], x[6], x[11], x[12])
    CHACHA_QR(x[2], x[7], x[8], x[13]) CHACHA_QR(x[3], x[4], x[9], x[14])
  }
  for (int i = 0; i < 16; i++) {
    uint32_t v = x[i] + s[i];
    out[4 * i] = v; out[4 * i + 1] = v >> 8; out[4 * i + 2] = v >> 16; out[4 * i + 3] = v >> 24;
  }
}

void chachaXor(const uint32_t key[8], const uint32_t nonce[3], uint32_t counter, uint8_t *buf, size_t len) {
  uint8_t ks[64];
  for (size_t off = 0; off < len; off += 64) {
    chachaBlock(key, counter++, nonce, ks);
    size_t n = len - off < 64 ? len - off : 64;
    for (size_t i = 0; i < n; i++) buf[off + i] ^= ks[i];
  }
}

// The RFC 8439 key (00 01 02 ... 1f) and nonce (00 00 00 09 00 00 00 4a 00 00 00 00)
void chachaTestKey(uint32_t key[8], uint32_t nonce[3]) {
  uint8_t kb[32], nb[12] = { 0, 0, 0, 9, 0, 0, 0, 0x4a, 0, 0, 0, 0 };
  for (int i = 0; i < 32; i++) kb[i] = i;
  memcpy(key, kb, 32);
  memcpy(nonce, nb, 12);
}

bool sha256buf(const uint8_t *d, size_t n, uint8_t out[32]) {
  mbedtls_sha256_context c;
  mbedtls_sha256_init(&c);
  int r = mbedtls_sha256_starts(&c, 0);
  if (!r) r = mbedtls_sha256_update(&c, d, n);
  if (!r) r = mbedtls_sha256_finish(&c, out);
  mbedtls_sha256_free(&c);
  return r == 0;
}

// ---------- Memory test kernels ----------
// Notes a wrong value; reads the address once more, which tells a read error (right the second time)
// from a stored error (wrong again). The first 8 per test go to the log.
void memErrNote(MemErr &e, const char *test, volatile void *addr, uint32_t exp, uint32_t got, int width) {
  uint32_t again;
  if (width == 8) again = *(volatile uint8_t *)addr;
  else if (width == 16) again = *(volatile uint16_t *)addr;
  else again = *(volatile uint32_t *)addr;
  e.count++;
  if (e.count == 1) {
    e.addr = (uint32_t)(uintptr_t)addr;
    e.exp = exp;
    e.got = got;
    e.again = again;
    e.width = width;
    strncpy(e.test, test, sizeof(e.test) - 1);
    e.test[sizeof(e.test) - 1] = 0;
  }
  if (e.count <= 8) {
    int w = width / 4;
    logF("ERROR memory: %s at 0x%08X (%d-bit, core %d): expected 0x%0*X, read 0x%0*X, read again 0x%0*X (%s)",
         test, (unsigned)(uintptr_t)addr, width, (int)xPortGetCoreID(), w, (unsigned)exp, w, (unsigned)got, w, (unsigned)again,
         again == exp ? "right the second time: a read error" : "still wrong: the stored value is damaged");
  }
}

String memErrText(const MemErr &e) {
  if (!e.count) return "";
  int w = e.width / 4;
  char b[200];
  snprintf(b, sizeof(b), "first error: %s at 0x%08X (%d-bit) expected 0x%0*X, read 0x%0*X, read again 0x%0*X",
           e.test, (unsigned)e.addr, (int)e.width, w, (unsigned)e.exp, w, (unsigned)e.got, w, (unsigned)e.again);
  return String(b);
}

static inline uint32_t patWord(int kind, size_t i, volatile uint32_t *p, uint32_t seed, uint32_t &r) {
  switch (kind) {
    case 0: return 0;
    case 1: return 0xFFFFFFFFu;
    case 2: return 0x55555555u;
    case 3: return 0xAAAAAAAAu;
    case 4: return 1u << ((i + seed) & 31);
    case 5: return ~(1u << ((i + seed) & 31));
    case 6: return (uint32_t)(uintptr_t)(p + i);
    case 7: return ~(uint32_t)(uintptr_t)(p + i);
    default: r = xs32(r); return r;
  }
}

// One 32-bit pattern over the whole buffer: write everything, then read everything back.
// Returns false when the test was stopped.
bool memPass32(volatile uint32_t *p, size_t words, int kind, uint32_t seed, MemErr &e, uint32_t &tick) {
  uint32_t r = seed | 1;
  for (size_t i = 0; i < words; i++) {
    p[i] = patWord(kind, i, p, seed, r);
    if ((i & 0x3FFF) == 0) { yieldTick(tick); if (testAbort) return false; }
  }
  r = seed | 1;
  for (size_t i = 0; i < words; i++) {
    uint32_t v = patWord(kind, i, p, seed, r), g = p[i];
    if (g != v) memErrNote(e, PAT_NAME[kind], p + i, v, g, 32);
    if ((i & 0x3FFF) == 0) { yieldTick(tick); if (testAbort) return false; }
  }
  return true;
}

// Byte writes and reads
bool memPass8(volatile uint8_t *p, size_t n, uint32_t seed, MemErr &e, uint32_t &tick) {
  for (size_t i = 0; i < n; i++) {
    p[i] = (uint8_t)(i * 31u + seed * 7u + (i >> 11));
    if ((i & 0xFFFF) == 0) { yieldTick(tick); if (testAbort) return false; }
  }
  for (size_t i = 0; i < n; i++) {
    uint8_t v = (uint8_t)(i * 31u + seed * 7u + (i >> 11)), g = p[i];
    if (g != v) memErrNote(e, "bytes (8-bit)", p + i, v, g, 8);
    if ((i & 0xFFFF) == 0) { yieldTick(tick); if (testAbort) return false; }
  }
  return true;
}

// 16-bit writes and reads
bool memPass16(volatile uint16_t *p, size_t n, uint32_t seed, MemErr &e, uint32_t &tick) {
  for (size_t i = 0; i < n; i++) {
    p[i] = (uint16_t)(i * 40503u + seed);
    if ((i & 0x7FFF) == 0) { yieldTick(tick); if (testAbort) return false; }
  }
  for (size_t i = 0; i < n; i++) {
    uint16_t v = (uint16_t)(i * 40503u + seed), g = p[i];
    if (g != v) memErrNote(e, "half-words (16-bit)", p + i, v, g, 16);
    if ((i & 0x7FFF) == 0) { yieldTick(tick); if (testAbort) return false; }
  }
  return true;
}

// Written as 32-bit words, read back as single bytes (checks the byte lanes)
bool memPassMixed(volatile uint32_t *p, size_t words, uint32_t seed, MemErr &e, uint32_t &tick) {
  for (size_t i = 0; i < words; i++) {
    p[i] = (uint32_t)(uintptr_t)(p + i) ^ seed;
    if ((i & 0x3FFF) == 0) { yieldTick(tick); if (testAbort) return false; }
  }
  volatile uint8_t *b = (volatile uint8_t *)p;
  for (size_t i = 0; i < words; i++) {
    uint32_t v = (uint32_t)(uintptr_t)(p + i) ^ seed;
    for (int k = 0; k < 4; k++) {
      uint8_t want = (uint8_t)(v >> (8 * k)), g = b[4 * i + k];
      if (g != want) memErrNote(e, "32-bit write, byte read", b + 4 * i + k, want, g, 8);
    }
    if ((i & 0x3FFF) == 0) { yieldTick(tick); if (testAbort) return false; }
  }
  return true;
}

// All patterns once over a buffer; returns false when stopped
bool memFullPass(uint8_t *buf, size_t n, uint32_t seed, MemErr &e, uint32_t &tick, const char *what, int passNo) {
  volatile uint32_t *p = (volatile uint32_t *)buf;
  size_t words = n / 4;
  for (int k = 0; k < PAT_KINDS; k++) {
    trail("%s p%d %s", what, passNo, PAT_NAME[k]);
    if (!memPass32(p, words, k, seed, e, tick)) return false;
  }
  trail("%s p%d 16-bit", what, passNo);
  if (!memPass16((volatile uint16_t *)buf, n / 2, seed, e, tick)) return false;
  trail("%s p%d 8-bit", what, passNo);
  if (!memPass8((volatile uint8_t *)buf, n, seed, e, tick)) return false;
  trail("%s p%d mixed", what, passNo);
  if (!memPassMixed(p, words, seed, e, tick)) return false;
  return true;
}

// Compares two areas; every differing word counts as an error (after a memcmp found a difference)
void cmpFind(const uint8_t *a, const uint8_t *want, size_t n, MemErr &e, const char *test) {
  for (size_t i = 0; i < n; i++)
    if (a[i] != want[i]) memErrNote(e, test, (volatile void *)(a + i), want[i], a[i], 8);
}

// Fills with the random sequence of seed, and checks it
void rndFill(uint32_t *p, size_t words, uint32_t seed, uint32_t &tick) {
  uint32_t r = seed | 1;
  for (size_t i = 0; i < words; i++) {
    r = xs32(r);
    p[i] = r;
    if ((i & 0x3FFF) == 0) yieldTick(tick);
  }
}

void rndCheck(volatile uint32_t *p, size_t words, uint32_t seed, MemErr &e, const char *test, uint32_t &tick) {
  uint32_t r = seed | 1;
  for (size_t i = 0; i < words; i++) {
    r = xs32(r);
    uint32_t g = p[i];
    if (g != r) memErrNote(e, test, p + i, r, g, 32);
    if ((i & 0x3FFF) == 0) yieldTick(tick);
  }
}

// ---------- Workers (tasks pinned to one core) ----------
void cpuErr(CpuJob *j, const char *fmt, ...) {
  char b[110];
  va_list a;
  va_start(a, fmt);
  vsnprintf(b, sizeof(b), fmt, a);
  va_end(a);
  j->errors++;
  if (!j->first[0]) snprintf(j->first, sizeof(j->first), "core %d: %s", j->core, b);
  if (j->errors <= 5) logF("ERROR CPU core %d, round %u: %s", j->core, (unsigned)j->rounds, b);
}

void cpuWorker(void *arg) {
  CpuJob *j = (CpuJob *)arg;
  uint8_t *bits = (uint8_t *)heap_caps_malloc(31260, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  uint8_t *buf = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  uint8_t *enc = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!bits || !buf || !enc) {
    cpuErr(j, "not enough internal RAM for the CPU test");
  } else {
    for (int i = 0; i < 4096; i++) buf[i] = (uint8_t)(i * 7 + (i >> 8));
    uint32_t key[8], nonce[3];
    chachaTestKey(key, nonce);
    do {
      if (j->rounds % 25 == 0) trail("cpu core%d round %u", j->core, (unsigned)j->rounds);
      uint32_t v = intMix(12345, 200000);
      if (v != GOLD_INT) cpuErr(j, "integer result 0x%08X, expected 0x%08X", (unsigned)v, (unsigned)GOLD_INT);
      int pc = sieveCount(500000, bits);
      if (pc != GOLD_PRIMES) cpuErr(j, "found %d primes below 500000, expected %d", pc, GOLD_PRIMES);
      float fs = floatSum();
      uint32_t fb;
      memcpy(&fb, &fs, 4);
      if (j->rounds == 0) j->floatBits = fb;
      else if (fb != j->floatBits) cpuErr(j, "float sum changed: 0x%08X now, 0x%08X in round 1", (unsigned)fb, (unsigned)j->floatBits);
      if (fabsf(fs - GOLD_FSUM) > 1e-5f) cpuErr(j, "float sum %.7f, expected %.7f", fs, GOLD_FSUM);
      double de = doubleCheck();
      if (de > 1e-12) cpuErr(j, "double math (sin, cos, sqrt) off by %.3g", de);
      uint8_t blk[64];
      chachaBlock(key, 1, nonce, blk);
      if (memcmp(blk, GOLD_CHACHA, 64) != 0) cpuErr(j, "ChaCha20 test vector wrong");
      memcpy(enc, buf, 4096);
      chachaXor(key, nonce, j->rounds, enc, 4096);
      chachaXor(key, nonce, j->rounds, enc, 4096);
      if (memcmp(enc, buf, 4096) != 0) cpuErr(j, "ChaCha20 encrypt + decrypt did not give the data back");
      uint8_t h[32];
      if (!sha256buf(buf, 4096, h) || memcmp(h, GOLD_SHA, 32) != 0) cpuErr(j, "SHA-256 of the test data wrong");
      j->rounds++;
      vTaskDelay(1);
    } while (!testAbort && timeLeft(j->deadline));
  }
  free(bits);
  free(buf);
  free(enc);
  j->done = true;
  vTaskDelete(NULL);
}

void benchWorker(void *arg) {
  BenchJob *j = (BenchJob *)arg;
  uint8_t *b = (uint8_t *)heap_caps_malloc(16384, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (b) {
    for (int i = 0; i < 16384; i++) b[i] = (uint8_t)i;
    uint32_t key[8], nonce[3];
    chachaTestKey(key, nonce);
    trail("bench core%d chacha", j->core);
    int64_t act = 0;
    uint64_t bytes = 0;
    while (act < 1500000) {                      // ChaCha20 in software
      int64_t t0 = esp_timer_get_time();
      chachaXor(key, nonce, 1, b, 16384);
      act += esp_timer_get_time() - t0;
      bytes += 16384;
      vTaskDelay(1);
    }
    j->res[0] = bytes / (act / 1e6) / 1048576.0;
    trail("bench core%d sha256", j->core);
    act = 0;
    bytes = 0;
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    while (act < 1500000) {                      // SHA-256 with the hardware engine
      int64_t t0 = esp_timer_get_time();
      mbedtls_sha256_update(&c, b, 16384);
      act += esp_timer_get_time() - t0;
      bytes += 16384;
      vTaskDelay(1);
    }
    uint8_t h[32];
    mbedtls_sha256_finish(&c, h);
    mbedtls_sha256_free(&c);
    j->res[1] = bytes / (act / 1e6) / 1048576.0;
    trail("bench core%d int", j->core);
    act = 0;
    uint64_t loops = 0;
    volatile uint32_t sink = 0;
    while (act < 1500000) {                      // integer
      int64_t t0 = esp_timer_get_time();
      sink += intMix((uint32_t)loops, 20000);
      act += esp_timer_get_time() - t0;
      loops += 20000;
      vTaskDelay(1);
    }
    j->res[2] = loops / (act / 1e6) / 1e6;
    trail("bench core%d float", j->core);
    act = 0;
    loops = 0;
    volatile float fsink = 0;
    while (act < 1500000) {                      // float: 4 operations per loop
      int64_t t0 = esp_timer_get_time();
      float a = 1.0001f, m = 0.9999f, c2 = 0.5f;
      for (int k = 0; k < 50000; k++) {
        a = a * m + c2;
        c2 = c2 * 0.999f + a * 1e-6f;
      }
      fsink += a + c2;
      act += esp_timer_get_time() - t0;
      loops += 50000;
      vTaskDelay(1);
    }
    j->res[3] = loops * 4 / (act / 1e6) / 1e6;
    (void)sink;
    (void)fsink;
    free(b);
  }
  j->done = true;
  vTaskDelete(NULL);
}

// PSRAM copy load: PSRAM to PSRAM, through internal RAM, odd addresses, overlapping moves - all checked
void psCopyWorker(void *arg) {
  PsJob *j = (PsJob *)arg;
  size_t n = j->bytes;
  uint8_t *src = (uint8_t *)heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
  uint8_t *dst = (uint8_t *)heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
  uint8_t *ib = (uint8_t *)heap_caps_malloc(16384, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!src || !dst || !ib) {
    j->allocFail = true;
  } else {
    size_t words = n / 4;
    uint32_t tick = millis(), seed = 0x1234567u * (j->core + 1);
    while (!testAbort && timeLeft(j->deadline)) {
      seed = seed * 1103515245u + 12345u;
      if (j->rounds % 10 == 0) trail("copy core%d round %u", j->core, (unsigned)j->rounds);
      int64_t t0 = esp_timer_get_time();
      rndFill((uint32_t *)src, words, seed, tick);
      memcpy(dst, src, n);                                            // 1: PSRAM to PSRAM
      rndCheck((volatile uint32_t *)dst, words, seed, j->err, "copy PSRAM to PSRAM", tick);
      memset(dst, 0, n);
      for (size_t off = 0; off < n; off += 16384) {                   // 2: through internal RAM, back to front
        size_t at = n - 16384 - off;
        memcpy(ib, src + at, 16384);
        memcpy(dst + at, ib, 16384);
        if (((off >> 14) & 15) == 0) yieldTick(tick);
      }
      rndCheck((volatile uint32_t *)dst, words, seed, j->err, "copy through internal RAM", tick);
      memcpy(dst + 1, src + 3, n - 4);                                // 3: odd addresses
      if (memcmp(dst + 1, src + 3, n - 4) != 0) cmpFind(dst + 1, src + 3, n - 4, j->err, "copy at odd addresses");
      yieldTick(tick);
      memcpy(dst, src, n);                                            // 4: overlapping move
      memmove(dst + 64, dst, n - 64);
      if (memcmp(dst + 64, src, n - 64) != 0) cmpFind(dst + 64, src, n - 64, j->err, "overlapping move");
      rndCheck((volatile uint32_t *)src, words, seed, j->err, "source block kept", tick);   // the source must not change
      j->activeUs += esp_timer_get_time() - t0;
      j->moved += (uint64_t)n * 5;
      j->rounds++;
      vTaskDelay(1);
    }
  }
  free(src);
  free(dst);
  free(ib);
  j->done = true;
  vTaskDelete(NULL);
}

// PSRAM write/read load: random data and fixed patterns over a block, checked every round
void psVerifyWorker(void *arg) {
  PsJob *j = (PsJob *)arg;
  size_t n = j->bytes;
  uint8_t *buf = (uint8_t *)heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
  if (!buf) {
    j->allocFail = true;
  } else {
    size_t words = n / 4;
    uint32_t tick = millis(), seed = 0xC0FFEEu + j->core;
    while (!testAbort && timeLeft(j->deadline)) {
      seed = xs32(seed + 0x9E37);
      if (j->rounds % 5 == 0) trail("verify core%d round %u", j->core, (unsigned)j->rounds);
      int64_t t0 = esp_timer_get_time();
      rndFill((uint32_t *)buf, words, seed, tick);
      rndCheck((volatile uint32_t *)buf, words, seed, j->err, "random data under load", tick);
      int kind = (j->rounds & 1) ? 2 : 3;                             // 0x55555555 / 0xAAAAAAAA
      if (!memPass32((volatile uint32_t *)buf, words, kind, seed, j->err, tick)) break;
      j->activeUs += esp_timer_get_time() - t0;
      j->moved += (uint64_t)n * 4;
      j->rounds++;
      vTaskDelay(1);
    }
  }
  free(buf);
  j->done = true;
  vTaskDelete(NULL);
}

// Downloads the test files again and again; each file's SHA-256 must be the same every time
// (TCP already checks the data on the wire, so a different result means memory damage on the board)
void dlTask(void *arg) {
  DlJob *j = (DlJob *)arg;
  const char *urls[3] = { DL_URL1, DL_URL2, DL_URL3 };
  uint8_t ref[3][32];
  int32_t refLen[3] = { -1, -1, -1 };
  int u = 0, failRow = 0;
  const size_t BUFSZ = 32768;
  uint8_t *buf = (uint8_t *)heap_caps_malloc(BUFSZ, MALLOC_CAP_SPIRAM);   // received data passes through PSRAM
  if (!buf) buf = (uint8_t *)malloc(BUFSZ);
  if (!buf) {
    snprintf(j->note, sizeof(j->note), "no memory for the download buffer");
    j->done = true;
    vTaskDelete(NULL);
    return;
  }
  while (!testAbort && timeLeft(j->deadline)) {
    if (WiFi.status() != WL_CONNECTED) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
    trail("dl %d start (%u ok)", u + 1, (unsigned)j->ok);
    WiFiClient cl;                              // declared first, so it is still there when http is cleaned up
    HTTPClient http;
    http.setConnectTimeout(6000);
    http.setTimeout(10000);
    http.useHTTP10(true);
    bool good = false;
    uint32_t t0 = millis();
    int32_t got = 0, len = -1;
    if (http.begin(cl, urls[u])) {
      int code = http.GET();
      if (code == 200) {
        len = http.getSize();
        auto *s = http.getStreamPtr();
        mbedtls_sha256_context c;
        mbedtls_sha256_init(&c);
        mbedtls_sha256_starts(&c, 0);
        uint32_t last = millis();
        while (http.connected() && (len < 0 || got < len) && !testAbort && timeLeft(j->deadline)) {
          int av = s->available();
          if (av > 0) {
            int n = s->readBytes(buf, av > (int)BUFSZ ? BUFSZ : av);
            if (n > 0) {
              mbedtls_sha256_update(&c, buf, n);
              got += n;
              j->bytes += n;
              dlLive += n;
              last = millis();
            }
          } else {
            if (millis() - last > 15000) { logF("Download %d: no data for 15 s - giving up on this one", u + 1); break; }
            vTaskDelay(1);
          }
        }
        uint8_t h[32];
        mbedtls_sha256_finish(&c, h);
        mbedtls_sha256_free(&c);
        if (len > 0 && got == len) {
          good = true;
          j->ok++;
          if (refLen[u] < 0) {
            memcpy(ref[u], h, 32);
            refLen[u] = len;
            logF("Download %d: %s complete, %ld bytes in %.1f s (%.1f Mbit/s), SHA-256 %02x%02x%02x%02x... kept to compare",
                 u + 1, urls[u], (long)len, (millis() - t0) / 1000.0, len * 8.0 / ((millis() - t0 + 1) * 1000.0), h[0], h[1], h[2], h[3]);
          } else if (refLen[u] == len && memcmp(ref[u], h, 32) != 0) {
            j->bad++;
            logF("ERROR download %d: same file, different SHA-256 (%02x%02x%02x%02x... instead of %02x%02x%02x%02x...) - data damaged inside the board",
                 u + 1, h[0], h[1], h[2], h[3], ref[u][0], ref[u][1], ref[u][2], ref[u][3]);
            trail("DL HASH MISMATCH %d", u + 1);
          } else {
            logF("Download %d: %ld bytes in %.1f s (%.1f Mbit/s), SHA-256 the same as before", u + 1, (long)len,
                 (millis() - t0) / 1000.0, len * 8.0 / ((millis() - t0 + 1) * 1000.0));
          }
        } else if (!testAbort && timeLeft(j->deadline)) {
          logF("Download %d: stopped after %ld of %ld bytes", u + 1, (long)got, (long)len);
        }
      } else {
        logF("Download %d: %s answered %d (%s)", u + 1, urls[u], code, http.errorToString(code).c_str());
      }
      http.end();
    } else {
      logF("Download %d: cannot start %s", u + 1, urls[u]);
    }
    j->activeMs += millis() - t0;
    if (good) failRow = 0;
    else if (!testAbort && timeLeft(j->deadline)) {
      j->fail++;
      if (++failRow >= 2) {                     // this server does not work: try the next one
        failRow = 0;
        u = (u + 1) % 3;
        logF("Download: moving to test file %d (%s)", u + 1, urls[u]);
      }
      vTaskDelay(pdMS_TO_TICKS(2000));
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  free(buf);
  j->done = true;
  vTaskDelete(NULL);
}

// Waits until the workers are done (or gives up 60 s after the time ran out: a worker that hangs)
bool waitJobs(volatile bool *d0, volatile bool *d1, volatile bool *d2, uint32_t deadline) {
  while (!((!d0 || *d0) && (!d1 || *d1) && (!d2 || *d2))) {
    vTaskDelay(pdMS_TO_TICKS(100));
    if ((int32_t)(millis() - deadline) > 60000) return false;
  }
  return true;
}

// ---------- The stages ----------
void stageInfo(StageRes &s, uint32_t budget) {
  (void)budget;
  uint32_t ps = psramChipSize(), fl = flashChipSize(), flSet = ESP.getFlashChipSize();
  unsigned mhz = getCpuFrequencyMhz();
  String d = String(ESP.getChipModel()) + " rev " + ESP.getChipRevision() + ", " + ESP.getChipCores() + " cores, " + mhz + " MHz";
  d += " · flash " + sizeText(fl) + (fl != flSet ? " (Tools > Flash Size says " + sizeText(flSet) + ")" : String(""));
  d += " · PSRAM " + (ps ? sizeText(ps) : String("NOT FOUND"));
  d += " · core dump partition " + String(coreDumpPartition() ? "yes" : "no");
  uint8_t st = ST_PASS;
  if (!ps) { st = ST_FAIL; d += " · FAIL: no PSRAM at this start"; s.errors++; }
  else if (EXPECT_PSRAM_MB && ps != (uint32_t)EXPECT_PSRAM_MB * 1048576UL) { st = ST_FAIL; d += " · FAIL: PSRAM should be " + String(EXPECT_PSRAM_MB) + " MB"; s.errors++; }
  if (EXPECT_FLASH_MB && fl && fl != (uint32_t)EXPECT_FLASH_MB * 1048576UL) { if (st == ST_PASS) st = ST_WARN; d += " · flash should be " + String(EXPECT_FLASH_MB) + " MB"; }
  if (EXPECT_CPU_MHZ && mhz != EXPECT_CPU_MHZ) { if (st == ST_PASS) st = ST_WARN; d += " · CPU should run at " + String(EXPECT_CPU_MHZ) + " MHz"; }
  if (String(ESP.getChipModel()).indexOf("S3") < 0) { if (st == ST_PASS) st = ST_WARN; d += " · this is not an ESP32-S3"; }
  logLine("Board: " + d);
  logLine(coreVersionText() + ", MAC " + WiFi.macAddress() + ", sketch " + sizeText(ESP.getSketchSize()));
  strncpy(s.detail, d.c_str(), sizeof(s.detail) - 1);
  s.state = st;
}

void stageCpu(StageRes &s, uint32_t budget) {
  static CpuJob j[2];
  uint32_t deadline = millis() + budget;
  for (int c = 0; c < 2; c++) {
    memset(&j[c], 0, sizeof(CpuJob));
    j[c].core = c;
    j[c].deadline = deadline;
  }
  logF("CPU: both cores run integer, prime, float, double, ChaCha20 and SHA-256 checks with known answers for %lu s", (unsigned long)(budget / 1000));
  xTaskCreatePinnedToCore(cpuWorker, "cpu0", 8192, &j[0], 1, NULL, 0);
  xTaskCreatePinnedToCore(cpuWorker, "cpu1", 8192, &j[1], 1, NULL, 1);
  bool fin = waitJobs(&j[0].done, &j[1].done, NULL, deadline);
  uint32_t err = j[0].errors + j[1].errors;
  String extra = "";
  if (!fin) { err++; extra = " · a core stopped answering (" + String(j[0].done ? "core 1" : "core 0") + " hung)"; }
  if (j[0].rounds && j[1].rounds && j[0].floatBits != j[1].floatBits) {
    err++;
    extra += " · the cores gave different float results (" + hex32(j[0].floatBits) + " / " + hex32(j[1].floatBits) + ")";
  }
  if (!j[0].rounds || !j[1].rounds) { err++; extra += " · a core did not finish one round"; }
  const char *firstErr = j[0].first[0] ? j[0].first : j[1].first;
  snprintf(s.detail, sizeof(s.detail), "core 0: %u rounds, core 1: %u rounds, %u errors%s%s%s", (unsigned)j[0].rounds, (unsigned)j[1].rounds,
           (unsigned)err, extra.c_str(), firstErr[0] ? " · " : "", firstErr);
  s.errors = err;
  s.state = err ? ST_FAIL : (testAbort ? ST_SKIP : ST_PASS);
}

void stageBench(StageRes &s, uint32_t budget) {
  (void)budget;
  static BenchJob j[2];
  for (int c = 0; c < 2; c++) {                 // one core at a time, so the other one is (nearly) idle
    memset(&j[c], 0, sizeof(BenchJob));
    j[c].core = c;
    xTaskCreatePinnedToCore(benchWorker, c ? "bench1" : "bench0", 8192, &j[c], 1, NULL, c);
    if (!waitJobs(&j[c].done, NULL, NULL, millis() + 10000)) break;
    for (int k = 0; k < 4; k++) R.bench[c][k] = j[c].res[k];
  }
  unsigned mhz = getCpuFrequencyMhz();
  snprintf(s.detail, sizeof(s.detail), "ChaCha20 %.2f / %.2f MB/s · SHA-256 %.1f / %.1f MB/s · integer %.2f / %.2f M loops/s · float %.0f / %.0f MFLOPS (core 0 / core 1) · %u MHz",
           R.bench[0][0], R.bench[1][0], R.bench[0][1], R.bench[1][1], R.bench[0][2], R.bench[1][2], R.bench[0][3], R.bench[1][3], mhz);
  logLine(String("Benchmarks: ") + s.detail);
  s.state = ST_PASS;
  float a = R.bench[0][2], b = R.bench[1][2];
  if (a <= 0 || b <= 0) { s.state = ST_FAIL; s.errors = 1; addText(s.detail, sizeof(s.detail), " · a benchmark did not run"); }
  else if (fabsf(a - b) / (a > b ? a : b) > 0.25f) { s.state = ST_WARN; addText(s.detail, sizeof(s.detail), " · one core is much slower than the other"); }
  if (EXPECT_CPU_MHZ && mhz != EXPECT_CPU_MHZ && s.state == ST_PASS) s.state = ST_WARN;
}

void stageIram(StageRes &s, uint32_t budget) {
  size_t big = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  size_t n = big > 64 * 1024 ? big - 48 * 1024 : big / 2;   // leave room for Wi-Fi and the system
  if (n > 96 * 1024) n = 96 * 1024;
  n &= ~(size_t)3;
  uint8_t *buf = (uint8_t *)heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!buf || n < 4096) {
    free(buf);
    snprintf(s.detail, sizeof(s.detail), "could not get internal RAM to test (largest free block %u bytes)", (unsigned)big);
    s.state = ST_FAIL;
    s.errors = 1;
    return;
  }
  uint8_t *dma = (uint8_t *)heap_caps_malloc(16384, MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
  logF("Internal RAM: testing %u bytes at 0x%08X, DMA-capable block %s", (unsigned)n, (unsigned)(uintptr_t)buf, dma ? "16 KB" : "not available");
  MemErr e = {};
  uint32_t tick = millis(), deadline = millis() + budget;
  int passes = 0;
  do {
    if (!memFullPass(buf, n, 0x9E3779B9u * (passes + 1), e, tick, "iram", passes + 1)) break;
    if (dma && !memFullPass(dma, 16384, 0x7F4A7C15u * (passes + 1), e, tick, "dma", passes + 1)) break;
    passes++;
  } while (!testAbort && timeLeft(deadline));
  free(buf);
  free(dma);
  snprintf(s.detail, sizeof(s.detail), "%u KB + %s DMA RAM, %d full passes (12 tests each), %u errors%s%s", (unsigned)(n / 1024), dma ? "16 KB" : "no",
           passes, (unsigned)e.count, e.count ? " · " : "", memErrText(e).c_str());
  s.errors = e.count;
  s.state = e.count ? ST_FAIL : (passes ? ST_PASS : ST_SKIP);
}

void stagePsData(StageRes &s, uint32_t budget) {
  if (!psramChipSize()) {
    snprintf(s.detail, sizeof(s.detail), "PSRAM was not found at this start - nothing to test");
    s.state = ST_FAIL;
    s.errors = 1;
    return;
  }
  size_t big = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM), res = PS_RESERVE_KB * 1024UL;
  size_t n = big > res + 65536 ? (big - res) & ~(size_t)0xFFF : 0;
  uint8_t *buf = n ? (uint8_t *)heap_caps_malloc(n, MALLOC_CAP_SPIRAM) : NULL;
  if (!buf && n) { n /= 2; buf = (uint8_t *)heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }
  if (!buf) {
    snprintf(s.detail, sizeof(s.detail), "could not get PSRAM to test (largest free block %u bytes)", (unsigned)big);
    s.state = ST_FAIL;
    s.errors = 1;
    return;
  }
  uint32_t ps = psramChipSize();
  logF("PSRAM data test: %u bytes at 0x%08X-0x%08X (%.0f%% of the %u MB chip)", (unsigned)n, (unsigned)(uintptr_t)buf,
       (unsigned)((uintptr_t)buf + n - 1), n * 100.0 / ps, (unsigned)(ps / 1048576));
  // speed (bigger than the cache, so this is the chip itself)
  trail("psdata speed");
  int64_t t0 = esp_timer_get_time();
  memset(buf, 0x5A, n);
  int64_t t1 = esp_timer_get_time();
  uint32_t sum = 0;
  const uint32_t *w = (const uint32_t *)buf;
  for (size_t i = 0; i < n / 4; i++) sum += w[i];
  int64_t t2 = esp_timer_get_time();
  memcpy(buf, buf + n / 2, n / 2);
  int64_t t3 = esp_timer_get_time();
  R.psWr = n / ((t1 - t0) / 1e6) / 1048576.0;
  R.psRd = n / ((t2 - t1) / 1e6) / 1048576.0;
  R.psCopy = (n / 2) / ((t3 - t2) / 1e6) / 1048576.0;
  logF("PSRAM speed: write %.1f MB/s, read %.1f MB/s, copy %.1f MB/s (check value %08X)", R.psWr, R.psRd, R.psCopy, (unsigned)sum);
  MemErr e = {};
  uint32_t tick = millis(), deadline = millis() + budget;
  int passes = 0;
  do {
    if (!memFullPass(buf, n, 0x9E3779B9u * (passes + 1), e, tick, "psdata", passes + 1)) break;
    passes++;
    logF("PSRAM data: pass %d done, %u errors so far", passes, (unsigned)e.count);
  } while (!testAbort && timeLeft(deadline));
  free(buf);
  snprintf(s.detail, sizeof(s.detail), "%.1f MB tested, %d full passes (12 tests each), %u errors · write %.1f MB/s, read %.1f MB/s, copy %.1f MB/s%s%s",
           n / 1048576.0, passes, (unsigned)e.count, R.psWr, R.psRd, R.psCopy, e.count ? " · " : "", memErrText(e).c_str());
  s.errors = e.count;
  s.state = e.count ? ST_FAIL : (passes ? ST_PASS : ST_SKIP);
}

void stagePsCache(StageRes &s, uint32_t budget) {
  if (!psramChipSize()) {
    snprintf(s.detail, sizeof(s.detail), "PSRAM was not found at this start - nothing to test");
    s.state = ST_FAIL;
    s.errors = 1;
    return;
  }
  static PsJob j[2];
  uint32_t deadline = millis() + budget;
  for (int c = 0; c < 2; c++) {
    memset(&j[c], 0, sizeof(PsJob));
    j[c].core = c;
    j[c].bytes = 1024 * 1024;
    j[c].deadline = deadline;
  }
  logF("PSRAM cache test: both cores copy and check 1 MB blocks at the same time for %lu s", (unsigned long)(budget / 1000));
  xTaskCreatePinnedToCore(psCopyWorker, "copy0", 8192, &j[0], 1, NULL, 0);
  xTaskCreatePinnedToCore(psCopyWorker, "copy1", 8192, &j[1], 1, NULL, 1);
  bool fin = waitJobs(&j[0].done, &j[1].done, NULL, deadline);
  uint32_t err = j[0].err.count + j[1].err.count;
  float mb0 = j[0].activeUs ? j[0].moved / (j[0].activeUs / 1e6) / 1048576.0 : 0;
  float mb1 = j[1].activeUs ? j[1].moved / (j[1].activeUs / 1e6) / 1048576.0 : 0;
  String first = memErrText(j[0].err.count ? j[0].err : j[1].err);
  snprintf(s.detail, sizeof(s.detail), "core 0: %u rounds (%.1f MB/s), core 1: %u rounds (%.1f MB/s), %u errors%s%s%s",
           (unsigned)j[0].rounds, mb0, (unsigned)j[1].rounds, mb1, (unsigned)err,
           (j[0].allocFail || j[1].allocFail) ? " · not enough PSRAM for a worker" : "", fin ? "" : " · a worker hung",
           err ? (" · " + first).c_str() : "");
  s.errors = err + (fin ? 0 : 1) + ((j[0].allocFail || j[1].allocFail) ? 1 : 0);
  s.state = s.errors ? ST_FAIL : ((j[0].rounds && j[1].rounds) ? ST_PASS : ST_SKIP);
}

void stageWifi(StageRes &s, uint32_t budget) {
  static PsJob j[2];
  static DlJob d;
  uint32_t deadline = millis() + budget;
  bool ps = psramChipSize() > 0;
  bool net = !apMode && WiFi.status() == WL_CONNECTED;
  memset(&d, 0, sizeof(DlJob));
  d.deadline = deadline;
  for (int c = 0; c < 2; c++) {
    memset(&j[c], 0, sizeof(PsJob));
    j[c].core = c;
    j[c].deadline = deadline;
  }
  j[0].bytes = 512 * 1024;                      // core 0 shares its time with Wi-Fi and the network
  j[1].bytes = 4 * 1024 * 1024;
  uint32_t drops0 = wifiDropCount;
  logF("Wi-Fi + PSRAM test for %lu s: downloads on core 0%s, PSRAM checks on both cores%s", (unsigned long)(budget / 1000),
       net ? "" : " (NO Wi-Fi - skipped)", ps ? "" : " (NO PSRAM - skipped)");
  if (net) xTaskCreatePinnedToCore(dlTask, "dl", 10240, &d, 2, NULL, 0);
  if (ps) {
    xTaskCreatePinnedToCore(psCopyWorker, "copy0", 8192, &j[0], 1, NULL, 0);
    xTaskCreatePinnedToCore(psVerifyWorker, "verify1", 8192, &j[1], 1, NULL, 1);
  }
  bool fin = waitJobs(net ? &d.done : NULL, ps ? &j[0].done : NULL, ps ? &j[1].done : NULL, deadline);
  R.wifiDrops = (uint16_t)(wifiDropCount - drops0);
  R.dlOk = d.ok;
  R.dlFail = d.fail;
  R.dlBad = d.bad;
  R.dlKB = (uint32_t)(d.bytes / 1024);
  R.dlMbps = d.activeMs ? d.bytes * 8.0 / (d.activeMs * 1000.0) : 0;
  uint32_t perr = j[0].err.count + j[1].err.count;
  String first = memErrText(j[0].err.count ? j[0].err : j[1].err);
  snprintf(s.detail, sizeof(s.detail), "%u downloads OK (%.1f MB, %.1f Mbit/s), %u failed, %u with damaged data · PSRAM checks: %u + %u rounds, %u errors · Wi-Fi drops %u%s%s%s",
           (unsigned)d.ok, d.bytes / 1048576.0, R.dlMbps, (unsigned)d.fail, (unsigned)d.bad, (unsigned)j[0].rounds, (unsigned)j[1].rounds,
           (unsigned)perr, (unsigned)R.wifiDrops, fin ? "" : " · a worker hung", perr ? " · " : "", perr ? first.c_str() : "");
  s.errors = perr + d.bad + (fin ? 0 : 1);
  if (s.errors || !ps) s.state = ST_FAIL;
  else if (!net) { s.state = ST_WARN; addText(s.detail, sizeof(s.detail), " · no Wi-Fi: the network part was not tested"); }
  else if (!d.ok) { s.state = ST_WARN; addText(s.detail, sizeof(s.detail), " · no download finished (internet or test server problem?)"); }
  else s.state = ST_PASS;
  if (!ps) addText(s.detail, sizeof(s.detail), " · no PSRAM at this start");
}

// Stack headroom of the important tasks (bytes never used)
String stackReport(uint32_t &lowest, String &lowName) {
  const char *names[] = { "tiT", "wifi", "sys_evt", "esp_timer", "loopTask", "web", "mon", "health", "IDLE0", "IDLE1", "arduino_events" };
  String t = "";
  lowest = 0xFFFFFFFF;
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    TaskHandle_t h = xTaskGetHandle(names[i]);
    if (!h) continue;
    uint32_t free = uxTaskGetStackHighWaterMark(h);
    t += String(names[i]) + ": " + free + " bytes\n";
    if (free < lowest) { lowest = free; lowName = names[i]; }
  }
  return t;
}

void stageStable(StageRes &s, uint32_t budget) {
  (void)budget;
  bool okI = heap_caps_check_integrity(MALLOC_CAP_INTERNAL, true);
  bool okP = !psramFound() || heap_caps_check_integrity(MALLOC_CAP_SPIRAM, true);
  R.integChecks++;
  if (!okI || !okP) R.integFails++;
  R.sysErrors = sysErrCount - sysErrAtStart;
  uint32_t low;
  String lowName = "";
  stackText = stackReport(low, lowName);
  logLine("Stack headroom (bytes never used):\n" + stackText);
  snprintf(s.detail, sizeof(s.detail), "%u heap checks, %u found damage · %u system error messages · lowest stack headroom %u bytes (%s) · up to %.1f °C · lowest free internal RAM %u bytes",
           (unsigned)R.integChecks, (unsigned)R.integFails, (unsigned)R.sysErrors, (unsigned)low, lowName.c_str(), R.tempMax, (unsigned)R.heapMin);
  s.errors = R.integFails;
  if (R.integFails) s.state = ST_FAIL;
  else if (low < 512 || R.tempMax >= TEMP_WARN_C) s.state = ST_WARN;
  else s.state = ST_PASS;
  if (R.sysErrors) addText(s.detail, sizeof(s.detail), " (see the log; download failures also count)");
}

void webHealthService();                        // the web server self-check, defined with the web code further down
void webStuckWatch();

// ---------- Monitor task: CPU load every second, heap check and a log line every MONITOR_SECONDS ----------
void monTask(void *arg) {
  (void)arg;
  uint32_t lastCheck = millis();
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(1000));
    cpuSample();
    webStuckWatch();
    webHealthService();
    if (testRunning) {
      uint32_t hf = heap_caps_get_free_size(MALLOC_CAP_INTERNAL), pf = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
      if (hf < R.heapMin) R.heapMin = hf;
      if (psramFound() && pf < R.psFreeMin) R.psFreeMin = pf;
      if (chipTemp > R.tempMax) R.tempMax = chipTemp;
      for (int c = 0; c < 2; c++) if (cpuLoad[c] > R.loadMax[c]) R.loadMax[c] = cpuLoad[c];
      if (WiFi.status() == WL_CONNECTED) {
        int8_t rs = (int8_t)WiFi.RSSI();
        if (rs < R.rssiMin) R.rssiMin = rs;
        if (rs > R.rssiMax) R.rssiMax = rs;
      }
    }
    if (millis() - lastCheck >= MONITOR_SECONDS * 1000UL) {
      lastCheck = millis();
      bool okI = heap_caps_check_integrity(MALLOC_CAP_INTERNAL, true);
      bool okP = !psramFound() || heap_caps_check_integrity(MALLOC_CAP_SPIRAM, true);
      if (testRunning) {
        R.integChecks++;
        if (!okI || !okP) R.integFails++;
      }
      if (!okI || !okP) {
        trail("HEAP DAMAGED %s%s", okI ? "" : "internal ", okP ? "" : "PSRAM");
        logF("ERROR heap check: the %s%s heap is DAMAGED (memory was overwritten)", okI ? "" : "internal ", okP ? "" : "PSRAM");
      }
      if (testRunning) {
        int st = R.curStage < NSTAGE ? R.curStage : 0;
        trail("mon %s h%u p%u", STAGE_KEY[st], (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
              (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
        logF("Monitor: %s, %lus | internal %u free (largest %u) | PSRAM %u free | core0 %d%% core1 %d%% | %.1f C | RSSI %d | downloaded %.1f MB | heap check %s",
             STAGE_KEY[st], (unsigned long)((millis() - mainStartMs) / 1000), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (int)cpuLoad[0], (int)cpuLoad[1], (double)chipTemp, WiFi.status() == WL_CONNECTED ? (int)WiFi.RSSI() : 0,
             (double)dlLive / 1048576.0, (okI && okP) ? "OK" : "DAMAGED");
      }
    }
  }
}

// ---------- Report (HTML) ----------
void hEsc(Print &o, const String &s) {
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') o.print("&amp;");
    else if (c == '<') o.print("&lt;");
    else if (c == '>') o.print("&gt;");
    else if (c == '"') o.print("&quot;");
    else o.print(c);
  }
}

void hRow(Print &o, const char *label, const String &value) {
  o.print("<dt>");
  o.print(label);
  o.print("</dt><dd>");
  hEsc(o, value);
  o.print("</dd>\n");
}

const char *verdictText() {
  switch (R.outcome) {
    case OUT_HEALTHY: return "BOARD HEALTHY";
    case OUT_BAD:     return "BOARD NOT HEALTHY";
    case OUT_CRASH:   return "BOARD NOT HEALTHY - it crashed during the test";
    case OUT_STOPPED: return "TEST NOT COMPLETE - it was stopped or the board restarted";
    default:          return "TEST RUNNING";
  }
}

const char *verdictClass() {
  if (R.outcome == OUT_HEALTHY) return "good";
  if (R.outcome == OUT_STOPPED) return "part";
  return "bad";
}

// Copies the log of this test (from where it was when the test was started) into the report
void reportLog(Print &o) {
  if (!storeOk) { o.print("(no storage - the log was only sent to the serial port)"); return; }
  xSemaphoreTake(logMutex, portMAX_DELAY);
  File f = store().open(LOG_PATH, "r");
  if (!f) { xSemaphoreGive(logMutex); o.print("(the log file could not be opened)"); return; }
  size_t sz = f.size(), from = R.logStart <= sz ? R.logStart : 0;
  const size_t MAXLOG = 96 * 1024;
  if (sz - from > MAXLOG) {
    from = sz - MAXLOG;
    o.print("(... the start of this test's log is cut here; the full log is in the log file ...)\n");
  }
  f.seek(from);
  static uint8_t b[256];
  static char out[256 * 5 + 1];                 // escaped text, written in one piece
  while (f.available()) {
    int n = f.read(b, sizeof(b));
    if (n <= 0) break;
    size_t k = 0;
    for (int i = 0; i < n; i++) {
      char c = (char)b[i];
      if (c == '&') { memcpy(out + k, "&amp;", 5); k += 5; }
      else if (c == '<') { memcpy(out + k, "&lt;", 4); k += 4; }
      else if (c == '>') { memcpy(out + k, "&gt;", 4); k += 4; }
      else if (c != '\r') out[k++] = c;
    }
    o.write((const uint8_t *)out, k);
  }
  f.close();
  xSemaphoreGive(logMutex);
}

void writeReport(Print &o, bool live) {
  uint32_t ps = psramChipSize();
  o.print(F("<!DOCTYPE html><html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n<title>Board health report - "));
  hEsc(o, epochText(R.endEpoch));
  o.print(F("</title><style>\n"
            "body{font-family:system-ui,-apple-system,'Segoe UI',Roboto,Arial,sans-serif;margin:0;background:#f4f6fa;color:#1b2333}\n"
            "main{max-width:1000px;margin:0 auto;padding:20px}h1{font-size:24px;margin:0 0 4px}\n"
            "h2{font-size:14px;margin:26px 0 8px;color:#33415c;text-transform:uppercase;letter-spacing:.06em}\n"
            ".card{background:#fff;border:1px solid #dde3ee;border-radius:10px;padding:14px 16px}\n"
            "table{width:100%;border-collapse:collapse;font-size:14px;background:#fff;border:1px solid #dde3ee}\n"
            "th,td{text-align:left;padding:7px 9px;border-bottom:1px solid #e6eaf2;vertical-align:top}\n"
            "td:nth-child(4){white-space:nowrap}\n"
            "th{background:#eef2f8;font-size:12px;text-transform:uppercase;color:#56627a}\n"
            ".b{display:inline-block;min-width:70px;text-align:center;border-radius:6px;padding:3px 8px;font-weight:700;font-size:12px;color:#fff;background:#8a94a6}\n"
            ".s1{background:#2e7d32}.s2{background:#c62828}.s3{background:#e69b00}.s4,.s0{background:#8a94a6}.s5{background:#1e88e5}\n"
            "dl{display:grid;grid-template-columns:max-content 1fr;gap:5px 18px;margin:0;font-size:14px}dt{color:#56627a}dd{margin:0}\n"
            ".grid{display:flex;flex-wrap:wrap;gap:3px;margin:8px 0}.grid span{width:18px;height:18px;border-radius:3px;display:inline-block}\n"
            ".g{background:#2e7d32}.r{background:#c62828}.o{background:#e69b00}\n"
            "pre{background:#0f1420;color:#d6deeb;padding:12px;border-radius:8px;font-size:12px;overflow:auto;white-space:pre-wrap;max-height:700px}\n"
            ".crash{border:2px solid #c62828;background:#fff4f4}\n"
            ".final{margin-top:30px;padding:24px;border-radius:12px;text-align:center;font-size:30px;font-weight:800;color:#fff}\n"
            ".good{background:#2e7d32}.bad{background:#c62828}.part{background:#b7791f}.sub{color:#56627a;font-size:13px}\n"
            ".top{display:inline-block;margin-top:8px;padding:6px 12px;border-radius:8px;font-weight:700;color:#fff}\n"
            "</style></head><body><main>\n"));
  o.print(F("<h1>ESP32-S3 board health report</h1><div class=\"sub\">"));
  hEsc(o, String(FW_VERSION) + " · MAC " + WiFi.macAddress() + " · report made " + (timeValid() ? epochText(time(nullptr)) : String("(no clock)")));
  o.printf("</div><div class=\"top %s\">", verdictClass());
  o.print(verdictText());
  o.print(F("</div>\n"));

  // When
  o.print(F("<h2>Test</h2><div class=\"card\"><dl>\n"));
  hRow(o, "Test started at", epochText(R.pressEpoch) + (R.bootTarget ? "  (restart test first)" : ""));
  hRow(o, "Main test started at", epochText(R.mainEpoch));
  hRow(o, "Test ended at", epochText(R.endEpoch));
  if (R.pressEpoch && R.endEpoch >= R.pressEpoch) hRow(o, "Total time", durText(R.endEpoch - R.pressEpoch));
  if (R.mainEpoch && R.endEpoch >= R.mainEpoch) hRow(o, "Main test time", durText(R.endEpoch - R.mainEpoch) + " (chosen: " + R.minutes + " min)");
  else hRow(o, "Chosen length", String(R.minutes) + " min");
  hRow(o, "Result", verdictText());
  o.print(F("</dl></div>\n"));

  // Board
  o.print(F("<h2>Board</h2><div class=\"card\"><dl>\n"));
  hRow(o, "Chip", String(ESP.getChipModel()) + " revision " + ESP.getChipRevision() + ", " + ESP.getChipCores() + " cores, " + getCpuFrequencyMhz() + " MHz");
  hRow(o, "Flash", sizeText(flashChipSize()) + " (Tools > Flash Size: " + sizeText(ESP.getFlashChipSize()) + ")");
  hRow(o, "PSRAM", ps ? sizeText(ps) + " (" + sizeText(ESP.getFreePsram()) + " free now)" : String("NOT FOUND at the start that made this report"));
  hRow(o, "Software", coreVersionText() + ", " FW_VERSION " built " __DATE__ " " __TIME__);
  hRow(o, "Core dump partition", coreDumpPartition() ? "yes (crash details are saved)" : "no (choose a partition scheme with a coredump partition for crash details)");
  hRow(o, "Log and reports", sdActive ? "SD card" : (ffOk ? "board flash" : "none"));
  hRow(o, "Wi-Fi", apMode ? String("own network ") + AP_SSID : String(WiFi.SSID()) + ", IP " + ipText);
  hRow(o, "Starts since this firmware was installed", lifeText());
  o.print(F("</dl></div>\n"));

  // Tests
  o.print(F("<h2>Tests</h2><table><tr><th>#</th><th>Test</th><th>Result</th><th>Time</th><th>Details</th></tr>\n"));
  for (int i = 0; i < NSTAGE; i++) {
    StageRes &s = R.st[i];
    uint8_t st = s.state > ST_RUN ? (uint8_t)ST_NOTRUN : s.state;
    o.printf("<tr><td>%d</td><td><b>", i + 1);
    hEsc(o, STAGE_NAME[i]);
    o.printf("</b></td><td><span class=\"b s%u\">%s</span></td><td>%s</td><td>", (unsigned)st, STATE_NAME[st],
             s.ms ? (String(s.ms / 1000.0, 1) + " s").c_str() : "");
    hEsc(o, s.detail);
    o.print(F("</td></tr>\n"));
  }
  o.print(F("</table>\n"));

  // Restart test
  o.print(F("<h2>Restart test (PSRAM at every start)</h2><div class=\"card\">"));
  if (!R.bootTarget) {
    o.print(F("Switched off (BOOT_RESTARTS 0)."));
  } else {
    o.printf("PSRAM found at <b>%u of %u</b> starts. ", (unsigned)R.bootFound, (unsigned)R.bootDone);
    if (R.bootFound) {
      if (R.bootPsMin == R.bootPsMax) o.printf("Size every time: %s. ", sizeText(R.bootPsMin).c_str());
      else o.printf("Size seen: %s to %s (it changed!). ", sizeText(R.bootPsMin).c_str(), sizeText(R.bootPsMax).c_str());
    }
    o.print(F("<div class=\"grid\">"));
    for (int i = 0; i < R.bootDone && i < BOOT_MAX; i++)
      o.printf("<span class=\"%s\" title=\"start %d: %s, PSRAM %s\"></span>", isCrashReason(R.bootReason[i]) ? "o" : (R.bootPsram[i] ? "g" : "r"),
               i + 1, resetShort(R.bootReason[i]), R.bootPsram[i] ? "found" : "MISSING");
    o.print(F("</div><div class=\"sub\">Green = PSRAM found, red = PSRAM missing, orange = the start was a crash. Hover a square for details. "
              "A healthy board finds PSRAM at every start. Power-cycle the board a few times too: the count of starts below the "
              "Board section includes power-on starts.</div>"));
  }
  o.print(F("</div>\n"));

  // Benchmarks
  o.print(F("<h2>Benchmarks (compare with another board)</h2><table><tr><th></th><th>Core 0</th><th>Core 1</th></tr>\n"));
  const char *bn[4] = { "ChaCha20 in software (MB/s)", "SHA-256 hardware (MB/s)", "Integer (M loops/s)", "Float (MFLOPS)" };
  for (int k = 0; k < 4; k++) o.printf("<tr><td>%s</td><td>%.2f</td><td>%.2f</td></tr>\n", bn[k], R.bench[0][k], R.bench[1][k]);
  o.printf("<tr><td>PSRAM write / read / copy (MB/s)</td><td colspan=\"2\">%.1f / %.1f / %.1f</td></tr>\n", R.psWr, R.psRd, R.psCopy);
  o.printf("<tr><td>Wi-Fi download (Mbit/s, internet)</td><td colspan=\"2\">%.1f</td></tr>\n</table>\n", R.dlMbps);

  // During the test
  o.print(F("<h2>During the test</h2><div class=\"card\"><dl>\n"));
  hRow(o, "Lowest free internal RAM", R.heapMin != 0xFFFFFFFF && R.heapMin ? String(R.heapMin) + " bytes" : String("--"));
  hRow(o, "Lowest free PSRAM", R.psFreeMin != 0xFFFFFFFF && R.psFreeMin ? sizeText(R.psFreeMin) : String("--"));
  hRow(o, "Highest chip temperature", R.tempMax > -50 ? String(R.tempMax, 1) + " °C" : String("--"));
  hRow(o, "Highest CPU load", "core 0: " + String(R.loadMax[0]) + "%, core 1: " + String(R.loadMax[1]) + "%");
  hRow(o, "Heap checks", String(R.integChecks) + " done, " + R.integFails + " found damage");
  hRow(o, "System error messages", String(R.sysErrors));
  hRow(o, "Downloads", String(R.dlOk) + " OK, " + R.dlFail + " failed, " + R.dlBad + " with damaged data, " + String(R.dlKB / 1024.0, 1) + " MB in total");
  hRow(o, "Wi-Fi", R.rssiMax > -127 ? "signal " + String(R.rssiMin) + " to " + String(R.rssiMax) + " dBm, " + R.wifiDrops + " drops" : String("not connected"));
  o.print(F("</dl></div>\n"));
  if (live && stackText.length()) {
    o.print(F("<h2>Stack headroom (bytes never used)</h2><pre>"));
    hEsc(o, stackText);
    o.print(F("</pre>\n"));
  }

  // Crash
  if (crashText.length()) {
    o.print(F("<h2>Crash</h2><div class=\"card crash\"><pre style=\"background:#fff4f4;color:#1b2333\">"));
    hEsc(o, crashText);
    o.print(F("</pre></div>\n"));
  }

  // Log
  o.print(F("<h2>Log of this test</h2><pre>"));
  reportLog(o);
  o.print(F("</pre>\n"));

  // How to read
  o.print(F("<h2>How to read this</h2><div class=\"card sub\">A board is suspect when PSRAM is ever missing at a start, when any memory, CPU or "
            "download check finds a wrong value, when a heap check finds damage, when it crashes, or when it is much slower than a good "
            "board with the same firmware. WARN means something to look at that does not prove a hardware fault (for example no internet "
            "for the downloads). Core 0 also runs Wi-Fi and the network, so its numbers can be a little lower.</div>\n"));

  // Final status
  o.printf("<div class=\"final %s\">%s</div>\n", verdictClass(), verdictText());
  if (R.outcome != OUT_HEALTHY) {
    o.print(F("<div class=\"card\" style=\"margin-top:10px\"><b>Why:</b><ul>"));
    for (int i = 0; i < NSTAGE; i++)
      if (R.st[i].state == ST_FAIL) { o.print("<li>"); hEsc(o, String(STAGE_NAME[i]) + ": " + R.st[i].detail); o.print("</li>"); }
    if (R.outcome == OUT_CRASH) o.print(F("<li>The board crashed during the test (see Crash above).</li>"));
    if (R.outcome == OUT_STOPPED) o.print(F("<li>The test did not run to the end, so this is not a full result.</li>"));
    o.print(F("</ul></div>\n"));
  }
  o.print(F("</main></body></html>\n"));
}

// Saves the report as a file (SD card or board flash), or keeps it in memory when there is no storage
void makeReport(bool live) {
  String name;
  if (R.endEpoch) {
    time_t t = R.endEpoch;
    struct tm tm;
    localtime_r(&t, &tm);
    char b[40];
    strftime(b, sizeof(b), "health_%Y-%m-%d_%H-%M.html", &tm);
    name = b;
  } else {
    name = "health_start" + String(lifeBoots) + ".html";
  }
  strncpy(R.report, name.c_str(), sizeof(R.report) - 1);
  R.report[sizeof(R.report) - 1] = 0;
  if (storeOk) {
    store().mkdir(REPORT_DIR);
    String path = String(REPORT_DIR) + "/" + name;
    File f = store().open(path, FILE_WRITE);
    if (f) {
      writeReport(f, live);
      f.close();
      storeDirty = true;
      logLine("Report saved: " + path + " (" + (sdActive ? "SD card" : "board flash") + ")");
      return;
    }
    logLine("ERROR: the report file " + path + " could not be written - kept in memory instead");
  }
  memReport.s = "";
  writeReport(memReport, live);
  strncpy(R.report, "memory", sizeof(R.report) - 1);
}

// ---------- The test itself ----------
void runStage(int id, StageFn fn, uint32_t budget) {
  StageRes &s = R.st[id];
  memset(&s, 0, sizeof(StageRes));
  if (testAbort) {
    s.state = ST_SKIP;
    strncpy(s.detail, "not run - the test was stopped", sizeof(s.detail) - 1);
    return;
  }
  s.state = ST_RUN;
  R.curStage = id;
  recSave();
  trail("start %s", STAGE_KEY[id]);
  logF("--- Stage %d of %d: %s%s ---", id + 1, NSTAGE, STAGE_NAME[id], budget ? (" (" + String(budget / 1000) + " s)").c_str() : "");
  logLine("Memory before: " + memoryText());
  bool okBefore = heap_caps_check_integrity(MALLOC_CAP_INTERNAL, true) && (!psramFound() || heap_caps_check_integrity(MALLOC_CAP_SPIRAM, true));
  uint32_t t0 = millis();
  fn(s, budget);
  s.ms = millis() - t0;
  bool okAfter = heap_caps_check_integrity(MALLOC_CAP_INTERNAL, true) && (!psramFound() || heap_caps_check_integrity(MALLOC_CAP_SPIRAM, true));
  if (!okBefore || !okAfter) {
    s.state = ST_FAIL;
    s.errors++;
    addText(s.detail, sizeof(s.detail), okBefore ? " · HEAP DAMAGED after this stage" : " · HEAP DAMAGED before this stage");
  }
  if (s.state == ST_RUN) s.state = ST_PASS;
  logF("Stage %d result: %s - %s (%.1f s)", id + 1, STATE_NAME[s.state], s.detail, s.ms / 1000.0);
  trail("end %s %s", STAGE_KEY[id], STATE_NAME[s.state]);
  recSave();
}

void testFinish() {
  R.endEpoch = timeValid() ? (uint32_t)time(nullptr) : 0;
  R.curStage = 255;
  bool fail = false;
  for (int i = 0; i < NSTAGE; i++) if (R.st[i].state == ST_FAIL) fail = true;
  R.outcome = fail ? OUT_BAD : (testAbort ? OUT_STOPPED : OUT_HEALTHY);   // a failure found before Stop still counts
  R.phase = PH_DONE;
  recSave();
  logF("=== Health test finished: %s ===", verdictText());
  makeReport(true);
  recSave();
  trail("test done %s", R.outcome == OUT_HEALTHY ? "healthy" : "NOT healthy");
}

void healthTask(void *arg) {
  (void)arg;
  testRunning = true;
  mainStartMs = millis();
  trailMem.mainMs = mainStartMs;
  sysErrAtStart = sysErrCount;
  uint32_t total = R.minutes * 60000UL, deadline = mainStartMs + total;
  runStage(S_INFO, stageInfo, 0);
  runStage(S_CPU, stageCpu, total * 12 / 100);
  runStage(S_BENCH, stageBench, 0);
  runStage(S_IRAM, stageIram, total * 5 / 100);
  runStage(S_PSDATA, stagePsData, total * 23 / 100);
  runStage(S_PSCACHE, stagePsCache, total * 20 / 100);
  int32_t left = (int32_t)(deadline - millis());
  runStage(S_WIFI, stageWifi, left > 30000 ? (uint32_t)left : 30000);
  runStage(S_STABLE, stageStable, 0);
  testFinish();
  testRunning = false;
  vTaskDelete(NULL);
}

// The restart test is done: its result becomes stage 1
void bootStageResult() {
  StageRes &s = R.st[S_BOOT];
  memset(&s, 0, sizeof(StageRes));
  if (!R.bootTarget) {
    s.state = ST_SKIP;
    strncpy(s.detail, "switched off (BOOT_RESTARTS 0)", sizeof(s.detail) - 1);
    return;
  }
  int cnt[8] = { 0 };                           // power on, software, crash, watchdog, brownout, other
  for (int i = 0; i < R.bootDone; i++) {
    int r = R.bootReason[i];
    int k = r == ESP_RST_POWERON ? 0 : r == ESP_RST_SW ? 1 : r == ESP_RST_PANIC ? 2 :
            (r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT) ? 3 : r == ESP_RST_BROWNOUT ? 4 : 5;
    cnt[k]++;
  }
  String d = "PSRAM found at " + String(R.bootFound) + " of " + R.bootDone + " starts";
  if (R.bootFound) d += " (" + sizeText(R.bootPsMin) + (R.bootPsMin != R.bootPsMax ? " to " + sizeText(R.bootPsMax) : String("")) + ")";
  d += " · starts: " + String(cnt[1]) + " software restart";
  if (cnt[0]) d += ", " + String(cnt[0]) + " power on";
  if (cnt[2]) d += ", " + String(cnt[2]) + " CRASH";
  if (cnt[3]) d += ", " + String(cnt[3]) + " WATCHDOG";
  if (cnt[4]) d += ", " + String(cnt[4]) + " BROWNOUT";
  if (cnt[5]) d += ", " + String(cnt[5]) + " other";
  strncpy(s.detail, d.c_str(), sizeof(s.detail) - 1);
  s.errors = (R.bootDone - R.bootFound) + R.bootCrash;
  s.state = s.errors ? ST_FAIL : ST_PASS;
  if (R.bootFound && EXPECT_PSRAM_MB && (R.bootPsMin != (uint32_t)EXPECT_PSRAM_MB * 1048576UL || R.bootPsMax != R.bootPsMin)) {
    s.state = ST_FAIL;
    s.errors++;
    addText(s.detail, sizeof(s.detail), " · PSRAM size was not right every time");
  }
  s.ms = (R.pressEpoch && timeValid()) ? ((uint32_t)time(nullptr) - R.pressEpoch) * 1000UL : 0;
}

void testMainStart() {
  R.mainEpoch = timeValid() ? (uint32_t)time(nullptr) : 0;
  if (R.bootTarget) R.st[S_BOOT].ms = (R.pressEpoch && R.mainEpoch) ? (R.mainEpoch - R.pressEpoch) * 1000UL : 0;
  R.heapMin = 0xFFFFFFFF;
  R.psFreeMin = 0xFFFFFFFF;
  R.tempMax = -100;
  R.rssiMin = 0;
  R.rssiMax = -127;
  R.outcome = OUT_NONE;
  testAbort = false;
  recSave();
  logF("=== Main health test starts: %u min. Restart test: %s ===", (unsigned)R.minutes, R.st[S_BOOT].detail);
  logLine("Memory: " + memoryText());
  xTaskCreatePinnedToCore(healthTask, "health", 12288, NULL, 1, NULL, 1);
}

// The board restarted while the main test ran: a crash, or a restart / power cut / firmware update
void testInterrupted(int why) {
  bool crash = isCrashReason(why);
  int cs = R.curStage < NSTAGE ? R.curStage : -1;
  R.outcome = crash ? OUT_CRASH : OUT_STOPPED;
  for (int i = 0; i < NSTAGE; i++) {
    StageRes &s = R.st[i];
    if (i == cs || s.state == ST_RUN) {
      s.state = crash ? ST_FAIL : ST_SKIP;
      if (crash) s.errors++;
      addText(s.detail, sizeof(s.detail), crash ? " · CRASH during this stage" : " · the board restarted during this stage");
    } else if (s.state == ST_NOTRUN) {
      s.state = ST_SKIP;
      strncpy(s.detail, "not run - the test was interrupted", sizeof(s.detail) - 1);
    }
  }
  String c = "Restart reason: " + resetReasonText(why) + "\n";
  if (cs >= 0) c += String("Running at the time: stage ") + (cs + 1) + " - " + STAGE_NAME[cs] + "\n";
  if (lastTrailMainMs && lastTrailEndMs >= lastTrailMainMs)
    c += "About " + durText((lastTrailEndMs - lastTrailMainMs) / 1000) + " into the main test (last note in the crash trail)\n";
  if (coreDumpInfo.length()) {
    c += "Core dump: " + coreDumpInfo + "\n";
    c += "Decode the addresses on the computer (same build):\n  " + addr2lineCmd(coreDumpAddrs) + "\n";
  } else {
    c += coreDumpPartition() ? "No core dump was saved for this crash.\n" : "No core dump (the partition scheme has no coredump partition).\n";
  }
  if (lastTrail.length()) c += "Last steps before the restart (seconds since start, core, step):\n" + lastTrail;
  if (!crash) c = "The board restarted during the test, but not from a crash. " + c;
  crashText = c;
  crashSave();
  R.endEpoch = timeValid() ? (uint32_t)time(nullptr) : 0;
  R.curStage = 255;
  R.phase = PH_DONE;
  recSave();
  logLine(String("=== Health test ") + (crash ? "CRASHED" : "was interrupted by a restart") + " ===\n" + c);
  makeReport(false);
  recSave();
}

// ---------- Web pages ----------
// Counts the page requests for the self-check (who asked last, and when)
void webNote() {
  webRequests = webRequests + 1;
  webLastAt = millis();
  strncpy(webLastFrom, server.client().remoteIP().toString().c_str(), sizeof(webLastFrom) - 1);
}

bool requireLoginAlways() {
  webNote();
  if (server.authenticate(WEB_USER, ACCESS_CODE)) return true;
  if (server.hasHeader("Authorization")) delay(1000);   // wrong code: slow down guessing
  server.requestAuthentication(BASIC_AUTH, WEB_TITLE);
  return false;
}

bool requireLogin() {
  if (!REQUIRE_LOGIN) { webNote(); return true; }
  return requireLoginAlways();
}

void handlePing() { server.send(200, "text/plain; charset=utf-8", "pong"); }

void handleRoot() {
  if (!requireLogin()) return;
  server.send(200, "text/html", PAGE_MAIN);
  static int rootLogged = 0;
  if (rootLogged < 3) { rootLogged++; logF("Web: main page sent to %s (%u bytes)", webLastFrom, (unsigned)strlen(PAGE_MAIN)); }
}

void handleAdminPage() {
  if (!requireLoginAlways()) return;
  server.send(200, "text/html", PAGE_ADMIN);
}

const char *wifiSsid(int n);                    // defined with the Wi-Fi code further down

// All live values for the web page, as JSON (the page asks once per second).:
// fixed buffers filled with snprintf, from values that are cheap to read (board facts were read once at start).
void handleStatus() {
  if (!requireLogin()) return;
  webStepAt = millis();
  webStep = 1;
  uint32_t t0 = millis();
  bool conn = WiFi.status() == WL_CONNECTED;
  webStep = 2;
  if (!namesJson[0]) {                          // the stage names, made once
    int p = 0;
    for (int i = 0; i < NSTAGE && p < (int)sizeof(namesJson) - 2; i++)
      p += snprintf(namesJson + p, sizeof(namesJson) - p, "%s\"%s\"", i ? "," : "", STAGE_NAME[i]);
  }
  webStep = 3;
  static char sb[2600];                         // static: kept off the web task stack
  int p = 0;
  for (int i = 0; i < NSTAGE && p < (int)sizeof(sb) - 2; i++)
    p += snprintf(sb + p, sizeof(sb) - p, "%s[%u,%lu,%lu,\"%s\"]", i ? "," : "", (unsigned)R.st[i].state, (unsigned long)R.st[i].ms,
                  (unsigned long)R.st[i].errors, jsonSafe(String(R.st[i].detail)).c_str());
  webStep = 4;
  char tm[24] = "not synced";
  if (timeValid()) {                            // local time
    struct tm lt;
    if (getLocalTime(&lt, 50)) strftime(tm, sizeof(tm), "%Y-%m-%d %H:%M:%S", &lt);
  }
  uint32_t tot = R.minutes * 60, el = (R.phase == PH_MAIN && mainStartMs) ? (millis() - mainStartMs) / 1000 : 0;
  int pct = tot ? (int)(el * 100 / tot) : 0;
  if (pct > 99) pct = 99;
  float temp = chipTemp;
  if (isnan(temp) || isinf(temp)) temp = 0;
  webStep = 5;
  static char b[1700];                          // static: kept off the web task stack
  snprintf(b, sizeof(b),
           "{\"fw\":\"%s\",\"build\":\"%s\",\"otaweb\":%d,\"up\":%lu,\"reason\":\"%s\",\"time\":\"%s\",\"conn\":%s,\"ap\":%s,"
           "\"ssid\":\"%s\",\"rssi\":%d,\"ip\":\"%s\",\"chip\":\"%s\",\"rev\":%u,\"cores\":%u,\"mhz\":%u,\"flash\":%lu,"
           "\"pstot\":%lu,\"psfree\":%lu,\"heap\":%lu,\"heapmin\":%lu,\"temp\":%.1f,\"c0\":%d,\"c1\":%d,\"sd\":%s,\"ff\":%s,\"sfree\":%.0f,"
           "\"life\":\"%s\",\"defmin\":%d,\"boots\":%d,\"phase\":%u,\"out\":%u,\"stage\":%d,\"el\":%lu,\"tot\":%lu,\"pct\":%d,\"stop\":%d,"
           "\"rep\":\"%s\",\"names\":[%s],\"st\":[",
           FW_VERSION, __DATE__ " " __TIME__, OTA_WEB, (unsigned long)(millis() / 1000), startReason, tm,
           conn ? "true" : "false", apMode ? "true" : "false", apMode ? AP_SSID : wifiSsid(wifiNet), conn ? (int)WiFi.RSSI() : 0,
           ipText.c_str(), chipModel, chipRev, chipCores, (unsigned)getCpuFrequencyMhz(), (unsigned long)flashBytes,
           (unsigned long)psramBytes, (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned long)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (double)temp, (int)cpuLoad[0], (int)cpuLoad[1], sdActive ? "true" : "false", ffOk ? "true" : "false", (double)storeFree,
           lifeBuf, TEST_MINUTES, BOOT_RESTARTS, (unsigned)R.phase, (unsigned)R.outcome, R.curStage < NSTAGE ? (int)R.curStage : -1,
           (unsigned long)el, (unsigned long)tot, pct, testAbort ? 1 : 0, R.phase == PH_DONE ? R.report : "", namesJson);
  webStep = 6;
  String out = String(b) + sb + "]}";
  webStep = 7;
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", out);
  webStep = 8;
  uint32_t took = millis() - t0;
  static int statusLogged = 0;
  if (statusLogged < 1) { statusLogged++; logF("Web: first /status answered to %s (%u bytes, %lu ms)", webLastFrom, (unsigned)out.length(), (unsigned long)took); }
  static uint32_t slowNotes = 0;
  if (took > 1000 && slowNotes < 20) { slowNotes++; logF("Web: /status took %lu ms (slow)", (unsigned long)took); }
  webStep = 0;
}

// Called every second by the monitor task: a /status request that takes over 3 s is written to the log with its step
void webStuckWatch() {
  static unsigned long reportedFor = 0;
  int st = webStep;
  unsigned long at = webStepAt;
  if (!st || at == reportedFor || millis() - at < 3000) return;
  reportedFor = at;
  trail("web stuck step %d", st);
  logF("ERROR Web: /status has been stuck for %lu s at step %d (%s) - free internal RAM %u, core 0 %d%%, core 1 %d%%",
       (millis() - at) / 1000, st, WEB_STEP_NAME[st < 9 ? st : 0], (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
       (int)cpuLoad[0], (int)cpuLoad[1]);
}

void handleTestStart() {
  if (!requireLogin()) return;
  if (R.phase == PH_BOOT || R.phase == PH_MAIN || testRunning) { server.send(409, "text/plain; charset=utf-8", "A test is already running"); return; }
  int m = server.arg("m").toInt();
  if (m != 5 && m != 10 && m != 15 && m != 30 && m != 60) m = TEST_MINUTES;
  size_t ls = logSize();
  memset(&R, 0, sizeof(R));
  R.magic = REC_MAGIC;
  R.phase = PH_BOOT;
  R.curStage = 255;
  R.minutes = m;
  R.bootTarget = BOOT_RESTARTS;
  R.pressEpoch = timeValid() ? (uint32_t)time(nullptr) : 0;
  R.logStart = ls;
  crashText = "";
  crashSave();
  if (!recSave()) {
    memset(&R, 0, sizeof(R));
    R.curStage = 255;
    logLine("ERROR: the test could not be started - the board's NVS memory did not save the test record");
    server.send(500, "text/plain; charset=utf-8", "Cannot save the test record in NVS (full?) - the test was not started");
    return;
  }
  guardMagic = 0x47524431;
  guardCount = 0;
  logF("=== Health test started from the web page (%s): main test %d min, %d restarts first ===",
       server.client().remoteIP().toString().c_str(), m, BOOT_RESTARTS);
  logLine("Board before the test: " + memoryText());
  server.send(200, "text/plain; charset=utf-8", "OK");
  restartAt = millis();
  restartRequest = true;                        // loop() restarts once the answer has been sent
}

void handleTestStop() {
  if (!requireLogin()) return;
  if (!testRunning) { server.send(409, "text/plain; charset=utf-8", "No test is running"); return; }
  testAbort = true;
  logLine("Stop pressed on the web page - the test ends after the current step");
  server.send(200, "text/plain; charset=utf-8", "OK");
}

// A report name from the web page: only a plain file name in the reports folder
bool reportNameOk(const String &n) {
  return n.length() > 5 && n.length() < 60 && n.indexOf('/') < 0 && n.indexOf('\\') < 0 && n.indexOf("..") < 0 && n.endsWith(".html");
}

void sendReport(bool download) {
  if (!requireLogin()) return;
  String n = server.hasArg("f") ? server.arg("f") : String(R.report);
  if (n == "memory" || (!storeOk && memReport.s.length())) {
    if (!memReport.s.length()) { server.send(404, "text/plain; charset=utf-8", "No report yet"); return; }
    if (download) server.sendHeader("Content-Disposition", "attachment; filename=\"health_report.html\"");
    server.send(200, "text/html; charset=utf-8", memReport.s);
    return;
  }
  if (!reportNameOk(n)) { server.send(404, "text/plain; charset=utf-8", "No report yet - run a test first"); return; }
  File f = store().open(String(REPORT_DIR) + "/" + n, "r");
  if (!f) { server.send(404, "text/plain; charset=utf-8", "Report not found"); return; }
  if (download) server.sendHeader("Content-Disposition", "attachment; filename=\"" + n + "\"");
  server.sendHeader("Cache-Control", "no-store");
  server.streamFile(f, "text/html; charset=utf-8");
  f.close();
}

void handleReport() { sendReport(false); }
void handleReportDownload() { sendReport(true); }

void handleReports() {
  if (!requireLogin()) return;
  String j = "{\"where\":\"" + String(sdActive ? "SD card" : (ffOk ? "board flash" : "memory only")) + "\",\"files\":[";
  int count = 0;
  if (storeOk) {
    File d = store().open(REPORT_DIR);
    if (d && d.isDirectory()) {
      File f = d.openNextFile();
      while (f && count < 100) {
        String nm = f.name();
        int sl = nm.lastIndexOf('/');
        if (sl >= 0) nm = nm.substring(sl + 1);
        if (!f.isDirectory() && nm.endsWith(".html")) {
          j += String(count++ ? "," : "") + "{\"n\":\"" + jsonSafe(nm) + "\",\"s\":" + String((unsigned long)f.size()) + "}";
        }
        f.close();
        f = d.openNextFile();
      }
    }
    if (d) d.close();
  } else if (memReport.s.length()) {
    j += "{\"n\":\"memory\",\"s\":" + String(memReport.s.length()) + "}";
  }
  j += "]}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json; charset=utf-8", j);
}

void handleReportDelete() {
  if (!requireLogin()) return;
  String n = server.arg("f");
  if (!reportNameOk(n) || !storeOk) { server.send(400, "text/plain; charset=utf-8", "Bad name"); return; }
  bool ok = store().remove(String(REPORT_DIR) + "/" + n);
  storeDirty = true;
  if (ok) logLine("Report deleted: " + n);
  server.send(ok ? 200 : 500, "text/plain; charset=utf-8", ok ? "OK" : "Delete failed");
}

void handleLog() {
  if (!requireLogin()) return;
  String body = "No log yet.";
  if (storeOk) {
    xSemaphoreTake(logMutex, portMAX_DELAY);
    File f = store().open(LOG_PATH, "r");
    if (f) {
      size_t sz = f.size();
      if (sz > 12288) f.seek(sz - 12288);       // the last 12 KB
      body = f.readString();
      f.close();
    }
    xSemaphoreGive(logMutex);
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/plain; charset=utf-8", body);
}

void handleLogDownload() {
  if (!requireLogin()) return;
  if (!storeOk) { server.send(404, "text/plain; charset=utf-8", "No storage"); return; }
  xSemaphoreTake(logMutex, portMAX_DELAY);
  File f = store().open(LOG_PATH, "r");
  if (!f) { xSemaphoreGive(logMutex); server.send(404, "text/plain; charset=utf-8", "The log is empty"); return; }
  server.sendHeader("Content-Disposition", "attachment; filename=\"test_log.txt\"");
  server.sendHeader("Cache-Control", "no-store");
  server.streamFile(f, "text/plain; charset=utf-8");
  f.close();
  xSemaphoreGive(logMutex);
}

void handleLogClear() {
  if (!requireLogin()) return;
  if (!storeOk) { server.send(500, "text/plain; charset=utf-8", "No storage"); return; }
  xSemaphoreTake(logMutex, portMAX_DELAY);
  bool ok = !store().exists(LOG_PATH) || store().remove(LOG_PATH);
  xSemaphoreGive(logMutex);
  storeDirty = true;
  if (!ok) { server.send(500, "text/plain; charset=utf-8", "Cannot delete the log file"); return; }
  if (R.phase == PH_MAIN) R.logStart = 0;       // the report shows the log from the new start
  logLine("Log cleared from the web page");
  server.send(200, "text/plain; charset=utf-8", "OK");
}

void handleRestart() {
  if (!requireLogin()) return;
  logLine("Restart from the web page");
  server.send(200, "text/plain; charset=utf-8", "OK");
  restartAt = millis();
  restartRequest = true;
}

#if OTA_WEB
// The firmware arrives here in pieces and is written straight to the update partition
void handleUpdateData() {
  HTTPUpload &up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    updateOk = false;
    updateError = "";
    updateFirst = true;
    updateAuthed = server.authenticate(WEB_USER, ACCESS_CODE);
    if (!updateAuthed) { updateError = "Not logged in"; return; }
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) { updateError = String("Cannot start: ") + Update.errorString(); return; }
    logLine("Firmware update from the web page starts" + String(testRunning ? " (this stops the running test)" : ""));
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (!updateAuthed || updateError.length()) return;
    if (updateFirst) {
      updateFirst = false;
      if (up.currentSize == 0 || up.buf[0] != 0xE9) { updateError = "This is not an ESP32 firmware .bin file"; Update.abort(); return; }
    }
    if (Update.write(up.buf, up.currentSize) != up.currentSize) { updateError = String("Write failed: ") + Update.errorString(); Update.abort(); }
  } else if (up.status == UPLOAD_FILE_END) {
    if (!updateAuthed || updateError.length()) return;
    if (Update.end(true)) updateOk = true;
    else updateError = String("Finish failed: ") + Update.errorString();
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    updateError = "Upload aborted";
  }
}

void handleUpdateDone() {
  if (!requireLoginAlways()) return;
  if (updateOk) {
    logLine("Firmware update done - restarting");
    server.send(200, "text/plain; charset=utf-8", "OK");
    delay(500);
    ESP.restart();
  } else {
    logLine("Firmware update failed: " + updateError);
    server.send(500, "text/plain; charset=utf-8", updateError.length() ? updateError : String("Unknown error"));
  }
}
#endif

void webTask(void *arg) {
  (void)arg;
  while (true) {
    server.handleClient();
    webBeat = millis();                         // for the self-check: the web task is alive
    vTaskDelay(pdMS_TO_TICKS(2));
  }
}

// ---------- Web server self-check ----------
String agoText(unsigned long s) {
  if (s < 60) return String(s) + " s ago";
  if (s < 3600) return String(s / 60) + " min ago";
  return String(s / 3600) + " h " + String((s % 3600) / 60) + " min ago";
}

// Asks the board's own web server for /ping, like a browser would. Returns the answer time in ms, or -1.
long webSelfTest() {
  WiFiClient c;
  IPAddress me = apMode ? WiFi.softAPIP() : WiFi.localIP();
  unsigned long t0 = millis();
  if (!c.connect(me, 80, 3000)) return -1;
  c.print("GET /ping HTTP/1.1\r\nHost: board\r\nConnection: close\r\n\r\n");
  String got;
  while (millis() - t0 < 5000 && got.indexOf("pong") < 0) {
    while (c.available() && got.length() < 300) got += (char)c.read();
    if (!c.connected() && !c.available()) break;
    delay(5);
  }
  c.stop();
  return got.indexOf("pong") >= 0 ? (long)(millis() - t0) : -1;
}

// The web server counts as working while its task keeps running (its heartbeat is at most 10 s old)
String webHealthText(bool &ok) {
  unsigned long beat = (millis() - webBeat) / 1000;
  ok = webBeat && beat < 10;
  String s;
  if (!ok) s = "NOT running - the web task has been stuck for " + String(beat) + " s";
  else {
    long ms = webSelfTest();
    s = ms >= 0 ? "running - answered its own test in " + String(ms) + " ms"
                : String("running (its own test request got no answer in 5 s)");
  }
  s += " \xC2\xB7 " + String((unsigned long)webRequests) + " requests";
  if (webLastAt) s += ", last " + agoText((millis() - webLastAt) / 1000) + " (" + webLastFrom + ")";
  if (webStep) s += " \xC2\xB7 /status in progress for " + String((millis() - webStepAt) / 1000) + " s at step " + String((int)webStep);
  s += " \xC2\xB7 web task stack left " + String(webTaskHandle ? (unsigned)uxTaskGetStackHighWaterMark(webTaskHandle) : 0) + " bytes";
  return s;
}

// Called by the monitor task: the first check a minute after start, then every WEB_CHECK_MINUTES
void webHealthService() {
  static unsigned long next = 60000;
  static bool bad = false;
  if ((long)(millis() - next) < 0) return;
  next = millis() + WEB_CHECK_MINUTES * 60000UL;
  bool ok;
  String t = webHealthText(ok);
  if (!ok && !bad) logLine("ERROR Web server: " + t);
  else if (ok && bad) logLine("Web server: working again - " + t);
  else logLine("Web server: " + t);
  bad = !ok;
}

#if OTA_ARDUINO
void otaStart() {
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.setPassword(ACCESS_CODE);
  ArduinoOTA.onStart([]() { logLine("Arduino IDE update starts"); });
  ArduinoOTA.onError([](ota_error_t error) { Serial.printf("OTA error %u\n", (unsigned)error); });
  ArduinoOTA.begin();
}
#endif

// ---------- Wi-Fi ----------
const char *backupSsid() {
#ifdef WIFI2_OPTIONAL
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Waddress"
  if (&WIFI_SSID2 == nullptr || &WIFI_PASS2 == nullptr) return nullptr;
#pragma GCC diagnostic pop
#endif
  const char *s = WIFI_SSID2;
  return (s && s[0]) ? s : nullptr;
}
const char *wifiSsid(int n) { return n ? backupSsid() : WIFI_SSID; }

void wifiJoin(int n) {
  wifiNet = n;
  WiFi.disconnect();
  if (n == 0 && USE_STATIC_IP) WiFi.config(CFG_IP, CFG_GW, CFG_MASK, CFG_DNS1, CFG_DNS2);
  else WiFi.config(IPAddress((uint32_t)0), IPAddress((uint32_t)0), IPAddress((uint32_t)0));
  WiFi.begin(n ? WIFI_SSID2 : WIFI_SSID, n ? WIFI_PASS2 : WIFI_PASS);
}

// Called once a second: moves to the other network when the one in use is gone, and back to the main one
void wifiBackup() {
  static unsigned long lastTry = 0, nextScan = 0;
  static bool down = false;
  static int lastNet = -1;
  if (apMode || !backupSsid()) return;
  if (WiFi.status() == WL_CONNECTED) {
    down = false;
    if (lastNet < 0) lastNet = wifiNet;
    if (wifiNet != lastNet) {
      lastNet = wifiNet;
      ipText = WiFi.localIP().toString();
      logLine(String("Wi-Fi: ") + (wifiNet ? "on the backup network " : "back on the main network ") + wifiSsid(wifiNet) + ", IP " + ipText);
    }
    if (wifiNet == 1 && !testRunning) {           // on the backup: is the main network back? (not during a test)
      if (!nextScan) nextScan = millis() + WIFI_MAIN_CHECK_MINUTES * 60000UL;
      if ((long)(millis() - nextScan) >= 0) {
        int n = WiFi.scanComplete();
        if (n == WIFI_SCAN_FAILED) WiFi.scanNetworks(true);
        else if (n >= 0) {
          bool seen = false;
          for (int i = 0; i < n; i++) if (WiFi.SSID(i) == WIFI_SSID && WiFi.RSSI(i) > -85) seen = true;
          WiFi.scanDelete();
          nextScan = millis() + WIFI_MAIN_CHECK_MINUTES * 60000UL;
          if (seen) {
            logLine(String("Wi-Fi: the main network ") + WIFI_SSID + " is back in range - moving back to it");
            wifiJoin(0);
            lastTry = millis();
            down = true;
          }
        }
      }
    } else nextScan = 0;
    return;
  }
  if (!down) { down = true; lastTry = millis(); return; }
  if (millis() - lastTry >= WIFI_SWITCH_SECONDS * 1000UL) {
    int other = 1 - wifiNet;
    logLine(String("Wi-Fi: ") + wifiSsid(wifiNet) + " is not available - trying " + wifiSsid(other));
    wifiJoin(other);
    lastTry = millis();
  }
}

void wdStart() {
  if (wdMagic != 0x57694669) { wdMagic = 0x57694669; wdTries = 0; wdDownSec = 0; }
}

// Notes Wi-Fi drops in the log, and restarts the board after a long time without Wi-Fi (never during a test)
void wifiWatch() {
  static unsigned long lostAt = 0;
  bool up = !apMode && WiFi.status() == WL_CONNECTED;
  if (!up && !lostAt) lostAt = millis() ? millis() : 1;
  else if (up && lostAt) {
    unsigned long s = (millis() - lostAt) / 1000;
    lostAt = 0;
    if (wdTries) { logF("Wi-Fi: connected again after %u watchdog restart(s)", (unsigned)wdTries); wdTries = 0; wdDownSec = 0; }
    if (s >= 10) logF("Wi-Fi: the connection was lost for %lu s", s);
  }
#if WIFI_RESTART
  if (up || testRunning || R.phase == PH_MAIN || Update.isRunning() || (apMode && WiFi.softAPgetStationNum() > 0)) return;
  unsigned long waitMin = (wdTries > 0 && wdTries % WIFI_RESTART_TRIES == 0) ? WIFI_PAUSE_MINUTES : WIFI_RESTART_MINUTES;
  unsigned long down = (millis() - lostAt) / 1000;
  if (down < waitMin * 60UL) return;
  wdTries++;
  wdDownSec += down;
  logF("Wi-Fi: no connection for %lu min - restarting to try again (restart %u)", down / 60, (unsigned)wdTries);
  delay(300);
  ESP.restart();
#endif
}

void onWifiDrop(WiFiEvent_t event, WiFiEventInfo_t info) {
  (void)event;
  (void)info;
  wifiDropCount++;
}

// ---------- Setup / loop ----------
void setup() {
  trailBoot();                                  // keep the crash trail of the run before
  wdStart();
  setenv("TZ", TZ_INFO, 1);                     // local time in the log from the first line
  tzset();
  Serial.begin(115200);
  delay(100);
  logMutex = xSemaphoreCreateMutex();
  prefsMutex = xSemaphoreCreateMutex();
#if LOG_SYSTEM_ERRORS
  oldVprintf = esp_log_set_vprintf(sysLogHook);
  esp_log_level_set("*", ESP_LOG_WARN);
#endif
  int why = (int)esp_reset_reason();
  bool psOk = psramChipSize() > 0;
  Serial.printf("\n=== %s, start reason: %s, PSRAM %s ===\n", FW_VERSION, resetReasonText(why).c_str(), psOk ? "found" : "NOT FOUND");
  coreDumpInfo = coreDumpRead(coreDumpAddrs);
  lifeUpdate(why, psOk);
  // Board facts for the web page, read once here
  strncpy(chipModel, ESP.getChipModel(), sizeof(chipModel) - 1);
  chipRev = ESP.getChipRevision();
  chipCores = ESP.getChipCores();
  flashBytes = flashChipSize();
  psramBytes = psramChipSize();
  strncpy(startReason, resetReasonText(why).c_str(), sizeof(startReason) - 1);
  strncpy(lifeBuf, jsonSafe(lifeText()).c_str(), sizeof(lifeBuf) - 1);

  // Storage for the log and reports: SD card (when SDCARD is 1 and a card works), else board flash
  ffOk = FFat.begin(true);
  if (SDCARD) sdActive = sdStart();
  storeOk = sdActive || ffOk;
  if (storeOk) storeRefresh();
  else Serial.println("No storage: FFat did not start (partition scheme?) and no SD card - log goes to the serial port only");

  prefs.begin("health", false);
  recLoad();
  pinMode(0, INPUT_PULLUP);

  // ----- Restart test: record this start, then restart again until all are done -----
  bool startMain = false, interrupted = false, cancelled = false;
  if (R.phase == PH_BOOT) {
    if (digitalRead(0) == LOW) {                // BOOT button held while it starts: cancel the test
      R.phase = PH_DONE;
      R.outcome = OUT_STOPPED;
      R.curStage = 255;
      bootStageResult();
      addText(R.st[S_BOOT].detail, sizeof(R.st[S_BOOT].detail), " · cancelled with the BOOT button");
      for (int i = 1; i < NSTAGE; i++) { R.st[i].state = ST_SKIP; strncpy(R.st[i].detail, "not run - the test was cancelled", sizeof(R.st[i].detail) - 1); }
      recSave();
      logLine("Restart test cancelled with the BOOT button");
      cancelled = true;
    } else {
      if (R.bootDone < R.bootTarget && R.bootDone < BOOT_MAX) {
        uint32_t sz = psramChipSize();
        R.bootReason[R.bootDone] = (uint8_t)why;
        R.bootPsram[R.bootDone] = sz ? 1 : 0;
        if (sz) {
          if (!R.bootFound || sz < R.bootPsMin) R.bootPsMin = sz;
          if (sz > R.bootPsMax) R.bootPsMax = sz;
          R.bootFound++;
        }
        if (isCrashReason(why)) R.bootCrash++;
        R.bootDone++;
        logF("Restart test %u/%u: PSRAM %s, start reason: %s", (unsigned)R.bootDone, (unsigned)R.bootTarget,
             sz ? (sizeText(sz) + " found").c_str() : "MISSING", resetReasonText(why).c_str());
        if (isCrashReason(why)) {
          if (coreDumpInfo.length()) logLine("Core dump: " + coreDumpInfo + "\n  " + addr2lineCmd(coreDumpAddrs));
          if (lastTrail.length()) logLine("Last steps before the crash:\n" + lastTrail);
        }
      }
      if (guardMagic != 0x47524431) { guardMagic = 0x47524431; guardCount = 0; }   // power cut: start counting again
      guardCount++;
      bool saved = recSave();
      if (R.bootDone < R.bootTarget && saved && guardCount <= (uint32_t)R.bootTarget + 5) {
        Serial.flush();
        delay(50);
        ESP.restart();
      }
      if (R.bootDone < R.bootTarget) {          // progress is not being saved: stop restarting
        logLine("ERROR: the restart test stopped early - its progress could not be saved in NVS");
        R.bootTarget = R.bootDone;
      }
      bootStageResult();
      R.phase = PH_MAIN;
      R.curStage = 255;
      recSave();
      logLine("Restart test done: " + String(R.st[S_BOOT].detail));
      startMain = true;
    }
  } else if (R.phase == PH_MAIN) {
    interrupted = true;                         // the main test was running when the board restarted
  }

  // ----- Normal start -----
  logF("Boot %s (built %s %s), %s, log on %s", FW_VERSION, __DATE__, __TIME__, coreVersionText().c_str(),
       sdActive ? "the SD card" : (ffOk ? "board flash" : "nothing (serial only)"));
  logLine("Start reason: " + resetReasonText(why) + " · PSRAM " + (psOk ? sizeText(psramChipSize()) : String("NOT FOUND")) +
          " · starts so far: " + lifeText());
  if (isCrashReason(why) && !interrupted) {
    if (coreDumpInfo.length()) logLine("Core dump of the crash: " + coreDumpInfo + "\n  " + addr2lineCmd(coreDumpAddrs));
    if (lastTrail.length()) logLine("Last steps before the crash:\n" + lastTrail);
  }
  logLine("Memory at start: " + memoryText());

  WiFi.onEvent(onWifiDrop, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);                         // full speed for the download test
  for (int n = 0; n <= (backupSsid() ? 1 : 0) && WiFi.status() != WL_CONNECTED; n++) {
    wifiJoin(n);
    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) delay(250);
  }
  if (WiFi.status() == WL_CONNECTED) {
    ipText = WiFi.localIP().toString();
    wifiFoundAtStart = true;
    logLine(String("Wi-Fi: joined ") + wifiSsid(wifiNet) + ", IP " + ipText + ", signal " + WiFi.RSSI() + " dBm");
    configTzTime(TZ_INFO, NTP1, NTP2, NTP3);      // time servers by IP address: no name lookup (see the Settings)
    for (int i = 0; i < 30 && !timeValid(); i++) delay(500);
    logLine(timeValid() ? "Time: " + nowString() : String("Time: not synced yet"));
  } else {
    apMode = true;
    WiFi.mode(WIFI_AP);
    WiFi.softAP(AP_SSID, AP_PASS);
    ipText = WiFi.softAPIP().toString();
    logLine("Wi-Fi: not found - own network " AP_SSID " started, IP " + ipText);
  }

  server.on("/", handleRoot);
  server.on("/admin", HTTP_GET, handleAdminPage);
  server.on("/status", handleStatus);
  server.on("/ping", handlePing);
  server.on("/test/start", HTTP_POST, handleTestStart);
  server.on("/test/stop", HTTP_POST, handleTestStop);
  server.on("/report", HTTP_GET, handleReport);
  server.on("/report/download", HTTP_GET, handleReportDownload);
  server.on("/report/delete", HTTP_POST, handleReportDelete);
  server.on("/reports", HTTP_GET, handleReports);
  server.on("/log", handleLog);
  server.on("/log/download", HTTP_GET, handleLogDownload);
  server.on("/logclear", HTTP_POST, handleLogClear);
  server.on("/restart", HTTP_POST, handleRestart);
#if OTA_WEB
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateData);
#endif
  server.begin();
  // On core 1: core 0 is left to Wi-Fi and the network, so the page keeps answering
  xTaskCreatePinnedToCore(webTask, "web", 12288, NULL, 1, &webTaskHandle, 1);
#if OTA_ARDUINO
  otaStart();
#endif
  xTaskCreatePinnedToCore(monTask, "mon", 8192, NULL, 2, NULL, 1);

  if (interrupted) testInterrupted(why);
  if (cancelled) {                              // report of the cancelled test (after Wi-Fi, so it has the time)
    R.endEpoch = timeValid() ? (uint32_t)time(nullptr) : 0;
    makeReport(false);
    recSave();
  }
  if (startMain) testMainStart();
  logLine(String("Ready: http://") + ipText + "/");
  sysLogFlush();
}

void loop() {
#if OTA_ARDUINO
  ArduinoOTA.handle();
#endif
  if (millis() - lastSysLog >= 1000) {          // system errors and warnings into the log file
    lastSysLog = millis();
    sysLogFlush();
  }
  if (restartRequest && millis() - restartAt > 1000) {
    Serial.flush();
    ESP.restart();
  }
  if (storeOk && millis() - lastStore > (storeDirty ? 5000UL : 30000UL)) {   // reading free space can be slow on big SD cards
    lastStore = millis();
    storeRefresh();
  }
  if (millis() - lastUi >= 1000) {
    lastUi = millis();
    wifiBackup();
    wifiWatch();
  }
  delay(10);
}
