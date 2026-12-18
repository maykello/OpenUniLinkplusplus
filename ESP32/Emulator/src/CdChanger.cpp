// =============================================================================
// CdChanger.cpp — model wirtualnych zmieniarek CD + koordynacja z audio + NVS
// =============================================================================
#include "CdChanger.h"
#include "Config.h"
#include "AudioPlayer.h"
#include "Diagnostics.h"
#include "UnilinkProtocol.h"
#include <Preferences.h>

namespace CdChanger {

namespace {

constexpr unsigned long PERIODIC_PERSIST_MS = 30000;

struct UnitState {
    // --- STAN ODTWARZANIA ---
    uint8_t       playSeconds;
    uint8_t       playMinutes;
    uint8_t       currentDisk;
    uint8_t       currentTrack;
    unsigned long playBaseMs;

    // --- MASZYNA STANOW ---
    MechState     cdState;
    unsigned long seekStartTime;
    unsigned long initWaitTime;        // 0 = jeszcze nie bylo pierwszego PINGa
    unsigned long audioSilenceSinceMs;
    uint16_t      pollsInState;
    bool          loadDiscChanged;

    // --- FLAGA AKTUALIZACJI WYSWIETLACZA ---
    bool          needDisplayUpdate;
    PlayModes     playModesState;

    // --- PRZEWIJANIE — CIAGLE SKANOWANIE CUE/REVIEW (FF/REW) ---
    int           seekScanDir;
    unsigned long seekScanStart;
    uint32_t      seekAnchorSec;
    unsigned long lastAudioSeek;

    // --- USB HOT-PLUG ---
    bool          wasMounted;

