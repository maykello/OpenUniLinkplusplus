// =============================================================================
// UnilinkProtocol.cpp — sesja zmieniarki CD na magistrali Sony Unilink (OE)
// =============================================================================
// Pozostałe części modułu:
//   * UnilinkFramesTx.cpp    — budowanie ramek statusu, ekranu, magazynka
//   * UnilinkDisplayText.cpp — CD-Text (0xD2/0xDA/0xD7, 0xC9/0xD9) i OBD
//   * UnilinkScheduler.cpp   — kolejka TX, slot grantu, arbitraż Slave Break
// =============================================================================
#include "UnilinkProtocolInternal.h"
#include "AudioPlayer.h"
#include "CdChanger.h"
#include "Config.h"
#include "Diagnostics.h"
#include "Magazine.h"
#include "UnilinkBus.h"
#include "UnilinkFrame.h"
#include <Preferences.h>

namespace UnilinkProtocol {

namespace detail {

// --- Współdzielony stan sesji i nadawania ---
volatile bool    s_appointed      = false;
volatile uint8_t s_myAddr         = ADDR_GROUP_CD;
uint8_t          s_claimMask      = CLAIM_MASK_DEFAULT;
bool             s_selected       = false;   // radio wybralo nas jako zrodlo
bool             s_displayYielded = false;   // inne urzadzenie przejelo 0x70
volatile bool    s_busActive      = false;

Tx::TxQueue   s_txQueue;
DisplayKey    s_shown             = { 0, 0, 0xFF, 0xFF, 0xFF, 0, false };
SlotKind      s_slotKind          = SlotKind::None;
DisplayKey    s_slotKey           = { 0, 0, 0xFF, 0xFF, 0xFF, 0, false };
bool          s_slotCarriesScreen = false;
bool          s_slotIsStatusC0    = false;
uint32_t      s_slotClaimBase     = 0;
uint32_t      s_grantsSeen        = 0;
uint32_t      s_claimsSeen        = 0;
unsigned long s_lastClaimMs       = 0;
unsigned long s_lastTimeFrameMs   = 0;
bool          s_justEndedSeek     = false;
unsigned long s_lastPoll15Ms      = 0;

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

// true tylko po prawdziwym appoint (3X 10 02 YY) w biezacej sesji radia. Adres
// przejety z NVS na podstawie pingu jest domniemany — ANYONE go uniewaznia.
bool          s_appointConfirmed = false;
// Adres z poprzedniej sesji (NVS). Dopoki radio nie przydzieli adresu, odpowiadamy
// na ping pod nim — radio po wlaczeniu czesto pinguje znana zmieniarke zamiast
// robic discovery od nowa.
uint8_t       s_nvsAddr          = 0;
bool          s_dualListenWaited = false;
unsigned long s_appointMs        = 0;
unsigned long s_anyoneAnsweredMs = 0;
unsigned long s_magicSentMs      = 0;
uint8_t       s_magicStreak      = 0;

volatile bool s_persistAddrPending = false;
uint8_t       s_savedAddr  = 0;
uint8_t       s_savedMask  = 0;
bool          s_savedAlloc = false;

// BUS_ON po filtracji
bool          s_busRawLast        = false;
unsigned long s_busEdgeMs         = 0;
unsigned long s_busOffSinceMs     = 0;
unsigned long s_busOnSinceMs      = 0;
bool          s_busOffStopped     = false;
bool          s_radioAnnouncedOff = false;
bool          s_sessionAtBusOff   = false;

// Aktywnosc radia i statystyki
unsigned long          s_lastFrameMs    = 0;
volatile unsigned long s_lastOwnPingMs  = 0;
bool                   s_silentReported = false;
unsigned long          s_lastStatMs     = 0;

// ---------------------------------------------------------------------------
// Sesja: przydzial adresu, reset magistrali, dolaczanie
// ---------------------------------------------------------------------------
void adoptAddress(uint8_t addr, uint8_t appointCmd2, unsigned long now, const char* how)
{
    s_appointed        = true;
    s_appointConfirmed = false;
    s_myAddr           = addr;
    s_nvsAddr          = 0;
    s_dualListenWaited = false;
    s_magicStreak      = 0;
    s_appointMs        = now;
    s_lastOwnPingMs    = now;
    s_displayYielded   = false;
    if ((appointCmd2 & 0x0F) != 0) s_claimMask = (uint8_t)(appointCmd2 & 0x0F);
    clearPendingTx();
    s_shown.valid = false;
    resetCdTextCache();
    CdChanger::resetToAllocated();
    enqueueChangerRegistration();
    s_persistAddrPending = true;
    Serial.printf(">> Adres 0x%02X (%s), maska 0x%02X -> zakolejkowano rejestracje 0x30\n",
                  addr, how, s_claimMask);
}

void onBusReset(unsigned long now)
{
    const bool wasAppointed = s_appointed;
    s_appointed        = false;
    s_appointConfirmed = false;
    s_myAddr           = ADDR_GROUP_CD;
    s_nvsAddr          = 0;
    s_dualListenWaited = false;
    s_displayYielded   = false;
    s_lastPoll15Ms     = now;
    s_nextBreakMs      = now + 1500;
    clearPendingTx();
    s_shown.valid = false;
    resetCdTextCache();
    Diagnostics::recordNote("RESET");
    if (wasAppointed) {
        Serial.println(">> Radio: reset magistrali (18 10 01 00) — ponowne discovery");
        if (millis() > CRASHLOG_GRACE_MS && (now - s_busOnSinceMs) > CRASHLOG_BUS_ON_GRACE_MS) {
            Serial.captureCrashSnapshot("RADIO BUS RESET 18 10 01 00");
        }
    } else {
        Serial.println(">> Radio: reset magistrali — discovery");
    }
}

void maybeSendMagic(const Frame& f, unsigned long now)
{
    if (s_nvsAddr != 0 && !s_dualListenWaited) {
        s_dualListenWaited = true;
        return;
    }
    if (now - s_magicSentMs < MAGIC_MIN_INTERVAL_MS) return;
    if (s_magicStreak >= MAGIC_MAX_ATTEMPTS && now - s_magicSentMs < MAGIC_BACKOFF_MS) return;
    if (s_magicStreak >= MAGIC_MAX_ATTEMPTS) s_magicStreak = 0;

    static const uint8_t magic[6] = { 0x10, 0x18, 0x04, 0x00, 0x2C, 0x00 };
    if (UnilinkBus::respond(f, magic, sizeof(magic))) {
        s_magicSentMs = now;
        s_magicStreak++;
        s_nvsAddr = 0;
        Diagnostics::recordFrame("TX", magic, sizeof(magic));
        Serial.printf(">> 01 11 bez przydzialu: zglaszam sie (10 18 04 00), proba %u\n", s_magicStreak);
    }
}

void stopByRadio(const char* why)
{
    const MechState ms = CdChanger::mechState();
    if (ms == MechState::Init || ms == MechState::Idle) return;
    Serial.printf(">> Radio: stop odtwarzania (%s)\n", why);
    CdChanger::sleep();
    clearPendingTx();
}

// ---------------------------------------------------------------------------
// Komendy od radia
// ---------------------------------------------------------------------------
void handleRequest84(const Frame& f)
{
    const uint8_t c2 = f.data[3];
    if (c2 == 0xD9) {
        enqueueTextField8(false, f.data[5]);
    } else if (c2 == 0xD7) {
        const uint8_t d4 = (f.len >= 11) ? f.data[8] : 0x01;
        if (d4 == 0x00) {
            enqueueDiscTextBlock(discFromRequest(f));
        } else {
            if (s_textFlagState >= 2) {
                enqueueTextEnd();
            } else {
                enqueueTrackTextBlock(true, true);
            }
        }
    } else if (c2 == 0xD2) {
        enqueueTrackTextBlock(false, true);
    } else if (c2 == 0xDA || c2 == 0xDD) {
        enqueueDiscTextBlock(discFromRequest(f));
    } else if (c2 == 0x95) {
        enqueueMagazineMap();
    } else if (c2 == 0x97) {
        enqueueDiscInfo(discFromRequest(f));
    }
}

void handleDirectSelect(const Frame& f)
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
                           ((Magazine::presenceMap() >> (disc - 1)) & 1);
    uint8_t maxTrack = audioGetTrackCount(disc);
    if (maxTrack == 0) maxTrack = MAX_TRACKS;
    if (discValid && track >= 1 && track <= maxTrack) {
        CdChanger::selectDiscTrack(disc, track);
        onTrackNavigated(millis());
        onDiscChanged(disc);
        serviceCdText(millis());
        Serial.printf(">> 0xB0: CD%u TR%u\n", disc, track);
    } else {
        Serial.printf(">> 0xB0 odrzucone: CD%u TR%u (max %u)\n", disc, track, maxTrack);
    }
}

void handleCommand(const Frame& f, unsigned long now)
{
    const uint8_t c1 = f.data[2];
    // Zapytania o tekst/magazynek (84 xx, np. od procesora ekranu 0x71) przychodza
    // tez, gdy radio gra z innego zrodla — nie oznaczaja wyboru zmieniarki.
    if (c1 != 0x84) {
        s_selected = true;
        if (s_displayYielded) {
            s_displayYielded = false;
            s_shown.valid    = false;
        }
    }
    switch (c1) {
        case 0x20:
            CdChanger::handlePlayCommand();
            onTrackNavigated(now);
            onDiscChanged(CdChanger::disk());
            break;
        case 0x24: CdChanger::seek(+SEEK_STEP_SEC); break;
        case 0x25: CdChanger::seek(-SEEK_STEP_SEC); break;
        case 0x26: {
            const uint8_t oldDisc = CdChanger::disk();
            CdChanger::nextTrack();
            onTrackNavigated(now);
            if (CdChanger::disk() != oldDisc) {
                onDiscChanged(CdChanger::disk());
            }
            serviceCdText(now);
            break;
        }
        case 0x27: {
            const uint8_t oldDisc = CdChanger::disk();
            CdChanger::prevTrack();
            onTrackNavigated(now);
            if (CdChanger::disk() != oldDisc) {
                onDiscChanged(CdChanger::disk());
            }
            serviceCdText(now);
            break;
        }
        case 0x28:
            CdChanger::nextDisc();
            onTrackNavigated(now);
            onDiscChanged(CdChanger::disk());
            serviceCdText(now);
            break;
        case 0x29:
            CdChanger::prevDisc();
            onTrackNavigated(now);
            onDiscChanged(CdChanger::disk());
            serviceCdText(now);
            break;
        case 0x34: CdChanger::toggleRepeat();  break;
        case 0x35: CdChanger::toggleShuffle(); break;
        case 0x36: CdChanger::toggleIntro();   break;
        case 0x84: handleRequest84(f); break;
        case 0xB0: handleDirectSelect(f); break;
        default: break;
    }
}

// ---------------------------------------------------------------------------
// Odbiór ramek z magistrali
// ---------------------------------------------------------------------------
uint8_t pingAddrNow()
{
    if (s_appointed) return s_myAddr;
    return s_nvsAddr;
}

void recordEdges(const Frame& f)
{
    if (!UnilinkBus::pcntActive()) return;
    const uint8_t e[6] = { f.pcntEdges, f.isrEdges, f.glitchEdges, f.spikeEdges, f.maxLatUs, f.minGapUs };
    Diagnostics::recordFrame("EDGE", e, sizeof(e));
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
        recordEdges(f);
        s_stat.bad++;
        return;
    }
    if (UnilinkFrame::validate(f.data, f.len) != UnilinkFrame::ValidateResult::Ok) {
        Diagnostics::recordFrame("BAD", f.data, f.len);
        s_stat.bad++;
        return;
    }
    s_lastFrameMs    = now;
    s_silentReported = false;
    Diagnostics::recordFrame(f.recovered ? "FIX" : "RX", f.data, f.len);
    if (f.recovered) recordEdges(f);
    if (f.replyLen) Diagnostics::recordFrame("TX", f.reply, f.replyLen);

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
    if (fromHost && rad != s_myAddr && rad != ADDR_BROADCAST) {
        s_suppressBreakUntilMs = now + FOREIGN_POLL_GUARD_MS;
    }
    if (rad == ADDR_DISPLAY && tad != s_myAddr) {
        s_suppressBreakUntilMs = now + FOREIGN_POLL_GUARD_MS;
    }

