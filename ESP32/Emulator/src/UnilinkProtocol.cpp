// =============================================================================
// UnilinkProtocol.cpp — sesja wielu zmieniarek CD na magistrali Sony Unilink
// =============================================================================
// Pozostałe części modułu:
//   * UnilinkFramesTx.cpp    — budowanie ramek statusu, ekranu, magazynka
//   * UnilinkDisplayText.cpp — CD-Text (0xD2/0xDA/0xD7, 0xC9/0xD9) i OBD
//   * UnilinkScheduler.cpp   — kolejki TX, sloty grantów, arbitraż Slave Break
// =============================================================================
#include "UnilinkProtocolInternal.h"
#include "AudioPlayer.h"
#include "CdChanger.h"
#include "Config.h"
#include "Diagnostics.h"
#include "Magazine.h"
#include "MultiTestLogger.h"
#include "UnilinkBus.h"
#include "UnilinkFrame.h"
#include <Preferences.h>

namespace UnilinkProtocol {

namespace detail {

VirtualUnit   s_units[NUM_CHANGERS] = {};
volatile bool s_busActive           = false;

unsigned long s_lastPoll15Ms         = 0;
unsigned long s_nextBreakMs          = 0;
bool          s_breakAwaitingPoll    = false;
unsigned long s_breakDoneMs          = 0;
uint8_t       s_breakFailStreak      = 0;
uint8_t       s_noWaveStreak         = 0;
unsigned long s_suppressBreakUntilMs = 0;

ProtoStats    s_stat = {};

} // namespace detail

namespace {

using namespace detail;

TaskHandle_t s_task = nullptr;
Preferences  s_prefs;

int8_t        s_lastAnyoneUnit     = -1;
unsigned long s_lastAnyAppointMs   = 0;
bool          s_dualListenWaited   = false;
bool          s_partialMagicWaited = false;
uint8_t       s_partialMagicCount  = 0;
unsigned long s_magicSentMs        = 0;
uint8_t       s_magicStreak        = 0;

volatile bool s_persistAddrPending = false;

// BUS_ON po filtracji
bool          s_busRawLast        = false;
unsigned long s_busEdgeMs         = 0;
unsigned long s_busOffSinceMs     = 0;
unsigned long s_busOnSinceMs      = 0;
bool          s_busOffStopped     = false;
bool          s_radioAnnouncedOff = false;
bool          s_sessionAtBusOff   = false;

// Aktywnosc radia i statystyki
unsigned long          s_lastFrameMs      = 0;
volatile unsigned long s_lastAnyOwnPingMs = 0;
bool                   s_silentReported   = false;
unsigned long          s_lastStatMs       = 0;
uint8_t                s_statLogDiv       = 0;

// ---------------------------------------------------------------------------
// Pomocnicze wyszukiwanie jednostek
// ---------------------------------------------------------------------------
uint8_t pingAddrNow(uint8_t unit)
{
    const VirtualUnit& u = s_units[unit];
    if (u.appointed) return u.myAddr;
    return u.nvsAddr;
}

int findAppointedByAddr(uint8_t addr)
{
    if (addr == 0) return -1;
    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        if (s_units[i].appointed && s_units[i].myAddr == addr) return (int)i;
    }
    return -1;
}

int findPingUnitByAddr(uint8_t addr)
{
    if (addr == 0) return -1;
    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        if (pingAddrNow(i) == addr) return (int)i;
    }
    return -1;
}

bool isOurAddr(uint8_t addr)
{
    return findPingUnitByAddr(addr) >= 0;
}

bool anyUnitAppointed()
{
    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        if (s_units[i].appointed) return true;
    }
    return false;
}

bool anyUnitSelected()
{
    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        if (s_units[i].selected) return true;
    }
    return false;
}

bool anyUnitHasNvsAddr()
{
    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        if (s_units[i].nvsAddr != 0) return true;
    }
    return false;
}

void makeAddrNvsKeys(uint8_t unit, char* kAddr, size_t sA, char* kAlloc, size_t sAl, char* kMask, size_t sM)
{
    if (unit == 0) {
        strlcpy(kAddr,  "myAddr",    sA);
        strlcpy(kAlloc, "allocated", sAl);
        strlcpy(kMask,  "claimMask", sM);
    } else {
        snprintf(kAddr,  sA,  "u%u_addr",  (unsigned)unit);
        snprintf(kAlloc, sAl, "u%u_alloc", (unsigned)unit);
        snprintf(kMask,  sM,  "u%u_mask",  (unsigned)unit);
    }
}

// ---------------------------------------------------------------------------
// Sesja: przydzial adresu, reset magistrali, dolaczanie
// ---------------------------------------------------------------------------
void adoptAddress(uint8_t unit, uint8_t addr, uint8_t appointCmd2, unsigned long now, const char* how)
{
    if (unit >= NUM_CHANGERS) return;
    VirtualUnit& u = s_units[unit];

    u.appointed        = true;
    u.appointConfirmed = false;
    u.myAddr           = addr;
    u.nvsAddr          = 0;
    u.rawAppointCmd2   = appointCmd2;
    u.appointMs        = now;
    u.lastOwnPingMs    = now;
    u.displayYielded   = false;
    u.anyoneAttempts   = 0;
    u.discoveryRejected = false;
    s_lastAnyOwnPingMs = now;
    s_dualListenWaited = false;
    s_magicStreak      = 0;

    if ((appointCmd2 & 0x0F) != 0) {
        u.claimMask = (uint8_t)(appointCmd2 & 0x0F);
    }
    if (appointCmd2 != 0 && (appointCmd2 & 0xF0) != 0x10) {
        Serial.printf(">> [WARN] ZM%u nietypowy gorny nibbel appoint CMD2=0x%02X!\n",
                      (unsigned)(unit + 1), appointCmd2);
        MultiTestLogger::logEvent("WARN ZM%u unexpected appoint cmd2=0x%02X",
                                  (unsigned)(unit + 1), appointCmd2);
    }

    clearPendingTx(unit);
    u.shown.valid = false;
    resetCdTextCache(unit);
    CdChanger::resetToAllocated(unit);
    enqueueChangerRegistration(unit);
    s_persistAddrPending = true;

    Serial.printf(">> ZM%u adres 0x%02X (%s), cmd2=0x%02X -> maska 0x%02X -> rejestracja 0x30\n",
                  (unsigned)(unit + 1), addr, how, appointCmd2, u.claimMask);
    MultiTestLogger::logEvent("ADOPT ZM%u addr=0x%02X how=%s cmd2=0x%02X mask=0x%02X",
                              (unsigned)(unit + 1), addr, how, appointCmd2, u.claimMask);
}

