// =============================================================================
// UnilinkScheduler.cpp — planowanie nadawania (kolejki TX, granty, Slave Break)
// =============================================================================
#include "UnilinkProtocolInternal.h"
#include "Config.h"
#include "Diagnostics.h"
#include "MultiTestLogger.h"

namespace UnilinkProtocol {
namespace detail {

namespace {

void loadNextSlot(uint8_t unit, unsigned long now)
{
    VirtualUnit& u = s_units[unit];
    const bool cdTextAllowed = u.selected &&
                               (CdChanger::mechState(unit) == MechState::Playing) &&
                               !CdChanger::isSeeking(unit) && !u.displayYielded &&
                               u.shown.valid && (u.shown.status == 0x00) && (u.shown.seconds != 0xFF);

    // 1. Pilne ramki protokolowe (rejestracja 0x70, status 0x9C, DiscID 0xC5/0xD5,
    //    magazynek 0x95/0x97) maja pierwszenstwo przed wszystkim — dzialaja tez dla
    //    nieaktywnej zmieniarki (np. rejestracja po appoint lub odpowiedz na 84 95/97).
    if (!u.txQueue.isEmpty()) {
        const int prio = u.txQueue.peekPriority();
        if (prio < Tx::PRIO_CD_TEXT) {
            Tx::TxItem item;
            if (u.txQueue.dequeue(item)) {
                if (item.len == 16 && item.bytes[2] == 0xC0) {
                    const DisplayKey qk = keyFromC0(item.bytes);
                    const DisplayKey nk = keyNow(unit);
                    if (qk.disc != nk.disc || qk.track != nk.track || qk.status != nk.status) {
                        loadNextSlot(unit, now);
                        return;
                    }
                }
                u.slotClaimBase = UnilinkBus::claimsSent(unit);
                UnilinkBus::loadGrant(unit, item.bytes, item.len, u.claimMask);
                u.slotKind          = SlotKind::Queued;
                u.slotCarriesScreen = (item.len == 16 && item.bytes[2] == 0xC0);
                u.slotIsStatusC0    = u.slotCarriesScreen;
                if (u.slotCarriesScreen) u.slotKey = keyFromC0(item.bytes);
                return;
            }
        }
    }

    // 2. Ramka ekranu (0xC0 lub 1 Hz tick 0x90) ma pierwszenstwo przed CD-TEXTem.
    if (needDisplayFrame(unit, now)) {
        loadDisplaySlot(unit, now);
        return;
    }

    // 3. W oknie miedzy sekundami wysylamy oczekujace segmenty CD-TEXT (D2/DA/D7).
    if (!u.txQueue.isEmpty() && cdTextAllowed) {
        Tx::TxItem item;
        if (u.txQueue.dequeue(item)) {
            u.slotClaimBase     = UnilinkBus::claimsSent(unit);
            UnilinkBus::loadGrant(unit, item.bytes, item.len, u.claimMask);
            u.slotKind          = SlotKind::Queued;
            u.slotCarriesScreen = false;
            u.slotIsStatusC0    = false;
            return;
        }
    }

    if (u.slotKind != SlotKind::None) {
        UnilinkBus::clearGrant(unit);
        u.slotKind          = SlotKind::None;
        u.slotCarriesScreen = false;
        u.slotIsStatusC0    = false;
    }
}

bool displaySlotStale(uint8_t unit)
{
    const VirtualUnit& u = s_units[unit];
    const DisplayKey k = keyNow(unit);
    if (k.disc != u.slotKey.disc || k.track != u.slotKey.track || k.status != u.slotKey.status) return true;
    if (k.status == 0x00 && u.slotKey.seconds == 0xFF && k.seconds != 0xFF) return true;
    if (u.slotKey.seconds == 0xFF) return false;
    return k.minutes != u.slotKey.minutes || k.seconds != u.slotKey.seconds || k.flags != u.slotKey.flags;
}

bool anyUnitAppointed()
{
    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        if (s_units[i].appointed) return true;
    }
    return false;
}

void maybeBreak(unsigned long now)
{
    if (!s_busActive || !anyUnitAppointed()) {
        s_breakAwaitingPoll = false;
        return;
    }
    if ((long)(now - s_suppressBreakUntilMs) < 0) return;

    if (s_breakAwaitingPoll) {
        if (now - s_breakDoneMs < BREAK_POLL_WAIT_MS) return;
        s_breakAwaitingPoll = false;
        s_stat.breakNoPoll++;
        if (s_breakFailStreak < 6) s_breakFailStreak++;
        unsigned long backoff = BREAK_RETRY_FAIL_MS << (s_breakFailStreak - 1);
        if (backoff > BREAK_BACKOFF_MAX_MS) backoff = BREAK_BACKOFF_MAX_MS;
        s_nextBreakMs = now + backoff;
        return;
    }

    if (s_nextBreakMs != 0 && (long)(now - s_nextBreakMs) < 0) return;
    if (UnilinkBus::isTransmitting()) return;

    const UnilinkBus::BreakResult r = UnilinkBus::trySlaveBreak();
    const unsigned long after = millis();
    if (r == UnilinkBus::BreakResult::Done) {
        s_breakAwaitingPoll = true;
        s_breakDoneMs       = after;
        s_nextBreakMs       = after + BREAK_INTERVAL_MIN_MS;
        s_noWaveStreak      = 0;
        s_stat.breaks++;
        Diagnostics::recordNote("BREAK");
        MultiTestLogger::logFrame("BREAK", nullptr, 0);
    } else if (r == UnilinkBus::BreakResult::Busy) {
        s_nextBreakMs = after + BREAK_RETRY_BUSY_MS;
    } else {
        s_stat.breakNoWave++;
        if (s_noWaveStreak < 6) s_noWaveStreak++;
        unsigned long backoff = BREAK_RETRY_NOWAVE_MS << (s_noWaveStreak - 1);
        if (backoff > BREAK_BACKOFF_MAX_MS) backoff = BREAK_BACKOFF_MAX_MS;
        s_nextBreakMs = after + backoff;
    }
}

} // namespace

void clearPendingTx(uint8_t unit)
{
    if (unit >= NUM_CHANGERS) return;
    VirtualUnit& u = s_units[unit];
    u.txQueue.clear();
    UnilinkBus::clearGrant(unit);
    u.slotKind          = SlotKind::None;
    u.slotCarriesScreen = false;
    u.slotIsStatusC0    = false;
}

void clearAllPendingTx()
{
    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        clearPendingTx(i);
    }
    s_breakAwaitingPoll = false;
}