    // --- PAMIEC NIEULOTNA (NVS) ---
    uint8_t       lastSavedDisk;
    uint8_t       lastSavedTrack;
    uint32_t      lastSavedSec;
    volatile uint32_t resumeSecOnBoot;
    uint32_t          pendingPersistSec;
    volatile bool     persistPending;
    bool              alreadyAsleep;
    unsigned long     lastPeriodicPersist;
};

UnitState    s_units[NUM_CHANGERS] = {};
Preferences  s_prefs;
portMUX_TYPE s_persistMux = portMUX_INITIALIZER_UNLOCKED;

inline void enterState(UnitState& st, MechState s) {
    st.cdState      = s;
    st.pollsInState = 0;
}

void makeNvsKeys(uint8_t unit, char* kDisk, size_t sD, char* kTrack, size_t sT, char* kSec, size_t sS) {
    if (unit == 0) {
        strlcpy(kDisk,  "disk",  sD);
        strlcpy(kTrack, "track", sT);
        strlcpy(kSec,   "sec",   sS);
    } else {
        snprintf(kDisk,  sD, "u%u_disk",  (unsigned)unit);
        snprintf(kTrack, sT, "u%u_track", (unsigned)unit);
        snprintf(kSec,   sS, "u%u_sec",   (unsigned)unit);
    }
}

void doPersist(uint8_t unit, uint8_t d, uint8_t t, uint32_t sec) {
    UnitState& st = s_units[unit];
    if (d == st.lastSavedDisk && t == st.lastSavedTrack && sec == st.lastSavedSec) return;
    char kDisk[12], kTrack[12], kSec[12];
    makeNvsKeys(unit, kDisk, sizeof(kDisk), kTrack, sizeof(kTrack), kSec, sizeof(kSec));
    Diagnostics::recordNote("FLASH");
    s_prefs.putUChar(kDisk, d);
    s_prefs.putUChar(kTrack, t);
    s_prefs.putUInt(kSec, sec);
    Diagnostics::recordNote("FLEND");
    st.lastSavedDisk  = d;
    st.lastSavedTrack = t;
    st.lastSavedSec   = sec;
    Serial.printf("[NVS] ZM%u zapamietano: CD%d TR%d, sekunda=%lu\n",
                  (unsigned)(unit + 1), d, t, (unsigned long)sec);
}

void loadLast(uint8_t unit) {
    UnitState& st = s_units[unit];
    char kDisk[12], kTrack[12], kSec[12];
    makeNvsKeys(unit, kDisk, sizeof(kDisk), kTrack, sizeof(kTrack), kSec, sizeof(kSec));
    uint8_t  d = s_prefs.getUChar(kDisk, 1);
    uint8_t  t = s_prefs.getUChar(kTrack, 1);
    uint32_t s = s_prefs.getUInt(kSec, 0);
    if (d < 1 || d > MAX_DISC) d = 1;
    if (t < 1) t = 1;
    st.currentDisk       = d;
    st.currentTrack      = t;
    st.cdState           = MechState::Init;
    st.playModesState    = { RepeatMode::Off, false, false };
    st.resumeSecOnBoot   = s;
    st.pendingPersistSec = s;
    st.lastSavedDisk     = d;
    st.lastSavedTrack    = t;
    st.lastSavedSec      = s;
    Serial.printf("[NVS] ZM%u wczytano ostatni utwor: CD%d TR%d, sekunda=%lu\n",
                  (unsigned)(unit + 1), st.currentDisk, st.currentTrack,
                  (unsigned long)st.resumeSecOnBoot);
}

void enterSeek(uint8_t unit, bool discChanged = false) {
    UnitState& st = s_units[unit];
    st.alreadyAsleep   = false;
    st.loadDiscChanged = discChanged;
    enterState(st, discChanged ? MechState::LoadingTrack : MechState::ChangedCd);
    st.seekStartTime       = millis();
    st.audioSilenceSinceMs = 0;

    // Jezeli wybrana plyta jest pusta, a indeks USB jest juz gotowy, przechodzimy
    // na pierwsza niepusta plyte tej zmieniarki.
    if (audioIndexReady() && audioGetTrackCount(unit, st.currentDisk) == 0 && !Diagnostics::hasError()) {
        uint8_t nextDisc = audioFindNextNonEmptyDisc(unit, st.currentDisk);
        if (nextDisc != 0) {
            st.currentDisk     = nextDisc;
            st.currentTrack    = 1;
            st.resumeSecOnBoot = 0;
        }
    }
    if (audioIndexReady() && audioGetTrackCount(unit, st.currentDisk) > 0 &&
        st.currentTrack > audioGetTrackCount(unit, st.currentDisk)) {
        st.currentTrack    = 1;
        st.resumeSecOnBoot = 0;
    }

    uint32_t startSec = st.resumeSecOnBoot;

    st.playSeconds       = (uint8_t)(startSec % 60);
    st.playMinutes       = (uint8_t)((startSec / 60) % 100);
    st.playBaseMs        = millis() - (unsigned long)startSec * 1000UL;
    st.needDisplayUpdate = true;

    portENTER_CRITICAL(&s_persistMux);
    st.pendingPersistSec = startSec;
    st.persistPending    = true;
    portEXIT_CRITICAL(&s_persistMux);

    if (audioPlayTrack(unit, st.currentDisk, st.currentTrack, startSec)) {
        portENTER_CRITICAL(&s_persistMux);
        st.resumeSecOnBoot = 0;
        portEXIT_CRITICAL(&s_persistMux);
    } else {
        Serial.printf("[Audio] ZM%u nosnik jeszcze niegotowy lub brak pliku CD%02d/%02d — czekam...\n",
                      (unsigned)(unit + 1), st.currentDisk, st.currentTrack);
    }
}

void enterPlaying(uint8_t unit, unsigned long now) {
    UnitState& st = s_units[unit];
    enterState(st, MechState::Playing);
    st.audioSilenceSinceMs = 0;
    if (Diagnostics::hasError()) {
        st.playMinutes = 99;
        st.playSeconds = 1;
        st.playBaseMs  = now;
    } else {
        uint32_t plannedSec = (uint32_t)st.playMinutes * 60u + (uint32_t)st.playSeconds;
        uint32_t decoderSec = audioIsPlayingUnit(unit) ? audioGetCurrentTimeSec() : 0;
        uint32_t t = (decoderSec > 0) ? decoderSec : plannedSec;
        st.playMinutes = (uint8_t)((t / 60) % 100);
        st.playSeconds = (uint8_t)(t % 60);
        st.playBaseMs  = now - (unsigned long)t * 1000UL;
    }
    st.needDisplayUpdate = true;
}

void setPlayPosition(UnitState& st, uint32_t sec) {
    uint8_t m = (uint8_t)((sec / 60) % 100);
    uint8_t s = (uint8_t)(sec % 60);
    st.playBaseMs = millis() - (unsigned long)sec * 1000UL;
    if (m != st.playMinutes || s != st.playSeconds) {
        st.playMinutes       = m;
        st.playSeconds       = s;
        st.needDisplayUpdate = true;
    }
}

uint32_t scanDistanceSec(unsigned long elapsedMs) {
    unsigned long t = elapsedMs;
    uint32_t dist = 1;

    unsigned long seg = (t < SCAN_PHASE1_MS) ? t : SCAN_PHASE1_MS;
    dist += (uint32_t)(seg * SCAN_RATE1 / 1000);
    t -= seg;

    if (t > 0) {
        seg = (t < SCAN_PHASE2_MS) ? t : SCAN_PHASE2_MS;
        dist += (uint32_t)(seg * SCAN_RATE2 / 1000);
        t -= seg;
    }
    if (t > 0) {
        dist += (uint32_t)(t * SCAN_RATE3 / 1000);
    }
    return dist;
}

void syncAudioToDisplayClock(UnitState& st) {
    uint32_t target = (uint32_t)st.playMinutes * 60u + (uint32_t)st.playSeconds;
    audioSeekToSec(target);
    st.lastAudioSeek = millis();
}

void endSeekScan(UnitState& st) {
    st.seekScanDir       = 0;
    st.needDisplayUpdate = true;
    syncAudioToDisplayClock(st);
    audioSetInfoSquelch(false);
    audioSetSeekCue(false);
    audioSetSeekMute(false);
}

} // namespace

// ============================================================
// API
// ============================================================
void begin() {
    s_prefs.begin(PREFS_NAMESPACE, false);
    for (uint8_t u = 0; u < NUM_CHANGERS; ++u) {
        loadLast(u);
    }
}

void update(uint8_t unit, unsigned long now, bool radioEngaged, bool selected) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];

    if (radioEngaged && selected && Diagnostics::hasError() &&
        millis() >= USB_ERROR_GRACE_MS) {
        if (st.cdState == MechState::Init || st.cdState == MechState::Idle) {
            enterPlaying(unit, now);
            Serial.printf(">>> ZM%u CdChanger: wejscie w Playing (Error Mode 99:01..99:10)\n",
                          (unsigned)(unit + 1));
        }
    } else {
        if (st.cdState == MechState::Init && radioEngaged && st.initWaitTime != 0 &&
            (now - st.initWaitTime > INIT_DURATION_MS)) {
            if (selected && !st.alreadyAsleep && audioIndexReady()) {
                Serial.printf(">>> ZM%u Init zakonczone (selected=true) -> auto-start!\n",
                              (unsigned)(unit + 1));
                enterSeek(unit, false);
            } else {
                enterState(st, MechState::Idle);
                st.needDisplayUpdate = true;
                Serial.printf(">>> ZM%u C0 -> 80 (Idle)\n", (unsigned)(unit + 1));
            }
        } else if (st.cdState == MechState::Idle && radioEngaged && selected &&
                   !st.alreadyAsleep && audioIndexReady()) {
            Serial.printf(">>> ZM%u Idle + selected=true + audioIndexReady -> auto-start!\n",
                          (unsigned)(unit + 1));
            enterSeek(unit, false);
        }
    }

    const bool mediaReadyForPlay = audioIndexReady() || Diagnostics::hasError();
    if (st.cdState == MechState::LoadingTrack && mediaReadyForPlay &&
        ((now - st.seekStartTime > LOAD_DURATION_MS && st.pollsInState > 0) ||
         (now - st.seekStartTime > 500))) {
        if (st.loadDiscChanged) {
            enterState(st, MechState::ChangedCd);
            st.seekStartTime     = millis();
            st.needDisplayUpdate = true;
            Serial.printf(">>> ZM%u 40 -> 20 (ChangedCd)\n", (unsigned)(unit + 1));
        } else {
            enterPlaying(unit, now);
            Serial.printf(">>> ZM%u 40 -> 00 (Playing!)\n", (unsigned)(unit + 1));
        }
    } else if (st.cdState == MechState::ChangedCd && mediaReadyForPlay &&
               ((now - st.seekStartTime > SEEK_DURATION_MS && st.pollsInState > 0) ||
                (now - st.seekStartTime > 500))) {
        enterPlaying(unit, now);
        Serial.printf(">>> ZM%u 20 -> 00 (Playing!)\n", (unsigned)(unit + 1));
    }

    if (st.cdState == MechState::Seeking && st.seekScanDir == 0) {
        enterState(st, MechState::Playing);
        st.needDisplayUpdate = true;
        Serial.printf(">>> ZM%u 21 -> 00 (Seeking -> Playing!) pozycja %02d:%02d\n",
                      (unsigned)(unit + 1), st.playMinutes, st.playSeconds);
    }

    if (st.cdState == MechState::Playing) {
        if (Diagnostics::hasError()) {
            uint32_t elapsed = (now - st.playBaseMs) / 1000;
            uint8_t newMin = 99;
            uint8_t newSec = 1 + (uint8_t)(elapsed % 10);
            if (newSec != st.playSeconds || newMin != st.playMinutes) {
                st.playSeconds       = newSec;
                st.playMinutes       = newMin;
                st.needDisplayUpdate = true;
            }
        } else {
            if (radioEngaged && selected && audioIndexReady() &&
                !audioIsPlayingUnit(unit) && !audioIsBusyChangingTrackUnit(unit)) {
                if (st.audioSilenceSinceMs == 0) {
                    st.audioSilenceSinceMs = now ? now : 1;
                } else if (now - st.audioSilenceSinceMs >= 600) {
                    st.audioSilenceSinceMs = now;
                    uint32_t sec = st.resumeSecOnBoot ? (uint32_t)st.resumeSecOnBoot
                                                      : ((uint32_t)st.playMinutes * 60u + (uint32_t)st.playSeconds);
                    Serial.printf(">>> [Auto-Resume] ZM%u Playing bez audio — uruchamiam CD%d TR%d (%lus)\n",
                                  (unsigned)(unit + 1), st.currentDisk, st.currentTrack, (unsigned long)sec);
                    if (audioPlayTrack(unit, st.currentDisk, st.currentTrack, sec)) {
                        st.resumeSecOnBoot = 0;
                        st.playBaseMs      = now - sec * 1000UL;
                    }
                }
            } else {
                st.audioSilenceSinceMs = 0;
            }

            uint32_t elapsed = (now - st.playBaseMs) / 1000;
            uint8_t newMin = (uint8_t)((elapsed / 60) % 100);
            uint8_t newSec = (uint8_t)(elapsed % 60);
            if (newSec != st.playSeconds || newMin != st.playMinutes) {
                st.playSeconds       = newSec;
                st.playMinutes       = newMin;
                st.needDisplayUpdate = true;
            }
        }
    }
}