void onBusReset(unsigned long now)
{
    const bool wasAnyAppointed = anyUnitAppointed();
    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        VirtualUnit& u = s_units[i];
        u.appointed         = false;
        u.appointConfirmed  = false;
        u.myAddr            = ADDR_GROUP_CD;
        u.nvsAddr           = 0;
        u.selected          = false;
        u.displayYielded    = false;
        u.anyoneAttempts    = 0;
        u.discoveryRejected = false;
        u.shown.valid       = false;
        resetCdTextCache(i);
    }
    s_lastAnyoneUnit     = -1;
    s_dualListenWaited   = false;
    s_partialMagicWaited = false;
    s_lastPoll15Ms       = now;
    s_nextBreakMs        = now + 1500;
    clearAllPendingTx();

    Diagnostics::recordNote("RESET");
    MultiTestLogger::logEvent("BUS_RESET 18 10 01 00 (wasAppointed=%d)", wasAnyAppointed ? 1 : 0);

    if (wasAnyAppointed) {
        Serial.println(">> Radio: reset magistrali (18 10 01 00) — ponowne discovery");
        if (millis() > CRASHLOG_GRACE_MS && (now - s_busOnSinceMs) > CRASHLOG_BUS_ON_GRACE_MS) {
            Serial.captureCrashSnapshot("RADIO BUS RESET 18 10 01 00");
        }
    } else {
        Serial.println(">> Radio: reset magistrali — discovery");
    }
}

void maybeSendMagic(const Frame& f, unsigned long now, bool partialJoin)
{
    if (!partialJoin) {
        if (anyUnitHasNvsAddr() && !s_dualListenWaited) {
            s_dualListenWaited = true;
            return;
        }
    } else {
        if (!s_partialMagicWaited) {
            s_partialMagicWaited = true;
            return;
        }
        if (s_partialMagicCount >= 2) return;
    }

    if (now - s_magicSentMs < MAGIC_MIN_INTERVAL_MS) return;
    if (s_magicStreak >= MAGIC_MAX_ATTEMPTS && now - s_magicSentMs < MAGIC_BACKOFF_MS) return;
    if (s_magicStreak >= MAGIC_MAX_ATTEMPTS) s_magicStreak = 0;

    static const uint8_t magic[6] = { 0x10, 0x18, 0x04, 0x00, 0x2C, 0x00 };
    if (UnilinkBus::respond(f, magic, sizeof(magic))) {
        s_magicSentMs = now;
        s_magicStreak++;
        if (partialJoin) {
            s_partialMagicCount++;
        } else {
            for (uint8_t i = 0; i < NUM_CHANGERS; ++i) s_units[i].nvsAddr = 0;
        }
        Diagnostics::recordFrame("TX", magic, sizeof(magic));
        MultiTestLogger::logFrame("TX", magic, sizeof(magic));
        MultiTestLogger::logEvent("MAGIC 10 18 04 00 (partial=%d streak=%u)",
                                  partialJoin ? 1 : 0, (unsigned)s_magicStreak);
        Serial.printf(">> 01 11 (%s): zglaszam sie (10 18 04 00), proba %u\n",
                      partialJoin ? "brak 2. zmieniarki" : "bez przydzialu", s_magicStreak);
    }
}

void stopByRadio(uint8_t unit, const char* why)
{
    if (unit >= NUM_CHANGERS) return;
    const MechState ms = CdChanger::mechState(unit);
    if (ms == MechState::Init || ms == MechState::Idle) return;
    Serial.printf(">> ZM%u stop odtwarzania (%s)\n", (unsigned)(unit + 1), why);
    MultiTestLogger::logEvent("STOP ZM%u (%s)", (unsigned)(unit + 1), why);
    CdChanger::sleep(unit);
    clearPendingTx(unit);
}

void deselectOtherUnits(uint8_t activeUnit, const char* why)
{
    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        if (i == activeUnit) continue;
        if (s_units[i].selected) {
            s_units[i].selected = false;
            stopByRadio(i, why);
        }
    }
}

// ---------------------------------------------------------------------------
// Komendy od radia (dla konkretnej jednostki `unit`)
// ---------------------------------------------------------------------------
void handleRequest84(uint8_t unit, const Frame& f)
{
    const uint8_t c2 = f.data[3];
    if (c2 == 0xD9) {
        enqueueTextField8(unit, false, f.data[5]);
    } else if (c2 == 0xD7) {
        const uint8_t d4 = (f.len >= 11) ? f.data[8] : 0x01;
        if (d4 == 0x00) {
            enqueueDiscTextBlock(unit, discFromRequest(unit, f));
        } else {
            if (s_units[unit].textFlagState >= 2) {
                enqueueTextEnd(unit);
            } else {
                enqueueTrackTextBlock(unit, true, true);
            }
        }
    } else if (c2 == 0xD2) {
        enqueueTrackTextBlock(unit, false, true);
    } else if (c2 == 0xDA || c2 == 0xDD) {
        enqueueDiscTextBlock(unit, discFromRequest(unit, f));
    } else if (c2 == 0x95) {
        enqueueMagazineMap(unit);
    } else if (c2 == 0x97) {
        enqueueDiscInfo(unit, discFromRequest(unit, f));
    }
}