void loadDisplaySlot(uint8_t unit, unsigned long now)
{
    (void)now;
    if (unit >= NUM_CHANGERS) return;
    VirtualUnit& u = s_units[unit];
    uint8_t f[16];
    DisplayKey key;
    const int n = buildDisplayFrame(unit, f, key);
    u.slotClaimBase = UnilinkBus::claimsSent(unit);
    UnilinkBus::loadGrant(unit, f, n, u.claimMask);
    u.slotKind          = SlotKind::Display;
    u.slotKey           = key;
    u.slotCarriesScreen = true;
    u.slotIsStatusC0    = (f[2] == 0xC0 || f[2] == 0x8E);
}

void onTrackNavigated(uint8_t unit, unsigned long now)
{
    clearPendingTx(unit);
    resetCdTextCache(unit);
    loadDisplaySlot(unit, now);
}

void trackGrants(unsigned long now)
{
    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        VirtualUnit& u = s_units[i];
        const uint32_t claims = UnilinkBus::claimsSent(i);
        if (claims != u.claimsSeen) {
            u.claimsSeen  = claims;
            u.lastClaimMs = now;
        }
        const uint32_t served = UnilinkBus::grantsServed(i);
        if (served != u.grantsSeen) {
            u.grantsSeen = served;
            if (u.slotKind != SlotKind::None && u.slotCarriesScreen) {
                u.shown = u.slotKey;
                if (u.shown.seconds != 0xFF) u.lastTimeFrameMs = now;
                u.justEndedSeek = false;
            }
            u.slotKind          = SlotKind::None;
            u.slotCarriesScreen = false;
            u.slotIsStatusC0    = false;
        }
    }
}