void serviceAutoAdvance(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    if (!audioSongFinished(unit)) return;
    UnitState& st = s_units[unit];

    uint8_t maxTr = audioGetTrackCount(unit, st.currentDisk);
    if (maxTr == 0) maxTr = MAX_TRACK_PER_DISC;

    uint8_t prevDisk  = st.currentDisk;
    uint8_t prevTrack = st.currentTrack;

    NextTrackResult next = modelNextTrack(unit, st.playModesState, st.currentDisk, st.currentTrack,
                                          MAX_DISC, maxTr);
    bool moved = (next.nextDisc != prevDisk) || (next.nextTrack != prevTrack);
    st.currentDisk  = next.nextDisc;
    st.currentTrack = next.nextTrack;

    bool stop = (st.playModesState.repeat == RepeatMode::Off) && !moved;
    if (stop) {
        enterState(st, MechState::Idle);
        st.needDisplayUpdate = true;
        Serial.printf(">> ZM%u AUTO-NEXT: koniec (Repeat Off, ostatni utwor) — STOP\n",
                      (unsigned)(unit + 1));
    } else {
        enterSeek(unit, /*discChanged=*/st.currentDisk != prevDisk);
        Serial.printf(">> ZM%u AUTO-NEXT: CD%d TR%d (repeat=%d, moved=%d)\n",
                      (unsigned)(unit + 1), st.currentDisk, st.currentTrack,
                      (int)st.playModesState.repeat, moved ? 1 : 0);
    }
}