void handleDirectSelect(uint8_t unit, const Frame& f)
{
    const uint8_t disc = (uint8_t)(f.data[3] & 0x0F);
    uint8_t track = 1;
    if (f.len >= 11) {
        const uint8_t raw = f.data[5];
        if (raw == 0xFF || raw == 0x00) track = 1;
        else if ((raw & 0xF0) == 0xF0) track = (uint8_t)(raw & 0x0F);
        else track = UnilinkFrame::decodeBcd(raw);
        if (track == 0) track = 1;
    }
    const bool discValid = disc >= 1 && disc <= MAX_DISC &&
                           ((Magazine::presenceMap(unit) >> (disc - 1)) & 1);
    uint8_t maxTrack = audioGetTrackCount(unit, disc);
    if (maxTrack == 0) maxTrack = MAX_TRACKS;
    if (discValid && track >= 1 && track <= maxTrack) {
        CdChanger::selectDiscTrack(unit, disc, track);
        onTrackNavigated(unit, millis());
        onDiscChanged(unit, disc);
        serviceCdText(unit, millis());
        Serial.printf(">> ZM%u 0xB0: CD%u TR%u\n", (unsigned)(unit + 1), disc, track);
    } else {
        Serial.printf(">> ZM%u 0xB0 odrzucone: CD%u TR%u (max %u)\n",
                      (unsigned)(unit + 1), disc, track, maxTrack);
    }
}

void handleCommand(uint8_t unit, const Frame& f, unsigned long now)
{
    VirtualUnit& u = s_units[unit];
    const uint8_t c1 = f.data[2];
    const uint8_t c2 = f.data[3];

    if (c1 != 0x84) {
        deselectOtherUnits(unit, "inna zmieniarka otrzymala komende");
        const bool wasSelected = u.selected;
        u.selected = true;
        if (!wasSelected) {
            const Diagnostics::SystemError err = Diagnostics::getError();
            if (err == Diagnostics::SystemError::EmptyDisc || err == Diagnostics::SystemError::FileErr) {
                Diagnostics::clearError(err);
            }
        }
        if (!wasSelected || u.displayYielded) {
            u.displayYielded = false;
            u.shown.valid    = false;
        }
        MultiTestLogger::logEvent("CMD ZM%u (0x%02X) c1=0x%02X c2=0x%02X",
                                  (unsigned)(unit + 1), (unsigned)u.myAddr, c1, c2);
    }

    switch (c1) {
        case 0x20:
            CdChanger::handlePlayCommand(unit);
            onTrackNavigated(unit, now);
            onDiscChanged(unit, CdChanger::disk(unit));
            break;
        case 0x24: CdChanger::seek(unit, +SEEK_STEP_SEC); break;
        case 0x25: CdChanger::seek(unit, -SEEK_STEP_SEC); break;
        case 0x26: {
            const uint8_t oldDisc = CdChanger::disk(unit);
            CdChanger::nextTrack(unit);
            onTrackNavigated(unit, now);
            if (CdChanger::disk(unit) != oldDisc) {
                onDiscChanged(unit, CdChanger::disk(unit));
            }
            serviceCdText(unit, now);
            break;
        }
        case 0x27: {
            const uint8_t oldDisc = CdChanger::disk(unit);
            CdChanger::prevTrack(unit);
            onTrackNavigated(unit, now);
            if (CdChanger::disk(unit) != oldDisc) {
                onDiscChanged(unit, CdChanger::disk(unit));
            }
            serviceCdText(unit, now);
            break;
        }
        case 0x28:
            CdChanger::nextDisc(unit);
            onTrackNavigated(unit, now);
            onDiscChanged(unit, CdChanger::disk(unit));
            serviceCdText(unit, now);
            break;
        case 0x29:
            CdChanger::prevDisc(unit);
            onTrackNavigated(unit, now);
            onDiscChanged(unit, CdChanger::disk(unit));
            serviceCdText(unit, now);
            break;
        case 0x34: CdChanger::toggleRepeat(unit);  break;
        case 0x35: CdChanger::toggleShuffle(unit); break;
        case 0x36: CdChanger::toggleIntro(unit);   break;
        case 0x84: handleRequest84(unit, f); break;
        case 0xB0: handleDirectSelect(unit, f); break;
        default: break;
    }
}

// ---------------------------------------------------------------------------
// Odbiór ramek z magistrali
// ---------------------------------------------------------------------------
void recordEdges(const Frame& f)
{
    if (!UnilinkBus::pcntActive()) return;
    const uint8_t e[6] = { f.pcntEdges, f.isrEdges, f.glitchEdges, f.spikeEdges, f.maxLatUs, f.minGapUs };
    Diagnostics::recordFrame("EDGE", e, sizeof(e));
    MultiTestLogger::logFrame("EDGE", e, sizeof(e));
}

void serviceSlowEdges(unsigned long now)
{
    static uint32_t      seen   = 0;
    static unsigned long lastMs = 0;
    if (!UnilinkBus::latencyActive()) return;
    uint32_t lastLat = 0;
    const uint32_t seq = UnilinkBus::slowEdges(lastLat);
    if (seq == seen || now - lastMs < 200) return;
    const uint32_t n = seq - seen;
    seen   = seq;
    lastMs = now;
    if (lastLat > 0xFFFF) lastLat = 0xFFFF;
    const uint8_t d[3] = { (uint8_t)(lastLat >> 8), (uint8_t)lastLat, (uint8_t)(n > 255 ? 255 : n) };
    Diagnostics::recordFrame("SLOW", d, sizeof(d));
}