    // Radio wlaczone na zrodle CD adresuje zapamietana zmieniarke bez discovery.
    if (!s_appointed && s_nvsAddr != 0 && (fromHost || tad == 0x11) &&
        (rad == s_nvsAddr || (rad == ADDR_BROADCAST && c1 == 0xF0 && c2 == s_nvsAddr))) {
        adoptAddress(s_nvsAddr, 0x00, now, "radio pamieta adres z poprzedniej sesji");
    }

    // --- Ping 01 12 (odpowiada przerwanie) ---
    if (c1 == 0x01 && c2 == 0x12 && fromHost) {
        const uint8_t pa = pingAddrNow();
        if (pa == 0 || rad != pa) return;
        if (!f.replyLen) {
            uint8_t r[6] = { tad, rad, 0x00, UnilinkFrame::statusByte(CdChanger::mechState()), 0, 0 };
            r[4] = UnilinkFrame::parity1(r[0], r[1], r[2], r[3]);
            if (UnilinkBus::respond(f, r, sizeof(r))) Diagnostics::recordFrame("TX", r, sizeof(r));
        }
        s_stat.pings++;
        s_lastOwnPingMs = now;
        if (fromHost) CdChanger::noteFirstPing();
        CdChanger::notePolled();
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
    if (s_appointed && rad == s_myAddr && fromHost && c1 == 0x01 && c2 == 0x13) {
        if (!f.replyLen) {
            uint8_t fr[16];
            DisplayKey key;
            const int n = buildDisplayFrame(fr, key);
            if (UnilinkBus::respond(f, fr, n)) {
                Diagnostics::recordFrame("TX", fr, n);
                s_shown = key;
                if (s_shown.seconds != 0xFF) s_lastTimeFrameMs = now;
            }
        }
        s_stat.grants++;
        CdChanger::notePolled();
        return;
    }

    // --- ANYONE? 18 10 01 02 ---
    if (rad == ADDR_BROADCAST && fromMaster && c1 == 0x01 && c2 == 0x02) {
        if (s_appointed && (!s_appointConfirmed || (now - s_appointMs) > 2000)) {
            s_nvsAddr   = s_myAddr;
            s_appointed = false;
            s_selected  = false;
        }
        if (s_appointed) return;
        uint8_t info[11];
        buildDeviceInfo(ADDR_GROUP_CD, info);
        if (UnilinkBus::respond(f, info, sizeof(info))) {
            s_anyoneAnsweredMs = now;
            Diagnostics::recordFrame("TX", info, sizeof(info));
            Serial.println(">> ANYONE?: zglaszam zmieniarke (10 30 8C)");
        }
        return;
    }

    // --- Appoint 3X 10 02 YY ---
    if (fromMaster && c1 == 0x02 && (rad & 0xF0) == ADDR_GROUP_CD) {
        const bool forUs = (!s_appointed && (now - s_anyoneAnsweredMs) < APPOINT_AFTER_ANYONE_MS) ||
                           (!s_appointed && s_nvsAddr != 0 && rad == s_nvsAddr) ||
                           (s_appointed && rad == s_myAddr);
        if (!forUs) return;
        uint8_t info[11];
        buildDeviceInfo(rad, info);
        if (UnilinkBus::respond(f, info, sizeof(info))) {
            Diagnostics::recordFrame("TX", info, sizeof(info));
        }
        adoptAddress(rad, c2, now, "appoint");
        s_appointConfirmed = true;
        return;
    }

    // --- 18 10 01 11: czy jest nieprzydzielona zmieniarka? ---
    if (rad == ADDR_BROADCAST && fromMaster && c1 == 0x01 && c2 == 0x11) {
        if (!s_appointed) maybeSendMagic(f, now);
        return;
    }

    if (!s_appointed) return;

    // --- Arbitraz ekranu 0x70 ---
    if (rad == ADDR_DISPLAY) {
        if (tad != s_myAddr) {
            s_suppressBreakUntilMs = now + FOREIGN_POLL_GUARD_MS;
            return;
        }
    }

    // --- Rozglaszane informacje radia ---
    if (rad == ADDR_BROADCAST) {
        if (fromMaster && c1 == 0x08 && c2 == 0x00) {
            if (CdChanger::isSeeking()) {
                s_justEndedSeek = true;
            }
            CdChanger::stopSeekScan();   // puszczenie klawisza FF/REW
        } else if (c1 == 0x87 && (tad == ADDR_MASTER || tad == 0x11)) {
            if ((c2 & 0x03) != 0x03) {
                Serial.printf(">> Radio wylaczone (87 %02X)\n", c2);
                s_radioAnnouncedOff = true;
                s_selected = false;
                stopByRadio("radio wylaczone");
            } else {
                Serial.printf(">> Radio wlaczone (87 %02X)\n", c2);
                s_radioAnnouncedOff = false;
                CdChanger::wake();
            }
        } else if (fromMaster && c1 == 0xF0) {
            if (c2 == s_myAddr) {
                const bool wasSelected = s_selected;
                s_selected       = true;
                s_displayYielded = false;
                if (!wasSelected) s_shown.valid = false;
                const MechState ms = CdChanger::mechState();
                if (ms == MechState::Init || ms == MechState::Idle) {
                    Serial.println(">> [0xF0] Radio wybralo zmieniarke -> start odtwarzania!");
                    CdChanger::handlePlayCommand();
                }
            } else {
                s_selected = false;
                stopByRadio("radio wybralo inne zrodlo (F0)");
            }
        }
        return;
    }

    if (rad == s_myAddr) handleCommand(f, now);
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
            s_displayYielded    = false;
            s_selected          = false;
            s_lastFrameMs       = now;
            s_lastOwnPingMs     = now;
            s_lastPoll15Ms      = now;
            s_nextBreakMs       = now + 1500;
            s_radioAnnouncedOff = false;
            CdChanger::wake();
            Diagnostics::recordNote("BUSON");
            Serial.println("=== BUS_ON = 1 ===");
        } else {
            s_busOffSinceMs   = now;
            s_sessionAtBusOff = s_appointed && s_selected;
            s_selected        = false;
            Diagnostics::recordNote("BUSOF");
            if (s_appointed) {
                s_nvsAddr   = s_myAddr;
                s_appointed = false;
            }
            UnilinkBus::abortTx();
            UnilinkBus::clearGrant();
            s_slotKind          = SlotKind::None;
            s_slotCarriesScreen = false;
            s_slotIsStatusC0    = false;
            s_breakAwaitingPoll = false;
            Serial.println("=== BUS_ON = 0 (sesja zachowana) ===");
        }
    }
    if (!s_busActive && !s_busOffStopped && s_busOffSinceMs != 0 &&
        now - s_busOffSinceMs >= BUS_OFF_AUDIO_STOP_MS) {
        s_busOffStopped = true;
        s_selected      = false;
        if (s_sessionAtBusOff && !s_radioAnnouncedOff && millis() > CRASHLOG_GRACE_MS) {
            Serial.println(">> BUS_ON zniknal bez zapowiedzi wylaczenia radia (87 OFF)");
            Serial.captureCrashSnapshot("BUS_ON LOST (bez 87 OFF)");
        }
        CdChanger::sleep();
        s_txQueue.clear();
        s_shown.valid = false;
        resetCdTextCache();
        Serial.println("=== Radio wylaczone: stop audio ===");
    }
}

