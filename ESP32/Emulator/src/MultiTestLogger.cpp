// =============================================================================
// MultiTestLogger.cpp — tymczasowy logger testowy (PSRAM -> /MultiLogs/boot_*.txt)
// =============================================================================
#include "MultiTestLogger.h"

#if ENABLE_MULTI_TEST_LOGGER

#include "AudioPlayer.h"
#include "UsbDrive.h"
#include <FS.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

namespace MultiTestLogger {

namespace {

constexpr size_t   PSRAM_BUF_SIZE      = 256 * 1024;       // 256 KB w PSRAM
constexpr size_t   FALLBACK_BUF_SIZE   = 16 * 1024;
constexpr size_t   FLUSH_CHUNK_SIZE    = 4096;
constexpr size_t   MAX_FILE_BYTES      = 2 * 1024 * 1024;  // 2 MB / uruchomienie
constexpr int      MAX_BOOT_FILES      = 20;
constexpr unsigned long FLUSH_INTERVAL_MS = 5000;
constexpr const char* LOG_DIR          = "/MultiLogs";

char*           s_buf          = nullptr;
size_t          s_bufCap       = 0;
size_t          s_head         = 0;
size_t          s_tail         = 0;
size_t          s_used         = 0;
uint32_t        s_droppedBytes = 0;
portMUX_TYPE    s_mux          = portMUX_INITIALIZER_UNLOCKED;

bool            s_fileReady    = false;
bool            s_fileCapped   = false;
char            s_filePath[64] = "";
size_t          s_fileBytes    = 0;
unsigned long   s_lastFlushMs  = 0;
bool            s_indexSummaryLogged = false;

const char* resetReasonStr()
{
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_SW:        return "SW_RESET";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_WDT:       return "WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        default:                return "OTHER";
    }
}

void appendBytes(const char* src, size_t len)
{
    if (!s_buf || s_bufCap == 0 || !src || len == 0) return;

    portENTER_CRITICAL(&s_mux);
    if (len > s_bufCap - s_used) {
        // Przy przepelnieniu porzucamy najstarsze bajty, zachowujac najnowsze.
        const size_t need = len - (s_bufCap - s_used);
        if (need >= s_used) {
            s_droppedBytes += (uint32_t)s_used;
            s_tail = s_head;
            s_used = 0;
            if (len > s_bufCap) {
                s_droppedBytes += (uint32_t)(len - s_bufCap);
                src += (len - s_bufCap);
                len = s_bufCap;
            }
        } else {
            s_tail = (s_tail + need) % s_bufCap;
            s_used -= need;
            s_droppedBytes += (uint32_t)need;
        }
    }

    size_t first = s_bufCap - s_head;
    if (first > len) first = len;
    memcpy(s_buf + s_head, src, first);
    if (len > first) {
        memcpy(s_buf, src + first, len - first);
    }
    s_head = (s_head + len) % s_bufCap;
    s_used += len;
    portEXIT_CRITICAL(&s_mux);
}

const char* baseName(const char* path)
{
    if (!path) return "";
    const char* slash = strrchr(path, '/');
    return slash ? (slash + 1) : path;
}

int findMaxBootNumber(fs::FS& fs, int& outCount)
{
    outCount = 0;
    int maxNum = 0;
    File dir = fs.open(LOG_DIR);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return 0;
    }
    File entry = dir.openNextFile();
    while (entry) {
        const char* b = baseName(entry.name());
        if (strncasecmp(b, "boot_", 5) == 0) {
            int num = atoi(b + 5);
            if (num > maxNum) maxNum = num;
            outCount++;
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();
    return maxNum;
}

void deleteOldestBootLog(fs::FS& fs)
{
    int minNum = 999999;
    char minPath[64] = {};
    File dir = fs.open(LOG_DIR);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return;
    }
    File entry = dir.openNextFile();
    while (entry) {
        const char* b = baseName(entry.name());
        if (strncasecmp(b, "boot_", 5) == 0) {
            int num = atoi(b + 5);
            if (num < minNum) {
                minNum = num;
                snprintf(minPath, sizeof(minPath), "%s/%s", LOG_DIR, b);
            }
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();
    if (minPath[0]) {
        fs.remove(minPath);
    }
}

bool ensureFileCreated()
{
    if (s_fileReady) return true;
    if (!usbDriveIsMounted()) return false;

    fs::FS& fs = usbDriveGetFS();
    if (!fs.exists(LOG_DIR)) {
        fs.mkdir(LOG_DIR);
    }

    int count = 0;
    int maxNum = findMaxBootNumber(fs, count);
    while (count >= MAX_BOOT_FILES) {
        deleteOldestBootLog(fs);
        count--;
    }

    snprintf(s_filePath, sizeof(s_filePath), "%s/boot_%05d.txt", LOG_DIR, maxNum + 1);
    File f = fs.open(s_filePath, FILE_WRITE);
    if (!f) {
        return false;
    }

    char hdr[256];
    int n = snprintf(hdr, sizeof(hdr),
                     "===== MULTI-CHANGER TEST LOG =====\n"
                     "File:        %s\n"
                     "NUM_CHANGERS:%u  MAX_DISC:%u\n"
                     "ESP Reset:   %s\n"
                     "==================================\n",
                     s_filePath, (unsigned)NUM_CHANGERS, (unsigned)MAX_DISC, resetReasonStr());
    if (n > 0) {
        size_t w = f.write((const uint8_t*)hdr, (size_t)n);
        s_fileBytes = w;
    }
    f.close();
    s_fileReady = true;
    s_fileCapped = false;
    audioRefreshIndexFreeClusters();
    Serial.printf("[MultiLog] Utworzono plik testowy: %s\n", s_filePath);
    return true;
}

bool drainChunkToUsb(size_t maxBytes)
{
    if (!s_buf || s_fileCapped || !usbDriveIsMounted()) return false;
    if (!ensureFileCreated()) return false;

    static char tmp[FLUSH_CHUNK_SIZE];
    size_t toCopy = 0;
    uint32_t droppedNow = 0;

    portENTER_CRITICAL(&s_mux);
    toCopy = s_used;
    if (toCopy > maxBytes) toCopy = maxBytes;
    if (toCopy > sizeof(tmp)) toCopy = sizeof(tmp);
    if (toCopy > 0) {
        size_t first = s_bufCap - s_tail;
        if (first > toCopy) first = toCopy;
        memcpy(tmp, s_buf + s_tail, first);
        if (toCopy > first) {
            memcpy(tmp + first, s_buf, toCopy - first);
        }
        s_tail = (s_tail + toCopy) % s_bufCap;
        s_used -= toCopy;
    }
    droppedNow = s_droppedBytes;
    s_droppedBytes = 0;
    portEXIT_CRITICAL(&s_mux);

    if (toCopy == 0 && droppedNow == 0) return false;

    fs::FS& fs = usbDriveGetFS();
    File f = fs.open(s_filePath, FILE_APPEND);
    if (!f) {
        // Jesli pendrive zostal wyjety, sprobojemy ponownie po powrocie.
        return false;
    }

    if (droppedNow > 0) {
        char warn[80];
        int wn = snprintf(warn, sizeof(warn), "[MultiLog] WARN: dropped %lu bytes (buffer full)\n",
                          (unsigned long)droppedNow);
        if (wn > 0) s_fileBytes += f.write((const uint8_t*)warn, (size_t)wn);
    }

    if (toCopy > 0) {
        s_fileBytes += f.write((const uint8_t*)tmp, toCopy);
    }

    if (s_fileBytes >= MAX_FILE_BYTES) {
        const char* capMsg = "\n[MultiLog] MAX_FILE_BYTES reached — stopping log for this boot.\n";
        f.write((const uint8_t*)capMsg, strlen(capMsg));
        s_fileCapped = true;
    }

    f.close();
    audioRefreshIndexFreeClusters();
    return true;
}

} // namespace

void begin()
{
    if (s_buf) return;
    if (psramFound()) {
        s_buf = (char*)heap_caps_malloc(PSRAM_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_buf) s_bufCap = PSRAM_BUF_SIZE;
    }
    if (!s_buf) {
        s_buf = (char*)malloc(FALLBACK_BUF_SIZE);
        if (s_buf) s_bufCap = FALLBACK_BUF_SIZE;
    }
    if (s_buf) {
        logEvent("BOOT start (buf=%u KB, NUM_CHANGERS=%u)",
                 (unsigned)(s_bufCap / 1024), (unsigned)NUM_CHANGERS);
    }
}

void logFrame(const char* tag, const uint8_t* data, int len)
{
    if (!s_buf) return;
    char line[128];
    int pos = snprintf(line, sizeof(line), "[%7lu] %-5s", (unsigned long)millis(), tag ? tag : "?");
    if (pos < 0) return;
    if (data && len > 0) {
        if (len > 16) len = 16;
        for (int i = 0; i < len && pos + 3 < (int)sizeof(line) - 2; ++i) {
            static const char HEX_DIGITS[] = "0123456789ABCDEF";
            line[pos++] = ' ';
            line[pos++] = HEX_DIGITS[(data[i] >> 4) & 0x0F];
            line[pos++] = HEX_DIGITS[data[i] & 0x0F];
        }
    }
    if (pos < (int)sizeof(line) - 1) line[pos++] = '\n';
    appendBytes(line, (size_t)pos);
}

void logEvent(const char* fmt, ...)
{
    if (!s_buf || !fmt) return;
    char line[224];
    int pos = snprintf(line, sizeof(line), "[%7lu] EVT: ", (unsigned long)millis());
    if (pos < 0 || pos >= (int)sizeof(line) - 2) return;

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line + pos, sizeof(line) - (size_t)pos - 1, fmt, ap);
    va_end(ap);
    if (n > 0) {
        pos += n;
        if (pos >= (int)sizeof(line) - 1) pos = (int)sizeof(line) - 2;
    }
    line[pos++] = '\n';
    appendBytes(line, (size_t)pos);
}

void service(bool busActive, bool safeWindow)
{
    if (!s_buf || s_fileCapped) return;

    if (!s_indexSummaryLogged && audioIndexReady()) {
        s_indexSummaryLogged = true;
        for (uint8_t u = 0; u < NUM_CHANGERS; ++u) {
            logEvent("USB INDEX ZM%u: tracks=%u", (unsigned)(u + 1), (unsigned)audioGetUnitTrackCount(u));
        }
    }

    if (!usbDriveIsMounted()) {
        // Jesli pendrive zostal wyjety w trakcie pracy, pozwól utworzyc nowy plik po wlozeniu.
        s_fileReady = false;
        return;
    }

    size_t pending = 0;
    portENTER_CRITICAL(&s_mux);
    pending = s_used;
    portEXIT_CRITICAL(&s_mux);

    if (pending == 0 && s_fileReady) return;

    const unsigned long now = millis();
    const bool timeToFlush = (now - s_lastFlushMs) >= FLUSH_INTERVAL_MS || pending >= FLUSH_CHUNK_SIZE;
    if (!busActive) {
        // Radio wylaczone: zrzucamy wszystko bez ograniczen czasowych.
        if (drainChunkToUsb(FLUSH_CHUNK_SIZE)) {
            s_lastFlushMs = now;
        }
    } else if (timeToFlush && (safeWindow || !audioIsBusyChangingTrack())) {
        // Zapis na USB (nie na Flash!) w bezpiecznym momencie, maks. 1 porcja 4 KB na iteracje.
        if (drainChunkToUsb(FLUSH_CHUNK_SIZE)) {
            s_lastFlushMs = now;
        }
    }
}

void flushNow()
{
    if (!s_buf || s_fileCapped || !usbDriveIsMounted()) return;
    size_t pending = 0;
    portENTER_CRITICAL(&s_mux);
    pending = s_used;
    portEXIT_CRITICAL(&s_mux);
    if (pending == 0 && s_fileReady) return;
    // Zrzuc caly bufor w porcjach po 4 KB (maks. 64 porcje = 256 KB).
    for (int i = 0; i < 64; ++i) {
        if (!drainChunkToUsb(FLUSH_CHUNK_SIZE)) break;
    }
}

} // namespace MultiTestLogger

#endif // ENABLE_MULTI_TEST_LOGGER
