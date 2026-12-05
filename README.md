# ESP32-S3 board health test

An Arduino sketch that checks whether an ESP32-S3 board is healthy before you build it into a project. It tests both CPU cores, the PSRAM and Wi-Fi under load. At the end it shows **BOARD HEALTHY** or **BOARD NOT HEALTHY** on a web page and saves an HTML report you can view or download.

It was written after a board with 8 MB of octal PSRAM (N16R8) kept crashing in a network-heavy project: PSRAM was sometimes missing after a restart, and memory was being damaged under Wi-Fi load. A second board with the same firmware ran fine. This test finds that kind of board in 5 to 15 minutes.

## What it checks

| # | Test | What it does |
|---|------|--------------|
| 1 | PSRAM found at every start | Restarts the board 50 times and counts how often PSRAM was found (a healthy board: every time) |
| 2 | Chip, flash and PSRAM size | Checks chip model, CPU speed, flash size and PSRAM size against what the board should have |
| 3 | CPU core 0 and core 1 | Both cores at once: integer, prime sieve, float, double, ChaCha20 (RFC 8439 test vector) and SHA-256, all with known answers |
| 4 | CPU speed | Benchmarks per core (ChaCha20, SHA-256, integer, float) to compare between boards |
| 5 | Internal RAM | Pattern tests on internal and DMA-capable RAM |
| 6 | PSRAM data patterns | About 7 MB tested with 12 patterns: zeros, ones, 0x55/0xAA, walking ones/zeros, own address, random, 8/16/32-bit and mixed access |
| 7 | PSRAM through the cache | Both cores copy and check 1 MB blocks at the same time (PSRAM to PSRAM, through internal RAM, odd addresses, overlapping moves) |
| 8 | PSRAM while Wi-Fi downloads | Repeated 10 MB downloads while both cores check PSRAM; each download's SHA-256 must be the same every time |
| 9 | Stability | Heap integrity checks every 10 s, stack headroom of every task, system error messages, chip temperature |

A crash during the test is also caught: the next start reads the reset reason, the last steps (kept in RTC memory) and the core dump, and puts them in the report together with the `addr2line` command to decode the addresses.

## What you need

- An ESP32-S3 board with PSRAM. Made for N16R8 (16 MB flash, 8 MB octal PSRAM). For other sizes, change `EXPECT_PSRAM_MB` and `EXPECT_FLASH_MB` in the sketch.
- Arduino IDE with the ESP32 core by Espressif. Tested with **core 3.3.12** (ESP-IDF 5.5) in Arduino IDE 1.8.19.
- Wi-Fi with internet access (for the download part).
- Optional: an SD card. Without one, the log and reports go to the board's flash.

## Setup

1. Download this repository (**Code > Download ZIP**) and unzip it.
2. In the `board_health_test` folder:
   - copy `wifi_settings_example.h` to `wifi_settings.h` and fill in your Wi-Fi name and password,
   - copy `login_example.h` to `login.h` and choose your own user name and access code.
3. Open `board_health_test.ino` in the Arduino IDE (`web_pages.h` opens as a second tab).
4. Tools menu:
   - Board: **ESP32S3 Dev Module**
   - PSRAM: **OPI PSRAM**
   - Flash Size: **16MB**
   - Partition Scheme: **16M Flash (3MB APP/9.9MB FATFS)** (it has a coredump partition, so crash details are saved)
5. Upload, open the Serial Monitor (115200) to see the board's address, and open `http://<board address>/` in a browser.

The SD card pins in the sketch (`SD_MOSI 13`, `SD_MISO 12`, `SD_SCLK 14`, `SD_CS 10`) fit one specific board. Change them for yours, or set `SDCARD` to `0`.

## Running a test

Choose the length (5, 10 or 15 minutes, or 30/60 minutes as a soak test) and press **Start test**.

- The board first restarts 50 times. The page is offline for 1-2 minutes and reconnects by itself. To cancel during this part, hold the BOOT button while the board restarts.
- Then the main test runs for the chosen time. The page shows the stage, a progress bar and each result as it comes in.
- At the end the page shows the verdict and **View report** / **Download report**. All reports stay under **Saved reports**.

Keep the board powered and on Wi-Fi during the test. A restart during the test (power cut, firmware upload) makes the report say "TEST NOT COMPLETE".

**Internet use:** the Wi-Fi part downloads test files for about 40% of the test time, which can add up to several hundred MB on a fast connection.

## Reading the report

- **FAIL**: a wrong value, missing PSRAM, a crash or heap damage. Treat the board as suspect.
- **WARN**: worth a look, but not proof of a hardware fault (for example no internet for the downloads, or one core much slower than the other).
- Compare the benchmark numbers with another board running the same firmware. A board that is much slower than its twin is suspect too.
- For memory errors, the report gives the first failing address, the expected and read values, and a second read: "right the second time" points to a read error, "still wrong" to a stored value that was damaged.

## Settings worth knowing

At the top of the sketch:

| Setting | Default | Meaning |
|---------|---------|---------|
| `BOOT_RESTARTS` | 50 | Restarts in the restart test (0 = skip, at most 100) |
| `TEST_MINUTES` | 10 | Length chosen first on the page |
| `EXPECT_PSRAM_MB` / `EXPECT_FLASH_MB` | 8 / 16 | Sizes the board should have (0 = any) |
| `PS_RESERVE_KB` | 768 | PSRAM left free for Wi-Fi during the PSRAM tests |
| `DL_URL1`-`DL_URL3` | public test files | Files for the download part (plain HTTP) |
| `REQUIRE_LOGIN` | 1 | 0 = no login on the web page |
| `SDCARD` | 1 | 0 = log and reports in board flash only |
| `AP_PASS` | boardtest123 | Password of the board's own network when it cannot join yours. **Change it.** |

## Why the web pages are in a separate file

The Arduino IDE adds its own lines (function declarations and `#line` markers) to the `.ino` while it builds. With long web pages inside the `.ino`, those lines can end up inside the page text. The page then loads but stays on "connecting", and Firefox's console shows *"private names aren't valid in this context"*. Keeping the pages in `web_pages.h` avoids this, because the IDE never changes `.h` files.

## License

MIT - see [LICENSE](LICENSE).