void updateFastPath()
{
    static bool    lastEnabled = false;
    static uint8_t lastPing = 0, lastStatus = 0xFF, lastMe = 0;
    const bool    enabled = s_busActive;
    const uint8_t ping    = pingAddrNow();
    const uint8_t status  = UnilinkFrame::statusByte(CdChanger::mechState());
    const uint8_t me      = s_appointed ? (uint8_t)s_myAddr : 0;
    if (enabled != lastEnabled || ping != lastPing || status != lastStatus || me != lastMe) {
        lastEnabled = enabled;
        lastPing    = ping;
        lastStatus  = status;
        lastMe      = me;
        UnilinkBus::setFastPath(enabled, ping, status, me);
    }
}

void serviceHealth(unsigned long now)
{
    if (!s_busActive || !s_selected) return;
    if (!s_silentReported && s_lastFrameMs != 0 && now - s_lastFrameMs > RADIO_SILENT_MS) {
        s_silentReported = true;
        Serial.println(">> Radio milczy (BUS_ON=1, brak ramek)");
        if (millis() > CRASHLOG_GRACE_MS) Serial.captureCrashSnapshot("RADIO SILENT (BUS_ON=1)");
    }
    if (s_appointed && now - s_lastOwnPingMs > RADIO_FORGOT_US_MS && now - s_lastFrameMs < 1000) {
        Serial.printf(">> Radio nie pinguje 0x%02X od %lus (ruch na magistrali) -> ponowne nasluchiwanie\n",
                      (uint8_t)s_myAddr, (now - s_lastOwnPingMs) / 1000);
        const uint8_t old = s_myAddr;
        s_appointed        = false;
        s_selected         = false;
        s_myAddr           = ADDR_GROUP_CD;
        s_nvsAddr          = old;
        s_dualListenWaited = true;
        CdChanger::sleep();
        clearPendingTx();
        s_shown.valid      = false;
        resetCdTextCache();
    }
}

