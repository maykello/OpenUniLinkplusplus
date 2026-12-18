// =============================================================================
// MediaIndex.cpp — indeksowanie nośnika USB (FAT32) + cache w LittleFS
// =============================================================================
#include "MediaIndex.h"
#include "AudioPlayer.h"
#include "Config.h"
#include "Diagnostics.h"
#include "UnilinkProtocol.h"
#include "UsbDrive.h"
#include <LittleFS.h>
#include <esp_heap_caps.h>
#include <string.h>
#include <strings.h>
#include "ff.h"

namespace MediaIndex {

namespace {

constexpr size_t MAX_TRACKS_STORED  = MAX_TRACKS;  // max 99 tracków na dysk
constexpr size_t MAX_DISC_DIR_LEN   = 48;
constexpr size_t MAX_DISC_LABEL_LEN = 48;
constexpr size_t MAX_TRACK_NAME_LEN = 128;

struct DiscData {
    char    dirName[MAX_DISC_DIR_LEN];    // np. "ZM1CD01.ABBA"
    char    label[MAX_DISC_LABEL_LEN];    // np. "ABBA"
    uint8_t trackCount;
    char    tracks[MAX_TRACKS_STORED][MAX_TRACK_NAME_LEN];
};

struct IndexBuffer {
    DiscData discs[NUM_CHANGERS][MAX_DISCS + 1]; // [unit 0..NUM_CHANGERS-1][disc 1..14]
};

IndexBuffer*  s_buf[2]       = { nullptr, nullptr };
volatile uint8_t s_activeSlot = 0;
portMUX_TYPE  s_mux          = portMUX_INITIALIZER_UNLOCKED;

volatile bool s_ready       = false;
volatile bool s_savePending = false;

bool isAudioFile(const char* name) {
    if (!name) return false;
    const char* dot = strrchr(name, '.');
    if (!dot || dot == name) return false;
    return (strcasecmp(dot, ".mp3") == 0 ||
            strcasecmp(dot, ".wav") == 0 ||
            strcasecmp(dot, ".flac") == 0 ||
            strcasecmp(dot, ".aac") == 0);
}

const char* getBasenamePtr(const char* path) {
    if (!path) return "";
    const char* lastSlash = strrchr(path, '/');
    return lastSlash ? (lastSlash + 1) : path;
}

void sortTracks(char arr[][MAX_TRACK_NAME_LEN], int count) {
    char key[MAX_TRACK_NAME_LEN];
    for (int i = 1; i < count; i++) {
        strlcpy(key, arr[i], sizeof(key));
        int j = i - 1;
        while (j >= 0 && strcasecmp(arr[j], key) > 0) {
            strlcpy(arr[j + 1], arr[j], MAX_TRACK_NAME_LEN);
            j--;
        }
        strlcpy(arr[j + 1], key, MAX_TRACK_NAME_LEN);
    }
}

// Rozpoznanie katalogu płyty: "ZM<u1..N>CD<dd>" albo "ZM<u1..N>CD<dd>.Nazwa"
// (np. "ZM1CD01", "ZM1CD02.Pink Floyd", "ZM2CD14", akceptuje też "ZM01CD01").
// Zwraca true jeśli nazwa pasuje; ustawia unitOut (0-based) i discOut (1..MAX_DISCS).
bool parseDiscDir(const char* dirName, uint8_t& unitOut, uint8_t& discOut,
                  char* labelOut, size_t labelMax) {
    if (!dirName || !labelOut || labelMax == 0) return false;
    const size_t len = strlen(dirName);
    if (len < 7) return false; // min "ZM1CD01"

    // Prefiks "ZM" (bez rozróżniania wielkości liter)
    if ((dirName[0] != 'Z' && dirName[0] != 'z') ||
        (dirName[1] != 'M' && dirName[1] != 'm')) {
        return false;
    }

    // Numer zmieniarki: 1 lub 2 cyfry (np. "1", "2", "01", "02")
    size_t pos = 2;
    int unitNum = 0;
    int unitDigits = 0;
    while (pos < len && unitDigits < 2 && dirName[pos] >= '0' && dirName[pos] <= '9') {
        unitNum = unitNum * 10 + (dirName[pos] - '0');
        pos++;
        unitDigits++;
    }
    if (unitDigits == 0 || unitNum < 1 || unitNum > (int)NUM_CHANGERS) return false;

    // Następnie dokładnie "CD" + 2 cyfry numeru płyty (01..14)
    if (pos + 4 > len) return false;
    if ((dirName[pos] != 'C' && dirName[pos] != 'c') ||
        (dirName[pos + 1] != 'D' && dirName[pos + 1] != 'd')) {
        return false;
    }
    pos += 2;
    if (dirName[pos] < '0' || dirName[pos] > '9' ||
        dirName[pos + 1] < '0' || dirName[pos + 1] > '9') {
        return false;
    }
    const int discNum = (dirName[pos] - '0') * 10 + (dirName[pos + 1] - '0');
    pos += 2;
    if (discNum < 1 || discNum > MAX_DISCS) return false;

    unitOut = (uint8_t)(unitNum - 1);
    discOut = (uint8_t)discNum;

    if (pos == len) {
        strlcpy(labelOut, dirName, labelMax);
        return true;
    }

    // Po numerze płyty dopuszczamy WYŁĄCZNIE kropkę, żeby np. "ZM1CD01backup"
    // nie przechwycił slotu 1 przypadkiem.
    if (dirName[pos] != '.') return false;

    const char* rest = dirName + pos + 1;
    while (*rest == ' ' || *rest == '\t') rest++;
    size_t restLen = strlen(rest);
    while (restLen > 0 && (rest[restLen - 1] == ' ' || rest[restLen - 1] == '\t')) {
        restLen--;
    }

    if (restLen > 0) {
        size_t n = (restLen < labelMax - 1) ? restLen : (labelMax - 1);
        memcpy(labelOut, rest, n);
        labelOut[n] = '\0';
    } else {
        size_t n = (pos < labelMax - 1) ? pos : (labelMax - 1);
        memcpy(labelOut, dirName, n);
        labelOut[n] = '\0';
    }
    return true;
}

void publishStaging(uint8_t stagingSlot) {
    portENTER_CRITICAL(&s_mux);
    s_activeSlot = stagingSlot;
    s_ready = true;
    portEXIT_CRITICAL(&s_mux);
}

void performDeepScan() {
    if (!usbDriveIsMounted() || !s_buf[0] || !s_buf[1]) {
        Serial.println("[Audio] Pendrive nie zamontowany — nie mogę skanować.");
        return;
    }

    const uint8_t stagingSlot = (uint8_t)(1 - s_activeSlot);
    IndexBuffer* staging = s_buf[stagingSlot];
    memset(staging, 0, sizeof(IndexBuffer));

    fs::FS& fs = usbDriveGetFS();

    // Krok 1: przypisz katalogi ZM<u1..N>CD<01..14> z nośnika do slotów płyt
    File root = fs.open("/");
    if (root && root.isDirectory()) {
        File entry;
        while (usbDriveIsMounted() && (entry = root.openNextFile())) {
            if (entry.isDirectory()) {
                const char* name = getBasenamePtr(entry.name());
                char label[MAX_DISC_LABEL_LEN];
                uint8_t u = 0, d = 0;
                if (parseDiscDir(name, u, d, label, sizeof(label)) &&
                    staging->discs[u][d].dirName[0] == '\0') {
                    strlcpy(staging->discs[u][d].dirName, name, MAX_DISC_DIR_LEN);
                    strlcpy(staging->discs[u][d].label, label, MAX_DISC_LABEL_LEN);
                }
            }
            entry.close();
        }
    }
    if (root) root.close();

    if (!usbDriveIsMounted()) return;

    // Krok 2: zbierz pliki audio z każdego znalezionego katalogu
    for (uint8_t u = 0; u < NUM_CHANGERS; u++) {
        for (int d = 1; d <= MAX_DISCS; d++) {
            if (!usbDriveIsMounted()) return;

            DiscData& disc = staging->discs[u][d];
            if (disc.dirName[0] == '\0') {
                disc.trackCount = 0;
                continue;
            }

            char dirPath[MAX_DISC_DIR_LEN + 2];
            snprintf(dirPath, sizeof(dirPath), "/%s", disc.dirName);

            File dir = fs.open(dirPath);
            if (!dir || !dir.isDirectory()) {
                if (dir) dir.close();
                disc.trackCount = 0;
                continue;
            }

            int count = 0;
            File entry;
            while (usbDriveIsMounted() && count < (int)MAX_TRACKS_STORED && (entry = dir.openNextFile())) {
                if (entry.isDirectory()) {
                    entry.close();
                    continue;
                }
                const char* name = getBasenamePtr(entry.name());
                if (isAudioFile(name)) {
                    strlcpy(disc.tracks[count], name, MAX_TRACK_NAME_LEN);
                    count++;
                }
                entry.close();
            }
            dir.close();

            if (!usbDriveIsMounted()) return;

            if (count == 0) {
                disc.trackCount = 0;
                continue;
            }

            sortTracks(disc.tracks, count);
            disc.trackCount = (uint8_t)count;

            Serial.printf("[Audio] ZM%uCD%02d [%s] nazwa=\"%s\": %d track(ów)\n",
                          (unsigned)(u + 1), d, disc.dirName, disc.label, count);
        }
    }

    if (!usbDriveIsMounted()) return;
    publishStaging(stagingSlot);
}

bool readLineFromFile(File& file, char* out, size_t maxLen) {
    if (!out || maxLen == 0) return false;
    size_t pos = 0;
    bool gotAny = false;
    while (file.available()) {
        int c = file.read();
        if (c < 0) break;
        gotAny = true;
        if (c == '\n') break;
        if (c == '\r') continue;
        if (pos < maxLen - 1) {
            out[pos++] = (char)c;
        }
    }
    while (pos > 0 && (out[pos - 1] == ' ' || out[pos - 1] == '\t')) {
        pos--;
    }
    out[pos] = '\0';
    return gotAny;
}

bool saveIndexToFile() {
    if (!usbDriveIsMounted() || !s_ready) return false;
    if (!s_buf[0] || !s_buf[1]) return false;

    DWORD fre_clust = 0;
    FATFS* fs_ptr;
    if (f_getfree("1:", &fre_clust, &fs_ptr) != FR_OK) {
        Serial.println("[Audio] Błąd pobierania wolnych klastrów.");
        return false;
    }

    Diagnostics::recordNote("FLASH");
    File file = LittleFS.open(INDEX_FILE_PATH, FILE_WRITE);
    if (!file) {
        Diagnostics::recordNote("FLEND");
        Serial.println("[Audio] Błąd otwarcia pliku indeksu do zapisu w LittleFS.");
        return false;
    }

    file.printf("UNILINK_INDEX_V4|%lu\n", (unsigned long)fre_clust);
    for (uint8_t u = 0; u < NUM_CHANGERS; u++) {
        for (int d = 1; d <= MAX_DISCS; d++) {
            char dirName[MAX_DISC_DIR_LEN];
            char label[MAX_DISC_LABEL_LEN];
            uint8_t cnt = 0;

            portENTER_CRITICAL(&s_mux);
            const DiscData& srcDisc = s_buf[s_activeSlot]->discs[u][d];
            cnt = srcDisc.trackCount;
            if (cnt > 0) {
                strlcpy(dirName, srcDisc.dirName, sizeof(dirName));
                strlcpy(label, srcDisc.label, sizeof(label));
            }
            portEXIT_CRITICAL(&s_mux);

            if (cnt == 0) continue;
            file.printf("%u|%d|%s|%s|%d\n", (unsigned)u, d, dirName, label, cnt);

            for (int t = 0; t < cnt; t++) {
                char trackNameBuf[MAX_TRACK_NAME_LEN];
                portENTER_CRITICAL(&s_mux);
                strlcpy(trackNameBuf, s_buf[s_activeSlot]->discs[u][d].tracks[t], sizeof(trackNameBuf));
                portEXIT_CRITICAL(&s_mux);
                file.printf("%u|%d|%s\n", (unsigned)u, d, trackNameBuf);
            }
        }
    }
    file.close();
    Diagnostics::recordNote("FLEND");
    Serial.printf("[Audio] Zapisano indeks do pliku (free_clusters=%lu).\n", (unsigned long)fre_clust);
    return true;
}

bool loadIndexFromFile() {
    if (!usbDriveIsMounted() || !s_buf[0] || !s_buf[1]) return false;

    if (!LittleFS.exists(INDEX_FILE_PATH)) {
        return false;
    }

    DWORD fre_clust = 0;
    FATFS* fs_ptr;
    if (f_getfree("1:", &fre_clust, &fs_ptr) != FR_OK) {
        Serial.println("[Audio] Błąd pobierania wolnych klastrów dla sprawdzenia.");
        return false;
    }
    unsigned long current_free_clusters = (unsigned long)fre_clust;

    File file = LittleFS.open(INDEX_FILE_PATH, FILE_READ);
    if (!file) {
        Serial.println("[Audio] Błąd otwarcia pliku indeksu do odczytu w LittleFS.");
        return false;
    }

    char line[256];
    if (!readLineFromFile(file, line, sizeof(line))) {
        file.close();
        return false;
    }
    char* pipe = strchr(line, '|');
    if (!pipe) {
        file.close();
        return false;
    }
    *pipe = '\0';
    if (strcmp(line, "UNILINK_INDEX_V4") != 0) {
        Serial.println("[Audio] Zła wersja pliku indeksu lub uszkodzony nagłówek.");
        file.close();
        return false;
    }

    unsigned long saved_free_clusters = strtoul(pipe + 1, NULL, 10);
    if (saved_free_clusters != current_free_clusters) {
        Serial.printf("[Audio] Zmiana na pendrive! Oczekiwano %lu wolnych klastrów, jest %lu.\n",
                      saved_free_clusters, current_free_clusters);
        file.close();
        return false;
    }

    const uint8_t stagingSlot = (uint8_t)(1 - s_activeSlot);
    IndexBuffer* staging = s_buf[stagingSlot];
    memset(staging, 0, sizeof(IndexBuffer));

    int currentUnit = -1;
    int currentDisc = 0;
    int expectedTracks = 0;
    int loadedTracks = 0;

    while (readLineFromFile(file, line, sizeof(line))) {
        if (line[0] == '\0') continue;

        char* p0 = strchr(line, '|');
        if (!p0) continue;
        *p0 = '\0';
        int unit = atoi(line);
        if (unit < 0 || unit >= (int)NUM_CHANGERS) continue;

        char* rest0 = p0 + 1;
        char* p1 = strchr(rest0, '|');
        if (!p1) continue;
        *p1 = '\0';
        int disc = atoi(rest0);
        if (disc < 1 || disc > MAX_DISCS) continue;

        char* rest1 = p1 + 1;
        char* p2 = strchr(rest1, '|');
        if (p2) {
            *p2 = '\0';
            char* rest2 = p2 + 1;
            char* p3 = strchr(rest2, '|');
            if (p3) {
                *p3 = '\0';
                currentUnit = unit;
                currentDisc = disc;
                strlcpy(staging->discs[currentUnit][currentDisc].dirName, rest1, MAX_DISC_DIR_LEN);
                strlcpy(staging->discs[currentUnit][currentDisc].label, rest2, MAX_DISC_LABEL_LEN);
                expectedTracks = atoi(p3 + 1);
                loadedTracks = 0;
            }
        } else {
            if (unit == currentUnit && disc == currentDisc &&
                loadedTracks < expectedTracks && loadedTracks < (int)MAX_TRACKS_STORED) {
                strlcpy(staging->discs[currentUnit][currentDisc].tracks[loadedTracks], rest1, MAX_TRACK_NAME_LEN);
                loadedTracks++;
                staging->discs[currentUnit][currentDisc].trackCount = (uint8_t)loadedTracks;
            }
        }
    }

    file.close();
    if (!usbDriveIsMounted()) return false;

    publishStaging(stagingSlot);
    Serial.println("[Audio] Pomyślnie wczytano indeks z wbudowanej pamięci.");

    for (uint8_t u = 0; u < NUM_CHANGERS; u++) {
        for (int d = 1; d <= MAX_DISCS; d++) {
            if (staging->discs[u][d].trackCount > 0) {
                Serial.printf("[Audio-Index] ZM%uCD%02d [%s] nazwa=\"%s\": %d track(ów)\n",
                              (unsigned)(u + 1), d, staging->discs[u][d].dirName,
                              staging->discs[u][d].label, staging->discs[u][d].trackCount);
            }
        }
    }
    return true;
}

size_t copyBounded(const char* src, char* out, size_t maxLen) {
    if (!out || maxLen == 0) return 0;
    size_t n = 0;
    if (src) {
        while (src[n] != '\0' && n < maxLen - 1) {
            out[n] = src[n];
            n++;
        }
    }
    out[n] = '\0';
    return n;
}

} // namespace

// =============================================================================
// Publiczne API
// =============================================================================

bool init() {
    for (int b = 0; b < 2; b++) {
        if (!s_buf[b]) {
            if (psramFound()) {
                s_buf[b] = (IndexBuffer*)heap_caps_calloc(1, sizeof(IndexBuffer),
                                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            }
            if (!s_buf[b]) {
                s_buf[b] = (IndexBuffer*)calloc(1, sizeof(IndexBuffer));
            }
            if (!s_buf[b]) {
                Serial.println("[Audio] BŁĄD: Brak pamięci na bufor indeksu!");
                Diagnostics::setError(Diagnostics::SystemError::AudioTaskErr);
                return false;
            }
        }
    }
    return true;
}

void invalidate(bool clearPendingSave) {
    if (clearPendingSave) {
        s_savePending = false;
    }
    portENTER_CRITICAL(&s_mux);
    s_ready = false;
    portEXIT_CRITICAL(&s_mux);
}

bool isReady() {
    return s_ready;
}

void scanDiscs() {
    if (!loadIndexFromFile()) {
        Serial.println("[Audio] Indeks nieaktualny lub brak. Wykonuję głębokie skanowanie...");
        performDeepScan();
        if (s_ready) {
            s_savePending = true;
        }
    }
    if (usbDriveIsMounted() && s_ready) {
        if (totalTrackCount() == 0) {
            Diagnostics::setError(Diagnostics::SystemError::NoTracks);
        } else {
            Diagnostics::SystemError err = Diagnostics::getError();
            if (err == Diagnostics::SystemError::NoUsb ||
                err == Diagnostics::SystemError::UsbFsErr ||
                err == Diagnostics::SystemError::NoTracks ||
                err == Diagnostics::SystemError::EmptyDisc ||
                err == Diagnostics::SystemError::FileErr) {
                Diagnostics::clearError(err);
            }
        }
    }
}

void markFreeClustersDirty() {
    if (s_ready) {
        s_savePending = true;
    }
}

void saveIfPending() {
    if (!s_savePending || !s_ready || !usbDriveIsMounted()) return;
    if (UnilinkProtocol::busActive()) return;
    s_savePending = false;
    saveIndexToFile();
}

bool findTrackPath(uint8_t unit, uint8_t disc, uint8_t track, char* outPath, size_t pathLen) {
    if (!usbDriveIsMounted() || !s_ready) return false;
    if (unit >= NUM_CHANGERS || disc < 1 || disc > MAX_DISCS || track < 1) return false;

    char dirName[MAX_DISC_DIR_LEN];
    char filename[MAX_TRACK_NAME_LEN];
    bool ok = false;

    portENTER_CRITICAL(&s_mux);
    if (s_ready && s_buf[s_activeSlot] != nullptr) {
        const DiscData& d = s_buf[s_activeSlot]->discs[unit][disc];
        if (track <= d.trackCount && d.dirName[0] != '\0' && d.tracks[track - 1][0] != '\0') {
            strlcpy(dirName, d.dirName, sizeof(dirName));
            strlcpy(filename, d.tracks[track - 1], sizeof(filename));
            ok = true;
        }
    }
    portEXIT_CRITICAL(&s_mux);

    if (!ok) return false;
    snprintf(outPath, pathLen, "/%s/%s", dirName, filename);
    return true;
}

uint8_t trackCount(uint8_t unit, uint8_t disc) {
    if (!s_ready || unit >= NUM_CHANGERS || disc < 1 || disc > MAX_DISCS) return 0;
    uint8_t cnt = 0;
    portENTER_CRITICAL(&s_mux);
    if (s_ready && s_buf[s_activeSlot] != nullptr) {
        cnt = s_buf[s_activeSlot]->discs[unit][disc].trackCount;
    }
    portEXIT_CRITICAL(&s_mux);
    return cnt;
}

uint16_t unitTrackCount(uint8_t unit) {
    if (!s_ready || unit >= NUM_CHANGERS) return 0;
    uint16_t total = 0;
    portENTER_CRITICAL(&s_mux);
    if (s_ready && s_buf[s_activeSlot] != nullptr) {
        const IndexBuffer* idx = s_buf[s_activeSlot];
        for (int i = 1; i <= MAX_DISCS; i++) {
            total += idx->discs[unit][i].trackCount;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    return total;
}

uint16_t totalTrackCount() {
    if (!s_ready) return 0;
    uint16_t total = 0;
    portENTER_CRITICAL(&s_mux);
    if (s_ready && s_buf[s_activeSlot] != nullptr) {
        const IndexBuffer* idx = s_buf[s_activeSlot];
        for (uint8_t u = 0; u < NUM_CHANGERS; u++) {
            for (int i = 1; i <= MAX_DISCS; i++) {
                total += idx->discs[u][i].trackCount;
            }
        }
    }
    portEXIT_CRITICAL(&s_mux);
    return total;
}

size_t trackName(uint8_t unit, uint8_t disc, uint8_t track, char* out, size_t maxLen) {
    if (out && maxLen > 0) out[0] = '\0';
    if (!s_ready || unit >= NUM_CHANGERS || disc < 1 || disc > MAX_DISCS || track < 1) return 0;

    char buf[MAX_TRACK_NAME_LEN];
    buf[0] = '\0';
    bool ok = false;

    portENTER_CRITICAL(&s_mux);
    if (s_ready && s_buf[s_activeSlot] != nullptr) {
        const DiscData& d = s_buf[s_activeSlot]->discs[unit][disc];
        if (track <= d.trackCount && d.tracks[track - 1][0] != '\0') {
            strlcpy(buf, d.tracks[track - 1], sizeof(buf));
            ok = true;
        }
    }
    portEXIT_CRITICAL(&s_mux);

    if (!ok) return 0;
    char* dot = strrchr(buf, '.');
    if (dot && dot != buf) *dot = '\0';
    return copyBounded(buf, out, maxLen);
}

size_t discName(uint8_t unit, uint8_t disc, char* out, size_t maxLen) {
    if (out && maxLen > 0) out[0] = '\0';
    if (unit >= NUM_CHANGERS || disc < 1 || disc > MAX_DISCS) return 0;

    char buf[MAX_DISC_LABEL_LEN];
    buf[0] = '\0';
    bool hasLabel = false;

    if (s_ready) {
        portENTER_CRITICAL(&s_mux);
        if (s_ready && s_buf[s_activeSlot] != nullptr) {
            const DiscData& d = s_buf[s_activeSlot]->discs[unit][disc];
            if (d.label[0] != '\0') {
                strlcpy(buf, d.label, sizeof(buf));
                hasLabel = true;
            }
        }
        portEXIT_CRITICAL(&s_mux);
    }

    if (hasLabel) {
        return copyBounded(buf, out, maxLen);
    }

    char fallback[12];
    snprintf(fallback, sizeof(fallback), "ZM%uCD%02d", (unsigned)(unit + 1), disc);
    return copyBounded(fallback, out, maxLen);
}

uint8_t findNextNonEmptyDisc(uint8_t unit, uint8_t disc) {
    if (!s_ready || unit >= NUM_CHANGERS) return 0;
    uint8_t res = 0;
    portENTER_CRITICAL(&s_mux);
    if (s_ready && s_buf[s_activeSlot] != nullptr) {
        const IndexBuffer* idx = s_buf[s_activeSlot];
        for (int i = 1; i <= MAX_DISCS; i++) {
            uint8_t candidate = ((disc - 1 + i) % MAX_DISCS) + 1;
            if (idx->discs[unit][candidate].trackCount > 0) {
                res = candidate;
                break;
            }
        }
    }
    portEXIT_CRITICAL(&s_mux);
    return res;
}

uint8_t findPrevNonEmptyDisc(uint8_t unit, uint8_t disc) {
    if (!s_ready || unit >= NUM_CHANGERS) return 0;
    uint8_t res = 0;
    portENTER_CRITICAL(&s_mux);
    if (s_ready && s_buf[s_activeSlot] != nullptr) {
        const IndexBuffer* idx = s_buf[s_activeSlot];
        for (int i = 1; i <= MAX_DISCS; i++) {
            uint8_t candidate = ((disc - 1 - i + MAX_DISCS) % MAX_DISCS) + 1;
            if (idx->discs[unit][candidate].trackCount > 0) {
                res = candidate;
                break;
            }
        }
    }
    portEXIT_CRITICAL(&s_mux);
    return res;
}

} // namespace MediaIndex