void handleFrame(const Frame& f, unsigned long now)
{
    if (f.broken) {
        Diagnostics::recordFrame("CUT", f.data, f.len);
        MultiTestLogger::logFrame("CUT", f.data, f.len);
        recordEdges(f);
        s_stat.bad++;
        return;
    }
    if (UnilinkFrame::validate(f.data, f.len) != UnilinkFrame::ValidateResult::Ok) {
        Diagnostics::recordFrame("BAD", f.data, f.len);
        MultiTestLogger::logFrame("BAD", f.data, f.len);
        s_stat.bad++;
        return;
    }
    s_lastFrameMs    = now;
    s_silentReported = false;
    Diagnostics::recordFrame(f.recovered ? "FIX" : "RX", f.data, f.len);
    MultiTestLogger::logFrame(f.recovered ? "FIX" : "RX", f.data, f.len);
    if (f.recovered) recordEdges(f);
    if (f.replyLen) {
        Diagnostics::recordFrame("TX", f.reply, f.replyLen);
        MultiTestLogger::logFrame("TX", f.reply, f.replyLen);
    }

    const uint8_t rad = f.data[0];
    const uint8_t tad = f.data[1];
    const uint8_t c1  = f.data[2];
    const uint8_t c2  = f.data[3];
    const bool fromMaster = (tad == ADDR_MASTER);
    const bool fromHost   = (tad == ADDR_MASTER || tad == ADDR_DISPLAY);

    // Reset magistrali obowiazuje zawsze, takze przy BUS_ON=0.
    if (rad == ADDR_BROADCAST && fromMaster && c1 == 0x01 && c2 == 0x00) {
        onBusReset(now);
        return;
    }
    if (!s_busActive) return;

    // Okno ochronne przed kolizjami ze Slave Break.
    if (fromHost && !isOurAddr(rad) && rad != ADDR_BROADCAST) {
        s_suppressBreakUntilMs = now + FOREIGN_POLL_GUARD_MS;
    }
    if (rad == ADDR_DISPLAY && !isOurAddr(tad)) {
        s_suppressBreakUntilMs = now + FOREIGN_POLL_GUARD_MS;
    }

    // Szybkie wznowienie z NVS: radio adresuje zapamietana zmieniarke bez discovery.
    if (fromHost || tad == 0x11) {
        for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
            VirtualUnit& u = s_units[i];
            if (!u.appointed && u.nvsAddr != 0 &&
                (rad == u.nvsAddr || (rad == ADDR_BROADCAST && c1 == 0xF0 && c2 == u.nvsAddr))) {
                if (findAppointedByAddr(u.nvsAddr) < 0) {
                    adoptAddress(i, u.nvsAddr, 0x00, now, "radio pamieta adres z NVS");
                }
            }
        }
    }

    // --- Ping 01 12 (odpowiada przerwanie) ---
    if (c1 == 0x01 && c2 == 0x12 && fromHost) {
        const int idx = findPingUnitByAddr(rad);
        if (idx < 0) return;
        const uint8_t u = (uint8_t)idx;
        if (!f.replyLen) {
            uint8_t r[6] = { tad, rad, 0x00, UnilinkFrame::statusByte(CdChanger::mechState(u)), 0, 0 };
            r[4] = UnilinkFrame::parity1(r[0], r[1], r[2], r[3]);
            if (UnilinkBus::respond(f, r, sizeof(r))) {
                Diagnostics::recordFrame("TX", r, sizeof(r));
                MultiTestLogger::logFrame("TX", r, sizeof(r));
            }
        }
        s_stat.pings++;
        s_units[u].lastOwnPingMs = now;
        s_lastAnyOwnPingMs       = now;
        CdChanger::noteFirstPing(u);
        CdChanger::notePolled(u);
        return;
    }

    // --- Request polling 18 10 01 15 (zglasza nas przerwanie) ---
    if (rad == ADDR_BROADCAST && fromMaster && c1 == 0x01 && c2 == 0x15) {
        s_stat.poll15++;
        s_lastPoll15Ms      = now;
        s_breakAwaitingPoll = false;
        s_breakFailStreak   = 0;
        s_noWaveStreak      = 0;
        s_nextBreakMs       = 0;
        if (f.replyLen) s_stat.claims++;
        return;
    }

    // --- Grant 3X 10/14 01 13 (ramke wysyla przerwanie) ---
    if (fromHost && c1 == 0x01 && c2 == 0x13) {
        const int idx = findAppointedByAddr(rad);
        if (idx < 0) return;
        const uint8_t u = (uint8_t)idx;
        if (!f.replyLen) {
            uint8_t fr[16];
            DisplayKey key;
            const int n = buildDisplayFrame(u, fr, key);
            if (UnilinkBus::respond(f, fr, n)) {
                Diagnostics::recordFrame("TX", fr, n);
                MultiTestLogger::logFrame("TX", fr, n);
                s_units[u].shown = key;
                if (s_units[u].shown.seconds != 0xFF) s_units[u].lastTimeFrameMs = now;
            }
        }
        s_stat.grants++;
        CdChanger::notePolled(u);
        return;
    }

    // --- ANYONE? 18 10 01 02 ---
    if (rad == ADDR_BROADCAST && fromMaster && c1 == 0x01 && c2 == 0x02) {
        // Jesli to nowa fala discovery (> 2 s od ostatniego przydzialu albo adres
        // niepotwierdzony z NVS), uniewazniamy stare przydzialy, ale w trakcie jednej
        // fali discovery (< 2 s) juz przydzielone jednostki milcza i oddaja glos kolejnym!
        for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
            VirtualUnit& u = s_units[i];
            if (u.appointed && (!u.appointConfirmed || (now - s_lastAnyAppointMs) > 2000)) {
                u.nvsAddr          = u.myAddr;
                u.appointed        = false;
                u.appointConfirmed = false;
                u.selected         = false;
                u.anyoneAttempts   = 0;
                u.discoveryRejected = false;
            }
        }

        // Wybierz pierwsza jeszcze nieprzydzielona jednostke
        int candidate = -1;
        for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
            if (!s_units[i].appointed && !s_units[i].discoveryRejected) {
                candidate = (int)i;
                break;
            }
        }
        if (candidate < 0) return;

        uint8_t info[11];
        buildDeviceInfo(ADDR_GROUP_CD, info);
        if (UnilinkBus::respond(f, info, sizeof(info))) {
            VirtualUnit& u = s_units[candidate];
            u.anyoneAnsweredMs = now;
            u.anyoneAttempts++;
            s_lastAnyoneUnit = (int8_t)candidate;
            Diagnostics::recordFrame("TX", info, sizeof(info));
            MultiTestLogger::logFrame("TX", info, sizeof(info));
            MultiTestLogger::logEvent("ANYONE reply ZM%u (attempt=%u)",
                                      (unsigned)(candidate + 1), (unsigned)u.anyoneAttempts);
            Serial.printf(">> ANYONE?: zglaszam zmieniarke ZM%u (10 30 8C, proba %u)\n",
                          (unsigned)(candidate + 1), (unsigned)u.anyoneAttempts);
            if (u.anyoneAttempts >= 4) {
                u.discoveryRejected = true;
                MultiTestLogger::logEvent("WARN ZM%u brak appoint po %u probach -> wstrzymuje zglaszanie",
                                          (unsigned)(candidate + 1), (unsigned)u.anyoneAttempts);
                Serial.printf(">> [WARN] ZM%u nie dostala appoint po %u probach — wstrzymuje\n",
                              (unsigned)(candidate + 1), (unsigned)u.anyoneAttempts);
            }
        }
        return;
    }

    // --- Appoint 3X 10 02 YY ---
    if (fromMaster && c1 == 0x02 && (rad & 0xF0) == ADDR_GROUP_CD) {
        int target = findAppointedByAddr(rad);
        if (target < 0 && s_lastAnyoneUnit >= 0 && s_lastAnyoneUnit < (int8_t)NUM_CHANGERS) {
            VirtualUnit& cand = s_units[s_lastAnyoneUnit];
            if (!cand.appointed && (now - cand.anyoneAnsweredMs) < APPOINT_AFTER_ANYONE_MS) {
                target = s_lastAnyoneUnit;
            }
        }
        if (target < 0) {
            for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
                if (!s_units[i].appointed && s_units[i].nvsAddr != 0 && rad == s_units[i].nvsAddr) {
                    target = (int)i;
                    break;
                }
            }
        }
        if (target < 0) return;

        uint8_t info[11];
        buildDeviceInfo(rad, info);
        if (UnilinkBus::respond(f, info, sizeof(info))) {
            Diagnostics::recordFrame("TX", info, sizeof(info));
            MultiTestLogger::logFrame("TX", info, sizeof(info));
        }
        adoptAddress((uint8_t)target, rad, c2, now, "appoint");
        s_units[target].appointConfirmed = true;
        s_lastAnyAppointMs = now;
        s_lastAnyoneUnit   = -1;
        return;
    }

    // --- 18 10 01 11: czy jest nieprzydzielona zmieniarka? ---
    if (rad == ADDR_BROADCAST && fromMaster && c1 == 0x01 && c2 == 0x11) {
        int appointedCount = 0;
        bool hasUnappointed = false;
        for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
            if (s_units[i].appointed) appointedCount++;
            else if (!s_units[i].discoveryRejected) hasUnappointed = true;
        }
        if (appointedCount == 0) {
            maybeSendMagic(f, now, /*partialJoin=*/false);
        } else if (hasUnappointed) {
            maybeSendMagic(f, now, /*partialJoin=*/true);
        }
        return;
    }

    if (!anyUnitAppointed()) return;

    // --- Arbitraz ekranu 0x70 ---
    if (rad == ADDR_DISPLAY) {
        if (!isOurAddr(tad)) {
            s_suppressBreakUntilMs = now + FOREIGN_POLL_GUARD_MS;
            return;
        }
    }

    // --- Rozglaszane informacje radia ---
    if (rad == ADDR_BROADCAST) {
        if (fromMaster && c1 == 0x08 && c2 == 0x00) {
            for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
                if (CdChanger::isSeeking(i)) {
                    s_units[i].justEndedSeek = true;
                }
                CdChanger::stopSeekScan(i);
            }
        } else if (c1 == 0x87 && (tad == ADDR_MASTER || tad == 0x11)) {
            if ((c2 & 0x03) != 0x03) {
                Serial.printf(">> Radio wylaczone (87 %02X)\n", c2);
                MultiTestLogger::logEvent("POWER_OFF 87 %02X", c2);
                s_radioAnnouncedOff = true;
                for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
                    s_units[i].selected = false;
                    stopByRadio(i, "radio wylaczone");
                }
            } else {
                Serial.printf(">> Radio wlaczone (87 %02X)\n", c2);
                MultiTestLogger::logEvent("POWER_ON 87 %02X", c2);
                s_radioAnnouncedOff = false;
                for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
                    CdChanger::wake(i);
                }
            }
        } else if (fromMaster && c1 == 0xF0) {
            const int idx = findAppointedByAddr(c2);
            MultiTestLogger::logEvent("SOURCE_F0 target=0x%02X -> %s%d",
                                      c2, (idx >= 0) ? "ZM" : "OTHER(", (idx >= 0) ? (idx + 1) : 0);
            if (idx >= 0) {
                const uint8_t uIdx = (uint8_t)idx;
                deselectOtherUnits(uIdx, "radio wybralo inna wirtualna zmieniarke (F0)");
                VirtualUnit& u = s_units[uIdx];
                const bool wasSelected = u.selected;
                u.selected       = true;
                u.displayYielded = false;
                if (!wasSelected) {
                    u.shown.valid = false;
                    const Diagnostics::SystemError err = Diagnostics::getError();
                    if (err == Diagnostics::SystemError::EmptyDisc || err == Diagnostics::SystemError::FileErr) {
                        Diagnostics::clearError(err);
                    }
                }
                const MechState ms = CdChanger::mechState(uIdx);
                if (ms == MechState::Init || ms == MechState::Idle) {
                    Serial.printf(">> [0xF0] Radio wybralo ZM%u (0x%02X) -> start odtwarzania!\n",
                                  (unsigned)(uIdx + 1), c2);
                    CdChanger::handlePlayCommand(uIdx);
                }
            } else {
                for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
                    s_units[i].selected = false;
                    stopByRadio(i, "radio wybralo inne zrodlo (F0)");
                }
            }
        }
        return;
    }

    const int cmdUnit = findAppointedByAddr(rad);
    if (cmdUnit >= 0) {
        handleCommand((uint8_t)cmdUnit, f, now);
    }
}