void serviceStats(unsigned long now)
{
    if (now - s_lastStatMs < 2000) return;
    s_lastStatMs = now;
    UnilinkBus::Stats bs;
    UnilinkBus::takeStats(bs);
    if (s_busActive || bs.frames) {
        Serial.printf("[STAT] rx=%lu ping=%u p15=%u claim=%u grant=%u brk=%u/%u/%u late=%lu abort=%lu bad=%u glitch=%lu spike=%lu cut=%lu fix=%lu lost=%lu/%lu lat=%lu/%lu short=%lu ovf=%lu | %s0x%02X st=0x%02X CD%u TR%u %02u:%02u q=%u\n",
                      (unsigned long)bs.frames, s_stat.pings, s_stat.poll15, s_stat.claims, s_stat.grants,
                      s_stat.breaks, s_stat.breakNoPoll, s_stat.breakNoWave,
                      (unsigned long)bs.txLate, (unsigned long)bs.txAborted, s_stat.bad,
                      (unsigned long)bs.glitches, (unsigned long)bs.spikes, (unsigned long)bs.broken,
                      (unsigned long)bs.recovered, (unsigned long)bs.lostIsr, (unsigned long)bs.lostPin,
                      (unsigned long)bs.latMaxUs, (unsigned long)bs.latOver, (unsigned long)bs.shortBits,
                      (unsigned long)bs.overflow,
                      s_appointed ? "" : "!", s_appointed ? (uint8_t)s_myAddr : s_nvsAddr,
                      UnilinkFrame::statusByte(CdChanger::mechState()),
                      CdChanger::disk(), CdChanger::track(), CdChanger::minutes(), CdChanger::seconds(),
                      (unsigned)s_txQueue.size());
    }
    s_stat = ProtoStats{};
}