void serviceMediaMount(uint8_t unit, bool allocated, bool selected) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    bool isMounted = audioGetTrackCount(unit, st.currentDisk) > 0 ||
                     audioFindNextNonEmptyDisc(unit, 0) > 0;

    if (isMounted && !st.wasMounted) {
        st.wasMounted = true;
        if (audioGetTrackCount(unit, st.currentDisk) > 0) {
            uint8_t maxTr = audioGetTrackCount(unit, st.currentDisk);
            if (st.currentTrack > maxTr) {
                st.currentTrack    = 1;
                st.resumeSecOnBoot = 0;
            }
            Serial.printf(">>> ZM%u wykryto USB. Wznawiam plyte: CD%d TR%d\n",
                          (unsigned)(unit + 1), st.currentDisk, st.currentTrack);
        } else {
            uint8_t firstDisc = audioFindNextNonEmptyDisc(unit, 0);
            if (firstDisc != 0) {
                st.currentDisk     = firstDisc;
                st.currentTrack    = 1;
                st.resumeSecOnBoot = 0;
                Serial.printf(">>> ZM%u wykryto USB. Ustawiono pierwsza niepusta plyte: CD%d\n",
                              (unsigned)(unit + 1), st.currentDisk);
            }
        }

        if (selected && !st.alreadyAsleep &&
            (st.cdState == MechState::Playing || st.cdState == MechState::LoadingTrack ||
             st.cdState == MechState::ChangedCd || allocated)) {
            if (!audioIsPlayingUnit(unit) && !audioIsBusyChangingTrackUnit(unit)) {
                Serial.printf(">>> ZM%u USB gotowe: wznawiam odtwarzanie (enterSeek)!\n",
                              (unsigned)(unit + 1));
                enterSeek(unit, /*discChanged=*/false);
            }
        }
    } else if (!isMounted && st.wasMounted) {
        st.wasMounted = false;
    }
}

