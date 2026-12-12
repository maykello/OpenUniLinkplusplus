#include "Logger.h"
#include "UsbDrive.h"
#include "AudioPlayer.h"
#include "Diagnostics.h"
#include <FS.h>
#include <esp_attr.h>
#include <esp_system.h>
#include <strings.h>

// UWAGA: NIE WOLNO includowac Config.h w tym pliku!
// Config.h zawiera `#define Serial Logger`, co powodowaloby nieskonczona
// rekursje w write() -> ::Serial.write() -> Logger::write() -> stack overflow.
// Stale z Config.h uzywane w tym pliku kopiujemy recznie ponizej:
static constexpr int CRASHLOG_MAX_FILES_LOCAL = 10;  // musi byc zgodne z CRASHLOG_MAX_FILES w Config.h

LoggerClass Logger;

// Logi pisze kilka zadan naraz (magistrala, audio, USB, petla glowna).
static portMUX_TYPE s_blackboxMux = portMUX_INITIALIZER_UNLOCKED;

// Bufor kolowy w .noinit: przezywa restart po panic/WDT (nie po wlaczeniu zasilania).
static constexpr size_t   BB_SIZE  = LoggerClass::BLACKBOX_SIZE;
static constexpr uint32_t BB_MAGIC = 0x424C4B42;
static __NOINIT_ATTR char     blackboxBuf[BB_SIZE];
static __NOINIT_ATTR uint32_t blackboxHead;
static __NOINIT_ATTR uint32_t blackboxTail;
static __NOINIT_ATTR uint32_t blackboxFull;
static __NOINIT_ATTR uint32_t blackboxMagic;
static __NOINIT_ATTR uint32_t blackboxLastMs;   // millis() ostatniego wpisu

static inline void addToBlackbox(uint8_t c) {
    blackboxBuf[blackboxHead] = (char)c;
    blackboxHead = (blackboxHead + 1) % BB_SIZE;
    if (blackboxHead == blackboxTail) {
        blackboxTail = (blackboxTail + 1) % BB_SIZE;
        blackboxFull = 1;
    }
}

void LoggerClass::begin(unsigned long baud) {
    restoreBlackbox();
#if !ARDUINO_USB_CDC_ON_BOOT
    // Bez bufora nadawczego kazdy printf czeka, az bajty zejda do 128-bajtowego
    // FIFO UART — zadanie magistrali nie moze na tym stac.
    ::Serial.setTxBufferSize(8192);
#endif
    ::Serial.begin(baud);

    // WiFi nie jest w ogole inicjalizowane; zatrzymujemy ewentualny kontroler BT.
    btStop();
    ::Serial.println("\n[Logger] Tryb offline (WiFi/BT wylaczone).");
}

size_t LoggerClass::write(uint8_t c) {
    portENTER_CRITICAL(&s_blackboxMux);
    if (blackboxMagic == BB_MAGIC) addToBlackbox(c);
    portEXIT_CRITICAL(&s_blackboxMux);
    ::Serial.write(c);
    return 1;
}

size_t LoggerClass::write(const uint8_t *buffer, size_t size) {
    const uint32_t nowMs = millis();
    portENTER_CRITICAL(&s_blackboxMux);
    if (blackboxMagic == BB_MAGIC) {
        for (size_t i = 0; i < size; i++) {
            addToBlackbox(buffer[i]);
        }
        blackboxLastMs = nowMs;
    }
    portEXIT_CRITICAL(&s_blackboxMux);
    ::Serial.write(buffer, size);
    return size;
}

size_t LoggerClass::printf(const char *format, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, format);
    const int n = vsnprintf(buf, sizeof(buf), format, ap);
    va_end(ap);
    if (n <= 0) return 0;
    const size_t len = (n < (int)sizeof(buf)) ? (size_t)n : sizeof(buf) - 1;
    return write((const uint8_t*)buf, len);
}

void LoggerClass::flush() {
    ::Serial.flush();
}

// =============================================================================
// CrashLog — rotacja i zrzut migawki na pendrive USB
// =============================================================================

static const char* espResetReasonName() {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_SW:        return "SW_RESET";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_WDT:       return "WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        case ESP_RST_SDIO:      return "SDIO";
        default:                return "UNKNOWN";
    }
}