void busTask(void*)
{
    if (!UnilinkBus::begin(xTaskGetCurrentTaskHandle())) {
        Serial.println("[Unilink] BLAD: nie udalo sie uruchomic przerwania zegara!");
    } else {
        Serial.printf("[Unilink] Magistrala gotowa, przerwanie zegara %s, PCNT %s\n",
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

        CdChanger::serviceMediaMount();
        CdChanger::update(now, s_appointed, s_selected);
        const uint8_t dBeforeAuto = CdChanger::disk();
        const uint8_t tBeforeAuto = CdChanger::track();
        CdChanger::serviceAutoAdvance();
        if (CdChanger::disk() != dBeforeAuto) {
            onTrackNavigated(now);
            onDiscChanged(CdChanger::disk());
        } else if (CdChanger::track() != tBeforeAuto) {
            onTrackNavigated(now);
        }
        CdChanger::serviceSeekRepeat(now);
        serviceCdText(now);

        updateFastPath();
        scheduleTx(millis());
        now = millis();
        serviceSlowEdges(now);
        serviceHealth(now);
        serviceStats(now);
    }
}

void writeAddress()
{
    const uint8_t addr = s_myAddr;
    const uint8_t mask = s_claimMask;
    if (!s_appointed) return;
    if (s_savedAlloc && addr == s_savedAddr && mask == s_savedMask) return;
    Diagnostics::recordNote("FLASH");
    s_prefs.putUChar("myAddr", addr);
    s_prefs.putBool("allocated", true);
    s_prefs.putUChar("claimMask", mask);
    Diagnostics::recordNote("FLEND");
    s_savedAddr  = addr;
    s_savedMask  = mask;
    s_savedAlloc = true;
    Serial.printf("[NVS] Zapisano adres 0x%02X (maska 0x%02X)\n", addr, mask);
}

} // namespace