void handlePlayCommand(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    st.alreadyAsleep = false;
    if (audioIsPlayingUnit(unit) || audioIsBusyChangingTrackUnit(unit)) {
        if (st.cdState != MechState::Playing && st.cdState != MechState::LoadingTrack &&
            st.cdState != MechState::ChangedCd) {
            uint32_t t = audioIsPlayingUnit(unit) ? audioGetCurrentTimeSec()
                                                  : ((uint32_t)st.playMinutes * 60u + (uint32_t)st.playSeconds);
            st.playMinutes       = (uint8_t)((t / 60) % 100);
            st.playSeconds       = (uint8_t)(t % 60);
            st.playBaseMs        = millis() - (unsigned long)t * 1000UL;
            enterState(st, MechState::Playing);
            st.needDisplayUpdate = true;
            Serial.printf(">> ZM%u PLAY (wznowienie bez restartu: %02d:%02d)\n",
                          (unsigned)(unit + 1), st.playMinutes, st.playSeconds);
        } else {
            Serial.printf(">> ZM%u PLAY (juz gram — ignoruje)\n", (unsigned)(unit + 1));
        }
    } else {
        Serial.printf(">> ZM%u PLAY command received!\n", (unsigned)(unit + 1));
        enterSeek(unit, /*discChanged=*/true);
    }
}

void nextTrack(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    stopSeekScan(unit);
    uint8_t maxTr = audioGetTrackCount(unit, st.currentDisk);
    if (maxTr == 0) maxTr = MAX_TRACK_PER_DISC;
    if (st.currentTrack < maxTr) {
        st.currentTrack++;
        st.resumeSecOnBoot = 0;
        enterSeek(unit, false);
        Serial.printf(">> ZM%u NEXT TRACK: CD%d TR%d (max=%d)\n",
                      (unsigned)(unit + 1), st.currentDisk, st.currentTrack, maxTr);
    } else {
        uint8_t prevDisc     = st.currentDisk;
        uint8_t nextNonEmpty = audioFindNextNonEmptyDisc(unit, st.currentDisk);
        if (nextNonEmpty != 0) {
            st.currentDisk = nextNonEmpty;
        } else {
            st.currentDisk++;
            if (st.currentDisk > MAX_DISC) st.currentDisk = 1;
        }
        st.currentTrack    = 1;
        st.resumeSecOnBoot = 0;
        enterSeek(unit, st.currentDisk != prevDisc);
        Serial.printf(">> ZM%u NEXT TRACK (koniec CD%d -> CD%d TR%d)\n",
                      (unsigned)(unit + 1), prevDisc, st.currentDisk, st.currentTrack);
    }
}

void prevTrack(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    stopSeekScan(unit);
    uint32_t currentSec = (uint32_t)st.playMinutes * 60u + st.playSeconds;
    st.resumeSecOnBoot = 0;

    if (currentSec > 2) {
        enterSeek(unit, false);
        Serial.printf(">> ZM%u PREV TRACK (Restart utworu): CD%d TR%d\n",
                      (unsigned)(unit + 1), st.currentDisk, st.currentTrack);
    } else if (st.currentTrack > 1) {
        st.currentTrack--;
        enterSeek(unit, false);
        Serial.printf(">> ZM%u PREV TRACK: CD%d TR%d\n",
                      (unsigned)(unit + 1), st.currentDisk, st.currentTrack);
    } else {
        uint8_t prevDisc     = st.currentDisk;
        uint8_t prevNonEmpty = audioFindPrevNonEmptyDisc(unit, st.currentDisk);
        if (prevNonEmpty != 0) {
            st.currentDisk = prevNonEmpty;
        } else if (st.currentDisk <= 1) {
            st.currentDisk = MAX_DISC;
        } else {
            st.currentDisk--;
        }
        uint8_t lastTr = audioGetTrackCount(unit, st.currentDisk);
        if (lastTr == 0) lastTr = 1;
        st.currentTrack    = lastTr;
        st.resumeSecOnBoot = 0;
        enterSeek(unit, st.currentDisk != prevDisc);
        Serial.printf(">> ZM%u PREV TRACK (poczatek CD%d -> CD%d TR%d [ostatni])\n",
                      (unsigned)(unit + 1), prevDisc, st.currentDisk, st.currentTrack);
    }
}

void nextDisc(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    stopSeekScan(unit);
    uint8_t nextNonEmpty = audioFindNextNonEmptyDisc(unit, st.currentDisk);
    if (nextNonEmpty != 0) {
        st.currentDisk = nextNonEmpty;
    } else {
        st.currentDisk++;
        if (st.currentDisk > MAX_DISC) st.currentDisk = 1;
    }
    st.currentTrack    = 1;
    st.resumeSecOnBoot = 0;
    enterSeek(unit, /*discChanged=*/true);
    Serial.printf(">> ZM%u NEXT DISC: CD%d\n", (unsigned)(unit + 1), st.currentDisk);
}