// ---------------------------------------------------------------------------
// BUS_ON, szybka sciezka, zdrowie sesji, statystyki
// ---------------------------------------------------------------------------
void updateBusOn(unsigned long now)
{
    const bool raw = UnilinkBus::busOnRaw();
    if (raw != s_busRawLast) {
        s_busRawLast = raw;
        s_busEdgeMs  = now;
    }
    if (raw != s_busActive && (now - s_busEdgeMs) >= BUS_ON_DEBOUNCE_MS) {
        s_busActive = raw;
        if (raw) {
            s_busOffSinceMs     = 0;
            s_busOnSinceMs      = now;
            s_busOffStopped     = false;
            s_lastFrameMs       = now;
            s_lastAnyOwnPingMs  = now;
            s_lastPoll15Ms      = now;
            s_nextBreakMs       = now + 1500;
            s_radioAnnouncedOff = false;
            for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
                s_units[i].displayYielded = false;
                s_units[i].selected       = false;
                s_units[i].lastOwnPingMs  = now;
                CdChanger::wake(i);
            }
            Diagnostics::recordNote("BUSON");
            MultiTestLogger::logEvent("BUS_ON = 1");
            Serial.println("=== BUS_ON = 1 ===");
        } else {
            s_busOffSinceMs   = now;
            s_sessionAtBusOff = anyUnitAppointed() && anyUnitSelected();
            Diagnostics::recordNote("BUSOF");
            MultiTestLogger::logEvent("BUS_ON = 0 (sessionAtBusOff=%d)", s_sessionAtBusOff ? 1 : 0);
            for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
                VirtualUnit& u = s_units[i];
                u.selected = false;
                if (u.appointed) {
                    u.nvsAddr   = u.myAddr;
                    u.appointed = false;
                }
                u.slotKind          = SlotKind::None;
                u.slotCarriesScreen = false;
                u.slotIsStatusC0    = false;
            }
            UnilinkBus::abortTx();
            UnilinkBus::clearAllGrants();
            s_breakAwaitingPoll = false;
            Serial.println("=== BUS_ON = 0 (sesja zachowana) ===");
        }
    }
    if (!s_busActive && !s_busOffStopped && s_busOffSinceMs != 0 &&
        now - s_busOffSinceMs >= BUS_OFF_AUDIO_STOP_MS) {
        s_busOffStopped = true;
        if (s_sessionAtBusOff && !s_radioAnnouncedOff && millis() > CRASHLOG_GRACE_MS) {
            Serial.println(">> BUS_ON zniknal bez zapowiedzi wylaczenia radia (87 OFF)");
            Serial.captureCrashSnapshot("BUS_ON LOST (bez 87 OFF)");
        }
        for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
            s_units[i].selected    = false;
            CdChanger::sleep(i);
            s_units[i].txQueue.clear();
            s_units[i].shown.valid = false;
            resetCdTextCache(i);
        }
        audioStop();
        Serial.println("=== Radio wylaczone: stop audio ===");
    }
}