// =============================================================================
// Publiczne API
// =============================================================================
void begin()
{
    s_prefs.begin(PREFS_NAMESPACE, false);
    s_savedAddr  = s_prefs.getUChar("myAddr", ADDR_GROUP_CD);
    s_savedAlloc = s_prefs.getBool("allocated", false);
    s_savedMask  = s_prefs.getUChar("claimMask", CLAIM_MASK_DEFAULT);
    if (s_savedMask != 0 && s_savedMask <= 0x0F) s_claimMask = s_savedMask;
    if (s_savedAlloc && (s_savedAddr & 0xF0) == ADDR_GROUP_CD && s_savedAddr != ADDR_GROUP_CD) {
        s_nvsAddr = s_savedAddr;
        Serial.printf("[Unilink] Adres z poprzedniej sesji: 0x%02X (odpowiadam na ping, czekam na discovery)\n", s_nvsAddr);
    }
    xTaskCreatePinnedToCore(busTask, "unilink", UNILINK_TASK_STACK, nullptr,
                            UNILINK_TASK_PRIORITY, &s_task, UNILINK_TASK_CORE);
}

bool isAllocated() { return s_appointed; }
bool isSelected()  { return s_selected; }
bool busActive()   { return s_busActive; }

void enqueue(uint8_t priority, const uint8_t* bytes, int len)
{
    enqueueFrame(priority, bytes, len);
}

