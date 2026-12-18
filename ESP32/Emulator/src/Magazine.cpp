// =============================================================================
// Magazine.cpp — mapa obecności płyt i cache DiscID
// =============================================================================

#include "Magazine.h"
#include "AudioPlayer.h"
#include "Config.h"
#include "Diagnostics.h"
#include "CdChanger.h"
#include "UsbDrive.h"

namespace Magazine {

static uint32_t s_discIdCache[NUM_CHANGERS][MAX_DISC]  = {{0}};
static bool     s_discIdCached[NUM_CHANGERS][MAX_DISC] = {{false}};

static uint32_t cachedDiscId(uint8_t unit, uint8_t disc) {
    if (unit >= NUM_CHANGERS || disc < 1 || disc > MAX_DISC) {
        return computeDiscIdForUnit(unit, disc);
    }
    uint8_t idx = static_cast<uint8_t>(disc - 1);
    if (!s_discIdCached[unit][idx]) {
        s_discIdCache[unit][idx]  = computeDiscIdForUnit(unit, disc);
        s_discIdCached[unit][idx] = true;
    }
    return s_discIdCache[unit][idx];
}

uint16_t presenceMap(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return 0;
    // Obecnosc plyty wynika z liczby utworow w jej folderze (ZM<u+1>CD01..CD14).
    uint8_t counts[MAX_DISC];
    for (uint8_t i = 0; i < MAX_DISC; ++i) {
        counts[i] = audioGetTrackCount(unit, static_cast<uint8_t>(i + 1));
    }
    uint16_t map = presenceMapFrom(counts, MAX_DISC);
    // Pendrive podlaczony / skan w toku: nie raportuj pustego magazynka.
    if (map == 0 && (Diagnostics::hasError() || usbDriveIsConnected() ||
                     usbDriveIsMounted() || !audioIndexReady())) {
        uint8_t d = CdChanger::disk(unit);
        if (d < 1 || d > MAX_DISC) d = 1;
        map = (1u << (d - 1)) | 0x0001;
    }
    return map;
}

void buildDiscInfo(uint8_t unit, uint8_t disc, uint8_t* d) {
    // Liczba utworow z nosnika. AudioPlayer nie udostepnia calkowitego czasu
    // plyty, wiec bierzemy go z tego samego deterministycznego "TOC-a", ktory
    // zasila ramke 0xC5/0xD5 — dzieki temu 0x97 i 0xD5 raportuja SPOJNY czas
    // plyty (radio potrafi je porownywac przy dopasowaniu Custom File).
    uint8_t trackCount = audioGetTrackCount(unit, disc);
    uint8_t minutes = 0, seconds = 0, hundredths = 0;
    discIdToc(cachedDiscId(unit, disc), minutes, seconds, hundredths);
    if (trackCount == 0) {
        if (Diagnostics::hasError()) {
            buildDiscInfoData(disc, 1, 99, 10, d);
            return;
        }
        // Pusta szuflada: prawdziwa zmieniarka raportuje 99 utworow i czas 00:00.
        buildDiscInfoData(disc, 99, 0, 0, d);
        return;
    }
    buildDiscInfoData(disc, trackCount, minutes, seconds, d);
}

void buildDiscId(uint8_t unit, uint8_t disc, bool discChangeVariant, uint8_t& cmd2, uint8_t* d) {
    uint8_t trackCount = audioGetTrackCount(unit, disc);
    if (trackCount == 0) {
        trackCount = Diagnostics::hasError() ? 1 : 99;
    }
    fillDiscIdData(disc, cachedDiscId(unit, disc), trackCount, discChangeVariant, cmd2, d);
}

} // namespace Magazine