void updateFastPath()
{
    static bool    initialized = false;
    static bool    lastEnabled = false;
    static uint8_t lastPing[NUM_CHANGERS]   = {};
    static uint8_t lastStatus[NUM_CHANGERS] = {};
    static uint8_t lastMe[NUM_CHANGERS]     = {};

    if (!initialized) {
        initialized = true;
        for (uint8_t i = 0; i < NUM_CHANGERS; ++i) lastStatus[i] = 0xFF;
    }

    const bool enabled = s_busActive;
    if (enabled != lastEnabled) {
        lastEnabled = enabled;
        UnilinkBus::setFastPathEnabled(enabled);
    }
    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        const uint8_t ping   = pingAddrNow(i);
        const uint8_t status = UnilinkFrame::statusByte(CdChanger::mechState(i));
        const uint8_t me     = s_units[i].appointed ? (uint8_t)s_units[i].myAddr : 0;
        if (ping != lastPing[i] || status != lastStatus[i] || me != lastMe[i]) {
            lastPing[i]   = ping;
            lastStatus[i] = status;
            lastMe[i]     = me;
            UnilinkBus::setFastPathSlot(i, ping, status, me);
        }
    }
}

void serviceHealth(unsigned long now)
{
    if (!s_busActive) return;

    if (anyUnitSelected()) {
        if (!s_silentReported && s_lastFrameMs != 0 && now - s_lastFrameMs > RADIO_SILENT_MS) {
            s_silentReported = true;
            Serial.println(">> Radio milczy (BUS_ON=1, brak ramek)");
            if (millis() > CRASHLOG_GRACE_MS) Serial.captureCrashSnapshot("RADIO SILENT (BUS_ON=1)");
        }
    }

    // Sprawdz kazda przydzielona zmieniarke: czy radio przestalo ja pingowac?
    if (now - s_lastFrameMs < 1000) {
        for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
            VirtualUnit& u = s_units[i];
            if (u.appointed && (now - u.lastOwnPingMs) > RADIO_FORGOT_US_MS) {
                Serial.printf(">> Radio nie pinguje ZM%u (0x%02X) od %lus -> ponowne nasluchiwanie\n",
                              (unsigned)(i + 1), (uint8_t)u.myAddr, (now - u.lastOwnPingMs) / 1000);
                MultiTestLogger::logEvent("FORGOT ZM%u addr=0x%02X after %lus",
                                          (unsigned)(i + 1), (uint8_t)u.myAddr,
                                          (now - u.lastOwnPingMs) / 1000);
                const uint8_t old = u.myAddr;
                u.appointed       = false;
                u.selected        = false;
                u.myAddr          = ADDR_GROUP_CD;
                u.nvsAddr         = old;
                s_dualListenWaited = true;
                CdChanger::sleep(i);
                clearPendingTx(i);
                u.shown.valid     = false;
                resetCdTextCache(i);
            }
        }
    }
}