void prevDisc(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    stopSeekScan(unit);
    uint8_t prevNonEmpty = audioFindPrevNonEmptyDisc(unit, st.currentDisk);
    if (prevNonEmpty != 0) {
        st.currentDisk = prevNonEmpty;
    } else if (st.currentDisk <= 1) {
        st.currentDisk = MAX_DISC;
    } else {
        st.currentDisk--;
    }
    st.currentTrack    = 1;
    st.resumeSecOnBoot = 0;
    enterSeek(unit, /*discChanged=*/true);
    Serial.printf(">> ZM%u PREV DISC: CD%d\n", (unsigned)(unit + 1), st.currentDisk);
}

void seek(uint8_t unit, int deltaSec) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    if (st.cdState != MechState::Playing && st.cdState != MechState::Seeking) return;
    const int dir = (deltaSec >= 0) ? +1 : -1;
    const unsigned long now = millis();

    if (st.seekScanDir == dir) return;

    st.seekAnchorSec = (uint32_t)st.playMinutes * 60u + st.playSeconds;
    st.seekScanDir   = dir;
    st.seekScanStart = now;
    st.lastAudioSeek = 0;

    if (st.cdState != MechState::Seeking) {
        enterState(st, MechState::Seeking);
        audioSetInfoSquelch(true);
        audioSetSeekMute(false);
        audioSetSeekCue(true);
    }

    long target = (long)st.seekAnchorSec + (long)dir;
    if (target < 0) target = 0;
    const uint32_t dur = audioGetDurationSec();
    if (dur > 1 && target > (long)(dur - 1)) target = (long)(dur - 1);
    setPlayPosition(st, (uint32_t)target);

    st.needDisplayUpdate = true;
    Serial.printf(">> ZM%u SCAN %s start: CD%d TR%d %02d:%02d\n",
                  (unsigned)(unit + 1), dir > 0 ? "FF" : "REW",
                  st.currentDisk, st.currentTrack, st.playMinutes, st.playSeconds);
}

void serviceSeekRepeat(uint8_t unit, unsigned long now) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    if (st.seekScanDir == 0) return;

    if (st.cdState != MechState::Playing && st.cdState != MechState::Seeking) {
        endSeekScan(st);
        return;
    }

    if (now - st.seekScanStart > SEEK_SCAN_MAX_MS) {
        Serial.printf(">> ZM%u SCAN auto-stop (limit %lus): CD%d TR%d %02d:%02d\n",
                      (unsigned)(unit + 1), SEEK_SCAN_MAX_MS / 1000,
                      st.currentDisk, st.currentTrack, st.playMinutes, st.playSeconds);
        endSeekScan(st);
        return;
    }

    long target = (long)st.seekAnchorSec +
                  (long)st.seekScanDir * (long)scanDistanceSec(now - st.seekScanStart);
    const uint32_t dur = audioGetDurationSec();

    if (target < 0) {
        target = 0;
    } else if (dur > 2 && target >= (long)(dur - 1)) {
        uint8_t maxTr = audioGetTrackCount(unit, st.currentDisk);
        if (maxTr == 0) maxTr = MAX_TRACK_PER_DISC;
        if (st.currentTrack < maxTr) {
            endSeekScan(st);
            st.currentTrack++;
            st.resumeSecOnBoot = 0;
            enterSeek(unit, false);
            Serial.printf(">> ZM%u SCAN FF koniec utworu -> NEXT TRACK CD%d TR%d\n",
                          (unsigned)(unit + 1), st.currentDisk, st.currentTrack);
            return;
        }
        target = (long)(dur - 1);
    }
    setPlayPosition(st, (uint32_t)target);

    if (st.lastAudioSeek == 0 || (now - st.lastAudioSeek) >= SEEK_AUDIO_MS) {
        syncAudioToDisplayClock(st);
    }
}

void stopSeekScan(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    if (st.seekScanDir != 0) {
        Serial.printf(">> ZM%u SCAN stop (0x08 0x00): CD%d TR%d %02d:%02d\n",
                      (unsigned)(unit + 1), st.currentDisk, st.currentTrack,
                      st.playMinutes, st.playSeconds);
        endSeekScan(st);
    }
}

void selectDiscTrack(uint8_t unit, uint8_t disc, uint8_t track) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    stopSeekScan(unit);
    const bool discChanged = (disc != st.currentDisk);
    st.currentDisk       = disc;
    st.currentTrack      = track;
    st.resumeSecOnBoot   = 0;
    enterSeek(unit, discChanged);
    st.needDisplayUpdate = true;
}

void resetToInit(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    enterState(st, MechState::Init);
    st.initWaitTime = 0;
}