// 0x94 — ikony trybow (Repeat/Shuffle/Intro).
void enqueueModeIconsHelper(uint8_t repeatMode, bool shuffle, bool intro)
{
    uint8_t d[UnilinkFrame::ICON_DATA_LEN];
    UnilinkFrame::encodeIconData(repeatMode, shuffle, intro, d);
    enqueueMiddle(0x70, 0x94, 0x00, d, Tx::PRIO_MAGAZINE);
}

bool flashWriteWindow()
{
    if (!s_busActive) return true;
    if (!s_appointed) return false;
    const unsigned long now = millis();
    if (now - s_appointMs < FLASH_AFTER_APPOINT_MS) return false;
    if (UnilinkBus::isTransmitting()) return false;
    const unsigned long sincePing = now - s_lastOwnPingMs;
    return sincePing >= FLASH_WINDOW_AFTER_PING_MIN_MS && sincePing <= FLASH_WINDOW_AFTER_PING_MAX_MS;
}

void servicePersist(bool flashWriteAllowed)
{
    if (!flashWriteAllowed || !s_persistAddrPending) return;
    s_persistAddrPending = false;
    writeAddress();
}

void persistNow()
{
    if (!s_persistAddrPending) return;
    s_persistAddrPending = false;
    writeAddress();
}

} // namespace UnilinkProtocol