static const char* crashBaseName(const char* path) {
    if (!path) return "";
    const char* slash = strrchr(path, '/');
    return slash ? (slash + 1) : path;
}

static int findMaxCrashNumber(fs::FS& fs, int& outCount) {
    outCount = 0;
    int maxNum = 0;

    File dir = fs.open("/CrashLogs");
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return 0;
    }

    File entry = dir.openNextFile();
    while (entry) {
        const char* base = crashBaseName(entry.name());
        if (strncasecmp(base, "crash_", 6) == 0) {
            int num = atoi(base + 6);
            if (num > maxNum) maxNum = num;
            outCount++;
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();
    return maxNum;
}

static void deleteOldestCrashLog(fs::FS& fs) {
    int minNum = 999999;
    char minName[64] = {};

    File dir = fs.open("/CrashLogs");
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return;
    }

    File entry = dir.openNextFile();
    while (entry) {
        const char* base = crashBaseName(entry.name());
        if (strncasecmp(base, "crash_", 6) == 0) {
            int num = atoi(base + 6);
            if (num < minNum) {
                minNum = num;
                snprintf(minName, sizeof(minName), "/CrashLogs/%s", base);
            }
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();

    if (minName[0]) {
        fs.remove(minName);
        ::Serial.printf("[CrashLog] Rotacja: usunięto %s\n", minName);
    }
}

// --- Migawka RAM dla odroczonego zrzutu ---
static char snapshotTextBuf[LoggerClass::BLACKBOX_SIZE];
static size_t snapshotHead = 0;
static size_t snapshotTail = 0;
static bool snapshotFull = false;
static unsigned long snapshotUptime = 0;
static char snapshotReason[64] = "";
static bool s_hasCrashSnapshot = false;

void LoggerClass::captureCrashSnapshot(const char* reason) {
    if (s_hasCrashSnapshot) return; // zachowaj pierwsze niezrzucone zdarzenie
    snapshotUptime = millis();
    if (reason) {
        strncpy(snapshotReason, reason, sizeof(snapshotReason) - 1);
        snapshotReason[sizeof(snapshotReason) - 1] = '\0';
    } else {
        strncpy(snapshotReason, "UNKNOWN", sizeof(snapshotReason) - 1);
    }
    portENTER_CRITICAL(&s_blackboxMux);
    snapshotHead = blackboxHead;
    snapshotTail = blackboxTail;
    snapshotFull = blackboxFull;
    portEXIT_CRITICAL(&s_blackboxMux);
    // Porcjami: dluga sekcja krytyczna opoznilaby przerwanie zegara magistrali
    // (ten sam rdzen) i przeklamala bity.
    constexpr size_t CHUNK = 256;
    for (size_t off = 0; off < sizeof(blackboxBuf); off += CHUNK) {
        const size_t n = (sizeof(blackboxBuf) - off < CHUNK) ? sizeof(blackboxBuf) - off : CHUNK;
        portENTER_CRITICAL(&s_blackboxMux);
        memcpy(snapshotTextBuf + off, blackboxBuf + off, n);
        portEXIT_CRITICAL(&s_blackboxMux);
    }

    Diagnostics::captureSnapshot();
    s_hasCrashSnapshot = true;
}

// Wolane na samym poczatku begin(), zanim cokolwiek trafi do bufora.
void LoggerClass::restoreBlackbox() {
    const esp_reset_reason_t rr = esp_reset_reason();
    const bool crashed = rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT ||
                         rr == ESP_RST_WDT || rr == ESP_RST_BROWNOUT;
    const bool valid = blackboxMagic == BB_MAGIC && blackboxHead < BB_SIZE && blackboxTail < BB_SIZE &&
                       (blackboxFull != 0 || blackboxHead != blackboxTail);
    if (crashed && valid) {
        memcpy(snapshotTextBuf, blackboxBuf, BB_SIZE);
        snapshotHead   = blackboxHead;
        snapshotTail   = blackboxTail;
        snapshotFull   = blackboxFull != 0;
        snapshotUptime = blackboxLastMs;
        snprintf(snapshotReason, sizeof(snapshotReason), "ESP CRASH: %s (log sprzed restartu)",
                 espResetReasonName());
        s_hasCrashSnapshot = true;
    }
    Diagnostics::begin(crashed && valid);
    blackboxHead   = 0;
    blackboxTail   = 0;
    blackboxFull   = 0;
    blackboxLastMs = 0;
    blackboxMagic  = BB_MAGIC;
}

bool LoggerClass::hasCrashSnapshot() const {
    return s_hasCrashSnapshot;
}

void LoggerClass::clearCrashSnapshot() {
    s_hasCrashSnapshot = false;
    Diagnostics::clearSnapshot();
}

void LoggerClass::dumpCrashLog(const char* reason) {
    static bool dumping = false;
    if (dumping) return;
    dumping = true;

    if (!usbDriveIsMounted()) {
        ::Serial.println("\n[CrashLog] USB niezamontowane - brak zrzutu.");
        dumping = false;
        return;
    }

    const bool fromSnapshot = s_hasCrashSnapshot;
    const char* effReason = fromSnapshot ? snapshotReason : (reason ? reason : "UNKNOWN");
    const unsigned long effUptime = fromSnapshot ? snapshotUptime : millis();

    fs::FS& fs = usbDriveGetFS();
    if (!fs.exists("/CrashLogs")) {
        fs.mkdir("/CrashLogs");
    }

    int fileCount = 0;
    int maxNum = findMaxCrashNumber(fs, fileCount);
    while (fileCount >= CRASHLOG_MAX_FILES_LOCAL) {
        deleteOldestCrashLog(fs);
        fileCount--;
    }

    int nextNum = maxNum + 1;
    char filename[64];
    snprintf(filename, sizeof(filename), "/CrashLogs/crash_%05d.txt", nextNum);

    ::Serial.printf("\n[CrashLog] Zapisuję crash log: %s (reason: %s%s)\n",
                    filename, effReason, fromSnapshot ? " [ODROCZONY Z RAM]" : "");

    File f = fs.open(filename, FILE_WRITE);
    if (!f) {
        ::Serial.println("[CrashLog] Błąd otwarcia pliku! Pendrive FAT32?");
        dumping = false;
        return;
    }

    f.println("===== CRASH LOG =====");
    f.printf("Reason:    %s\n", effReason);
    f.printf("Uptime:    %lu ms\n", effUptime);
    f.printf("ESP Reset: %s\n", espResetReasonName());
    f.printf("File:      %s\n", filename);
    f.println("=====================");
    f.println();

    if (fromSnapshot) {
        Diagnostics::dumpSnapshotToFile(f);
    } else {
        Diagnostics::dumpToFile(f);
    }
    f.println();

    f.printf("===== TEXT LOG (last ~%d bytes) =====\n", BLACKBOX_SIZE);
    size_t count = 0;
    const char* srcBuf = fromSnapshot ? snapshotTextBuf : blackboxBuf;
    size_t pos = fromSnapshot ? (snapshotFull ? snapshotHead : snapshotTail)
                              : (blackboxFull ? blackboxHead : blackboxTail);
    size_t end = fromSnapshot ? snapshotHead : blackboxHead;
    bool hasData = fromSnapshot ? (snapshotFull || (snapshotTail != snapshotHead))
                                : (blackboxFull || (blackboxTail != blackboxHead));
    bool isFull = fromSnapshot ? snapshotFull : blackboxFull;

    if (hasData) {
        if (!isFull && pos < end) {
            size_t len = end - pos;
            f.write((const uint8_t*)&srcBuf[pos], len);
            count += len;
        } else {
            size_t len1 = BLACKBOX_SIZE - pos;
            if (len1 > 0) {
                f.write((const uint8_t*)&srcBuf[pos], len1);
                count += len1;
            }
            if (end > 0) {
                f.write((const uint8_t*)&srcBuf[0], end);
                count += end;
            }
        }
    }
    f.println("\n=====================================");

    f.close();
    audioRefreshIndexFreeClusters();

    ::Serial.printf("[CrashLog] Zapisano %s (%d B logów)\n", filename, count);

    if (fromSnapshot) {
        s_hasCrashSnapshot = false;
        Diagnostics::clearSnapshot();
    }
    dumping = false;
}