void resetToAllocated(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    if (st.cdState == MechState::Playing && audioIsPlayingUnit(unit)) {
        st.needDisplayUpdate = true;
        Serial.printf(">> ZM%u resetToAllocated: gram dalej %02d:%02d\n",
                      (unsigned)(unit + 1), st.playMinutes, st.playSeconds);
        return;
    }
    if (audioIsPlayingUnit(unit) || audioIsBusyChangingTrackUnit(unit)) {
        uint32_t t = audioIsPlayingUnit(unit) ? audioGetCurrentTimeSec()
                                              : ((uint32_t)st.playMinutes * 60u + (uint32_t)st.playSeconds);
        st.playMinutes = (uint8_t)((t / 60) % 100);
        st.playSeconds = (uint8_t)(t % 60);
        st.playBaseMs  = millis() - (unsigned long)t * 1000UL;
        if (st.cdState != MechState::Playing) {
            enterState(st, MechState::Playing);
        }
        st.needDisplayUpdate = true;
        Serial.printf(">> ZM%u resetToAllocated: audio gra, zachowuje Playing %02d:%02d\n",
                      (unsigned)(unit + 1), st.playMinutes, st.playSeconds);
    } else {
        resetToInit(unit);
    }
}

void toggleRepeat(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    switch (st.playModesState.repeat) {
        case RepeatMode::Off: st.playModesState.repeat = RepeatMode::One; break;
        case RepeatMode::One: st.playModesState.repeat = RepeatMode::All; break;
        case RepeatMode::All: st.playModesState.repeat = RepeatMode::Off; break;
    }
    st.needDisplayUpdate = true;
    enqueueModeIcons(unit);
    Serial.printf(">> ZM%u TOGGLE REPEAT -> %d\n", (unsigned)(unit + 1), (int)st.playModesState.repeat);
}

void toggleShuffle(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    st.playModesState.shuffle = !st.playModesState.shuffle;
    st.needDisplayUpdate      = true;
    enqueueModeIcons(unit);
    Serial.printf(">> ZM%u TOGGLE SHUFFLE -> %d\n", (unsigned)(unit + 1), st.playModesState.shuffle ? 1 : 0);
}

void toggleIntro(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    st.playModesState.intro = !st.playModesState.intro;
    st.needDisplayUpdate    = true;
    enqueueModeIcons(unit);
    Serial.printf(">> ZM%u TOGGLE INTRO -> %d\n", (unsigned)(unit + 1), st.playModesState.intro ? 1 : 0);
}

void noteFirstPing(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    if (st.initWaitTime == 0) {
        st.initWaitTime = millis();
    }
}

void notePolled(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    if (st.pollsInState < 0xFFFF) st.pollsInState++;
}

void sleep(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    UnitState& st = s_units[unit];
    if (st.alreadyAsleep) return;
    st.alreadyAsleep = true;

    const bool ownsAudio = (audioActiveUnit() == (int8_t)unit);
    if (st.seekScanDir != 0 || ownsAudio) {
        st.seekScanDir = 0;
        audioSetSeekCue(false);
        audioSetSeekMute(false);
        audioSetInfoSquelch(false);
    }

    uint32_t stopSec = 0;
    if (audioIsPlayingUnit(unit)) {
        stopSec = audioGetCurrentTimeSec();
    } else if (st.cdState == MechState::Playing || st.cdState == MechState::LoadingTrack ||
               st.cdState == MechState::ChangedCd) {
        stopSec = (uint32_t)st.playMinutes * 60u + (uint32_t)st.playSeconds;
    } else {
        stopSec = st.resumeSecOnBoot;
    }
    portENTER_CRITICAL(&s_persistMux);
    st.resumeSecOnBoot   = stopSec;
    st.pendingPersistSec = stopSec;
    st.persistPending    = true;
    portEXIT_CRITICAL(&s_persistMux);

    audioStopUnit(unit);
    enterState(st, MechState::Init);
    st.initWaitTime      = 0;
    st.needDisplayUpdate = false;
}

void servicePersist(bool flashWriteAllowed) {
    if (!flashWriteAllowed) return;
    const unsigned long now = millis();
    for (uint8_t u = 0; u < NUM_CHANGERS; ++u) {
        UnitState& st = s_units[u];
        uint8_t  d = 0, t = 0;
        uint32_t sec = 0;
        bool     shouldWrite = false;
        bool     updateTimer = false;

        portENTER_CRITICAL(&s_persistMux);
        if (st.persistPending) {
            st.persistPending = false;
            d   = st.currentDisk;
            t   = st.currentTrack;
            sec = audioIsPlayingUnit(u) ? audioGetCurrentTimeSec() : st.pendingPersistSec;
            shouldWrite = true;
            updateTimer = true;
        } else if (st.cdState == MechState::Playing && audioIsPlayingUnit(u) &&
                   now - st.lastPeriodicPersist > PERIODIC_PERSIST_MS) {
            d   = st.currentDisk;
            t   = st.currentTrack;
            sec = audioGetCurrentTimeSec();
            shouldWrite = true;
            updateTimer = true;
        }
        portEXIT_CRITICAL(&s_persistMux);

        if (updateTimer) st.lastPeriodicPersist = now;
        if (shouldWrite) doPersist(u, d, t, sec);
    }
}