void scheduleTx(unsigned long now)
{
    if (!s_busActive) {
        for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
            VirtualUnit& u = s_units[i];
            if (u.slotKind != SlotKind::None) {
                UnilinkBus::clearGrant(i);
                u.slotKind          = SlotKind::None;
                u.slotCarriesScreen = false;
                u.slotIsStatusC0    = false;
            }
        }
        s_breakAwaitingPoll = false;
        return;
    }

    if (UnilinkBus::isTransmitting()) return;

    bool anyNeedsBreak = false;

    for (uint8_t i = 0; i < NUM_CHANGERS; ++i) {
        VirtualUnit& u = s_units[i];
        if (!u.appointed) {
            if (u.slotKind != SlotKind::None) {
                UnilinkBus::clearGrant(i);
                u.slotKind          = SlotKind::None;
                u.slotCarriesScreen = false;
                u.slotIsStatusC0    = false;
            }
            continue;
        }

        const MechState ms = CdChanger::mechState(i);
        if (ms == MechState::Init || !u.selected || u.displayYielded) {
            if (u.slotKind == SlotKind::Display) {
                UnilinkBus::clearGrant(i);
                u.slotKind          = SlotKind::None;
                u.slotCarriesScreen = false;
                u.slotIsStatusC0    = false;
            }
            if (u.txQueue.isEmpty() || u.displayYielded) {
                // Jezeli w slocie jest juz np. rejestracja 0x70, nadal potrzebujemy Breaka!
                if (u.slotKind != SlotKind::None && !u.displayYielded) {
                    const bool inFlight = UnilinkBus::claimsSent(i) != u.slotClaimBase &&
                                          (now - u.lastClaimMs) < CLAIM_GRANT_WAIT_MS;
                    if (!inFlight) anyNeedsBreak = true;
                }
                continue;
            }
        }

        if (u.slotKind != SlotKind::None && !UnilinkBus::grantLoaded(i)) {
            u.slotKind          = SlotKind::None;
            u.slotCarriesScreen = false;
            u.slotIsStatusC0    = false;
        }

        const bool claimInFlight = (u.slotKind != SlotKind::None) &&
                                   UnilinkBus::claimsSent(i) != u.slotClaimBase &&
                                   (now - u.lastClaimMs) < CLAIM_GRANT_WAIT_MS;
        if (!claimInFlight) {
            if (u.slotKind == SlotKind::None) {
                loadNextSlot(i, now);
            } else if (u.slotKind == SlotKind::Display) {
                if (ms == MechState::Init || !u.selected || u.displayYielded) {
                    UnilinkBus::clearGrant(i);
                    u.slotKind          = SlotKind::None;
                    u.slotCarriesScreen = false;
                    u.slotIsStatusC0    = false;
                } else if (!u.txQueue.isEmpty() && u.txQueue.peekPriority() < Tx::PRIO_CD_TEXT) {
                    if (!u.slotIsStatusC0) {
                        loadNextSlot(i, now);
                    }
                } else if (displaySlotStale(i)) {
                    loadDisplaySlot(i, now);
                }
            }
        }
        if (u.slotKind != SlotKind::None && !claimInFlight) {
            anyNeedsBreak = true;
        }
    }

    if (anyNeedsBreak) {
        maybeBreak(now);
    } else if (!UnilinkBus::anyGrantLoaded()) {
        s_breakAwaitingPoll = false;
    }
}

} // namespace detail
} // namespace UnilinkProtocol