void serviceStats(unsigned long now)
{
    if (now - s_lastStatMs < 2000) return;
    s_lastStatMs = now;
    UnilinkBus::Stats bs;
    UnilinkBus::takeStats(bs);
    if (s_busActive || bs.frames) {
        const VirtualUnit& u0 = s_units[0];
        const VirtualUnit& u1 = s_units[NUM_CHANGERS > 1 ? 1 : 0];
        Serial.printf("[STAT] rx=%lu ping=%u p15=%u claim=%u grant=%u brk=%u/%u/%u late=%lu abort=%lu bad=%u glitch=%lu spike=%lu cut=%lu fix=%lu lost=%lu/%lu lat=%lu/%lu short=%lu ovf=%lu | ZM1:%s0x%02X%s st=%02X CD%u/%u %02u:%02u q=%u | ZM2:%s0x%02X%s st=%02X CD%u/%u %02u:%02u q=%u\n",
                      (unsigned long)bs.frames, s_stat.pings, s_stat.poll15, s_stat.claims, s_stat.grants,
                      s_stat.breaks, s_stat.breakNoPoll, s_stat.breakNoWave,
                      (unsigned long)bs.txLate, (unsigned long)bs.txAborted, s_stat.bad,
                      (unsigned long)bs.glitches, (unsigned long)bs.spikes, (unsigned long)bs.broken,
                      (unsigned long)bs.recovered, (unsigned long)bs.lostIsr, (unsigned long)bs.lostPin,
                      (unsigned long)bs.latMaxUs, (unsigned long)bs.latOver, (unsigned long)bs.shortBits,
                      (unsigned long)bs.overflow,
                      u0.appointed ? "" : "!", u0.appointed ? (uint8_t)u0.myAddr : u0.nvsAddr, u0.selected ? "*" : "",
                      UnilinkFrame::statusByte(CdChanger::mechState(0)),
                      CdChanger::disk(0), CdChanger::track(0), CdChanger::minutes(0), CdChanger::seconds(0),
                      (unsigned)u0.txQueue.size(),
                      u1.appointed ? "" : "!", u1.appointed ? (uint8_t)u1.myAddr : u1.nvsAddr, u1.selected ? "*" : "",
                      UnilinkFrame::statusByte(CdChanger::mechState(NUM_CHANGERS > 1 ? 1 : 0)),
                      CdChanger::disk(NUM_CHANGERS > 1 ? 1 : 0), CdChanger::track(NUM_CHANGERS > 1 ? 1 : 0),
                      CdChanger::minutes(NUM_CHANGERS > 1 ? 1 : 0), CdChanger::seconds(NUM_CHANGERS > 1 ? 1 : 0),
                      (unsigned)u1.txQueue.size());

        if (++s_statLogDiv >= 5) { // co 10 s podsumowanie do pliku testowego
            s_statLogDiv = 0;
            MultiTestLogger::logEvent("STAT rx=%lu ping=%u p15=%u clm=%u grt=%u brk=%u/%u bad=%u fix=%lu | ZM1=%s0x%02X%s(m%02X) ZM2=%s0x%02X%s(m%02X)",
                                      (unsigned long)bs.frames, s_stat.pings, s_stat.poll15, s_stat.claims, s_stat.grants,
                                      s_stat.breaks, s_stat.breakNoPoll, s_stat.bad, (unsigned long)bs.recovered,
                                      u0.appointed ? "" : "!", u0.appointed ? (uint8_t)u0.myAddr : u0.nvsAddr, u0.selected ? "*" : "", u0.claimMask,
                                      u1.appointed ? "" : "!", u1.appointed ? (uint8_t)u1.myAddr : u1.nvsAddr, u1.selected ? "*" : "", u1.claimMask);
        }
    }
    s_stat = ProtoStats{};
}

void busTask(void*)
{
    if (!UnilinkBus::begin(xTaskGetCurrentTaskHandle())) {
        Serial.println("[Unilink] BLAD: nie udalo sie uruchomic przerwania zegara!");
    } else {
        Serial.printf("[Unilink] Magistrala gotowa (%u zmieniarki), przerwanie zegara %s, PCNT %s\n",
                      (unsigned)NUM_CHANGERS,
                      UnilinkBus::isrInIram() ? "w IRAM" : "POZA IRAM (zapis flash zaklocza odbior!)",
                      UnilinkBus::pcntActive() ? "aktywny" : "NIEDOSTEPNY");
    }
    for (;;) {
        ulTaskNotifyTake(pdTRUE, 1);
        updateBusOn(millis());
        UnilinkBus::service();

        Frame f;
        for (int i = 0; i < 16 && UnilinkBus::popFrame(f); ++i) {
            handleFrame(f, millis());
        }
        unsigned long now = millis();
        trackGrants(now);

        for (uint8_t u = 0; u < NUM_CHANGERS; ++u) {
            VirtualUnit& vu = s_units[u];
            CdChanger::serviceMediaMount(u, vu.appointed, vu.selected);
            CdChanger::update(u, now, vu.appointed, vu.selected);
            const uint8_t dBeforeAuto = CdChanger::disk(u);
            const uint8_t tBeforeAuto = CdChanger::track(u);
            CdChanger::serviceAutoAdvance(u);
            if (CdChanger::disk(u) != dBeforeAuto) {
                onTrackNavigated(u, now);
                onDiscChanged(u, CdChanger::disk(u));
            } else if (CdChanger::track(u) != tBeforeAuto) {
                onTrackNavigated(u, now);
            }
            CdChanger::serviceSeekRepeat(u, now);
            serviceCdText(u, now);
        }

        updateFastPath();
        scheduleTx(millis());
        now = millis();
        serviceSlowEdges(now);
        serviceHealth(now);
        serviceStats(now);
    }
}