void persistNow() {
    for (uint8_t u = 0; u < NUM_CHANGERS; ++u) {
        UnitState& st = s_units[u];
        uint8_t  d = 0, t = 0;
        uint32_t sec = 0;
        portENTER_CRITICAL(&s_persistMux);
        st.persistPending = false;
        d   = st.currentDisk;
        t   = st.currentTrack;
        sec = audioIsPlayingUnit(u) ? audioGetCurrentTimeSec() : st.pendingPersistSec;
        portEXIT_CRITICAL(&s_persistMux);
        doPersist(u, d, t, sec);
    }
}

void wake(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    s_units[unit].alreadyAsleep = false;
    audioSetVolume(AUDIO_VOLUME);
}

void enqueueModeIcons(uint8_t unit) {
    if (unit >= NUM_CHANGERS) return;
    const PlayModes& pm = s_units[unit].playModesState;
    UnilinkProtocol::enqueueModeIconsHelper(unit, (uint8_t)pm.repeat, pm.shuffle, pm.intro);
}

MechState  mechState(uint8_t unit)  { return (unit < NUM_CHANGERS) ? s_units[unit].cdState : MechState::Init; }
bool       isSeeking(uint8_t unit)  { return (unit < NUM_CHANGERS) && s_units[unit].cdState == MechState::Seeking; }
uint8_t    statusByte(uint8_t unit) { return UnilinkFrame::statusByte(mechState(unit)); }

uint8_t disk(uint8_t unit)    { return (unit < NUM_CHANGERS) ? s_units[unit].currentDisk  : 1; }
uint8_t track(uint8_t unit)   { return (unit < NUM_CHANGERS) ? s_units[unit].currentTrack : 1; }
uint8_t minutes(uint8_t unit) { return (unit < NUM_CHANGERS) ? s_units[unit].playMinutes  : 0; }
uint8_t seconds(uint8_t unit) { return (unit < NUM_CHANGERS) ? s_units[unit].playSeconds  : 0; }

void setDisk(uint8_t unit, uint8_t disc) {
    if (unit < NUM_CHANGERS && disc >= 1 && disc <= MAX_DISC) {
        s_units[unit].currentDisk = disc;
    }
}

void setTrack(uint8_t unit, uint8_t track) {
    if (unit < NUM_CHANGERS && track >= 1) {
        s_units[unit].currentTrack = track;
    }
}

PlayModes  playModes(uint8_t unit)  { return (unit < NUM_CHANGERS) ? s_units[unit].playModesState : PlayModes{RepeatMode::Off, false, false}; }
RepeatMode repeatMode(uint8_t unit) { return (unit < NUM_CHANGERS) ? s_units[unit].playModesState.repeat : RepeatMode::Off; }
bool       shuffle(uint8_t unit)    { return (unit < NUM_CHANGERS) && s_units[unit].playModesState.shuffle; }
bool       intro(uint8_t unit)      { return (unit < NUM_CHANGERS) && s_units[unit].playModesState.intro; }

bool isDisplayDirty(uint8_t unit)    { return (unit < NUM_CHANGERS) && s_units[unit].needDisplayUpdate; }
void clearDisplayDirty(uint8_t unit) { if (unit < NUM_CHANGERS) s_units[unit].needDisplayUpdate = false; }

NextTrackResult modelNextTrack(uint8_t unit, PlayModes modes, uint8_t disc, uint8_t track,
                               uint8_t maxDisc, uint8_t maxTrack) {
    NextTrackResult result = {disc, track};

    switch (modes.repeat) {
        case RepeatMode::One:
            break;

        case RepeatMode::All:
            if (track < maxTrack) {
                result.nextTrack = track + 1;
            } else {
                result.nextTrack = 1;
                uint8_t nextNonEmpty = audioFindNextNonEmptyDisc(unit, disc);
                if (nextNonEmpty != 0) {
                    result.nextDisc = nextNonEmpty;
                } else {
                    result.nextDisc = (disc >= maxDisc) ? 1 : disc + 1;
                }
            }
            break;

        case RepeatMode::Off:
            if (track < maxTrack) {
                result.nextTrack = track + 1;
            } else {
                uint8_t nextNonEmpty = audioFindNextNonEmptyDisc(unit, disc);
                if (nextNonEmpty > disc) {
                    result.nextDisc  = nextNonEmpty;
                    result.nextTrack = 1;
                }
            }
            break;
    }

    return result;
}

} // namespace CdChanger