void writeAddresses()
{
    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        VirtualUnit& u = s_units[i];
        if (!u.appointed) continue;
        const uint8_t addr = u.myAddr;
        const uint8_t mask = u.claimMask;
        if (u.savedAlloc && addr == u.savedAddr && mask == u.savedMask) continue;

        char kAddr[12], kAlloc[12], kMask[12];
        makeAddrNvsKeys(i, kAddr, sizeof(kAddr), kAlloc, sizeof(kAlloc), kMask, sizeof(kMask));
        Diagnostics::recordNote("FLASH");
        s_prefs.putUChar(kAddr, addr);
        s_prefs.putBool(kAlloc, true);
        s_prefs.putUChar(kMask, mask);
        Diagnostics::recordNote("FLEND");
        u.savedAddr  = addr;
        u.savedMask  = mask;
        u.savedAlloc = true;
        Serial.printf("[NVS] ZM%u zapisano adres 0x%02X (maska 0x%02X)\n",
                      (unsigned)(i + 1), addr, mask);
        MultiTestLogger::logEvent("NVS_SAVE ZM%u addr=0x%02X mask=0x%02X",
                                  (unsigned)(i + 1), addr, mask);
    }
}

} // namespace

// =============================================================================
// Publiczne API
// =============================================================================
void begin()
{
    s_prefs.begin(PREFS_NAMESPACE, false);
    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        VirtualUnit& u = s_units[i];
        u.appointed         = false;
        u.appointConfirmed  = false;
        u.myAddr            = ADDR_GROUP_CD;
        u.nvsAddr           = 0;
        u.claimMask         = defaultClaimMask(i);
        u.rawAppointCmd2    = 0;
        u.selected          = false;
        u.displayYielded    = false;
        u.shown             = { 0, 0, 0xFF, 0xFF, 0xFF, 0, false };
        u.slotKind          = SlotKind::None;
        u.slotKey           = { 0, 0, 0xFF, 0xFF, 0xFF, 0, false };
        u.textSentError     = (Diagnostics::SystemError)255;

        char kAddr[12], kAlloc[12], kMask[12];
        makeAddrNvsKeys(i, kAddr, sizeof(kAddr), kAlloc, sizeof(kAlloc), kMask, sizeof(kMask));
        u.savedAddr  = s_prefs.getUChar(kAddr, ADDR_GROUP_CD);
        u.savedAlloc = s_prefs.getBool(kAlloc, false);
        u.savedMask  = s_prefs.getUChar(kMask, defaultClaimMask(i));
        if (u.savedMask != 0 && u.savedMask <= 0x0F) {
            u.claimMask = u.savedMask;
        }
        if (u.savedAlloc && (u.savedAddr & 0xF0) == ADDR_GROUP_CD && u.savedAddr != ADDR_GROUP_CD) {
            // Ochrona przed duplikatem adresu w NVS miedzy jednostkami
            bool dup = false;
            for (uint8_t j = 0; j < i; ++j) {
                if (s_units[j].nvsAddr == u.savedAddr) dup = true;
            }
            if (!dup) {
                u.nvsAddr = u.savedAddr;
                Serial.printf("[Unilink] ZM%u adres z NVS: 0x%02X (maska 0x%02X)\n",
                              (unsigned)(i + 1), u.nvsAddr, u.claimMask);
                MultiTestLogger::logEvent("NVS_LOAD ZM%u addr=0x%02X mask=0x%02X",
                                          (unsigned)(i + 1), u.nvsAddr, u.claimMask);
            }
        } else {
            MultiTestLogger::logEvent("NVS_LOAD ZM%u brak zapisanego adresu", (unsigned)(i + 1));
        }
    }
    xTaskCreatePinnedToCore(busTask, "unilink", UNILINK_TASK_STACK, nullptr,
                            UNILINK_TASK_PRIORITY, &s_task, UNILINK_TASK_CORE);
}

bool isAllocated()
{
    return anyUnitAppointed();
}

bool isAllocated(uint8_t unit)
{
    return (unit < NUM_CHANGERS) ? s_units[unit].appointed : false;
}

bool isSelected()
{
    return anyUnitSelected();
}

bool isSelected(uint8_t unit)
{
    return (unit < NUM_CHANGERS) ? s_units[unit].selected : false;
}

bool busActive() { return s_busActive; }

void enqueue(uint8_t unit, uint8_t priority, const uint8_t* bytes, int len)
{
    enqueueFrame(unit, priority, bytes, len);
}

void enqueueModeIconsHelper(uint8_t unit, uint8_t repeatMode, bool shuffle, bool intro)
{
    uint8_t d[UnilinkFrame::ICON_DATA_LEN];
    UnilinkFrame::encodeIconData(repeatMode, shuffle, intro, d);
    enqueueMiddle(unit, 0x70, 0x94, 0x00, d, Tx::PRIO_MAGAZINE);
}

bool flashWriteWindow()
{
    if (!s_busActive) return true;
    if (!anyUnitAppointed()) return false;
    const unsigned long now = millis();
    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        if (s_units[i].appointed && (now - s_units[i].appointMs) < FLASH_AFTER_APPOINT_MS) {
            return false;
        }
    }
    if (UnilinkBus::isTransmitting()) return false;
    const unsigned long sincePing = now - s_lastAnyOwnPingMs;
    return sincePing >= FLASH_WINDOW_AFTER_PING_MIN_MS && sincePing <= FLASH_WINDOW_AFTER_PING_MAX_MS;
}

void servicePersist(bool flashWriteAllowed)
{
    if (!flashWriteAllowed || !s_persistAddrPending) return;
    s_persistAddrPending = false;
    writeAddresses();
}

void persistNow()
{
    if (!s_persistAddrPending) return;
    s_persistAddrPending = false;
    writeAddresses();
}

} // namespace UnilinkProtocol
